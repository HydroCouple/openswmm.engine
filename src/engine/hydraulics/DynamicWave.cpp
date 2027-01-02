#include "../hydrology/LidNode.hpp"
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
 * @file      DynamicWave.cpp
 * @brief     Dynamic wave routing -- batch-oriented St. Venant equations.
 *
 * @details The solver follows this pattern per Picard iteration:
 *
 *   1. computeLinkGeometry() -- batch call to XSectGroups for ALL links:
 *      - depth1/depth2 from node heads and link offsets
 *      - Preissmann slot geometry applied when depth > y_full (closed conduits)
 *      - XSectGroups::computeAreas/HydRad/Widths for free-surface depths
 *      - Slot area/width/hrad overrides for surcharged depths
 *
 *   2. solveMomentumBatch() -- pure array arithmetic over ALL links:
 *      - velocity = old_flow / conveyArea(area_mid) -- the Preissmann slot is
 *        storage, not conveyance, so it is stripped from every momentum term
 *        (velocity, aWtd, dq3/dq4, local losses) while node continuity and
 *        link volume keep the slot-inclusive area. Issue #144.
 *      - Froude from velocity and hydraulic depth (vectorisable)
 *      - sigma (inertial damping) from Froude (vectorisable)
 *      - full inertial damping when closed conduit is surcharged
 *      - friction slope dq1 = dt * roughFactor / rMid^(4/3) * |v| (vectorisable)
 *      - head gradient dq2 = dt * g * aMid * (h2-h1)/L (vectorisable)
 *      - momentum update: q = (qOld - dq2 + dq3 + dq4) / (1 + dq1)
 *      - under-relaxation (vectorisable)
 *
 *   3. updateNodeFlows() -- scatter link flows to node inflow/outflow
 *
 *   4. updateNodeDepths() -- per-node Picard convergence check
 *      - EXTRAN surcharge: dQ/dH with smooth transition near crown
 *      - Separate convergence tracking for surcharged vs free-surface nodes
 *
 * @note Legacy reference: src/legacy/engine/dwflow.c, dynwave.c
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "DynamicWave.hpp"
#include "Link.hpp"
#include "SurfaceExchange.hpp"
#include "Node.hpp"
#include "Outfall.hpp"
#include "XSectBatch.hpp"
#include "Link.hpp"
#include "ForceMain.hpp"
#include "HydClosureKernels.hpp"
#include "TimestepController.hpp"
#include "Culvert.hpp"
#include "AquiferLinkExchange.hpp"      // G-X4
#include "../2d/coupling/PondModel.hpp" // coupled-junction pond area
#include "../core/Constants.hpp"
#include "../core/FileIO.hpp"
#include "../core/ProcessPerf.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/ThreadInfo.hpp"
#include "../math/SIMD.hpp"

#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <stdexcept>

// OpenMP support — graceful degradation when not available
#if defined(SWMM_USE_OPENMP)
#include <omp.h>
#else
/**
 * @brief Provide the serial fallback for an unavailable OpenMP runtime query.
 *
 * Compiled only without SWMM_USE_OPENMP; no runtime/environment state is queried.
 * @return One, the serial maximum team size.
 */
static inline int omp_get_max_threads() {
    return 1;
}
/**
 * @brief Provide the serial fallback for an unavailable OpenMP runtime query.
 *
 * Compiled only without SWMM_USE_OPENMP; no runtime/environment state is queried.
 * @return One, the serial active team size.
 */
static inline int omp_get_num_threads() {
    return 1;
}
/**
 * @brief Provide the serial fallback for an unavailable OpenMP runtime query.
 *
 * Compiled only without SWMM_USE_OPENMP; no runtime/environment state is queried.
 * @return Zero, the sole serial worker index.
 */
static inline int omp_get_thread_num() {
    return 0;
}
#endif

// Darwin/Apple-Silicon scheduling helper (see execute): pthread QoS to keep
// team threads off the efficiency cores. The P-core count query lives in
// core/ThreadInfo.
#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

namespace openswmm {

// A3 parity tracing: routing-step serial defined in SWMMEngine.cpp, used to
// step-gate the per-link term trace (SWMM_TRACE_LSTEP) below.
extern long g_trace_rstep_sn;

namespace dynwave {

using constants::GRAVITY;
using constants::FUDGE;

// ============================================================================
// Preissmann slot helpers (matching legacy dwflow.c)
// ============================================================================

double DWSolver::getCrownCutoff() const {
    if (surcharge_method == SurchargeMethod::SLOT ||
        surcharge_method == SurchargeMethod::DYNAMIC_SLOT ||
        surcharge_method == SurchargeMethod::TPA)
        return SLOT_CROWN_CUTOFF;
    return EXTRAN_CROWN_CUTOFF;
}

/**
 * @brief Identify legacy open-profile shape codes for dynamic-wave crown treatment.
 *
 * @param[in] shape Storage XsectShape code, not the kernel XSectShape numeric space.
 * @return True for DUMMY, RECT_OPEN, TRAPEZOIDAL, TRIANGULAR, PARABOLIC, POWER, IRREGULAR and
 *     STREET_XSECT; false otherwise.
 */
static bool isOpenShape(XsectShape shape) {
    switch (shape) {
    case XsectShape::DUMMY:
    case XsectShape::RECT_OPEN:
    case XsectShape::TRAPEZOIDAL:
    case XsectShape::TRIANGULAR:
    case XsectShape::PARABOLIC:
    case XsectShape::POWER:
    case XsectShape::IRREGULAR:
    case XsectShape::STREET_XSECT:
        return true;
    default:
        return false;
    }
}

/**
 * @brief Compute Preissmann slot width at depth y.
 *
 * @details Op-for-op legacy dwflow.c::getSlotWidth():
 *   - 0 if the SLOT method is not in use, the section is open (legacy
 *     xsect_isOpen; is_open_, which also knows an open POLYGON), or
 *     y/yFull < CrownCutoff (0.985257 under SLOT)
 *   - y/yFull > 1.78: 1% of the max width
 *   - otherwise the Sjoberg formula wMax * 0.5423 * exp(-pow(yNorm, 2.4)).
 *     `pow` is the same libm call legacy makes; a former rewrite as
 *     yNorm^2 * sqrt(cbrt(yNorm^2)) evaluated yNorm^(7/3), not yNorm^2.4.
 * DYNAMIC_SLOT and TPA are v6 extensions with their own geometry; they take
 * legacy's "not SLOT" branch here (0).
 */
double DWSolver::getSlotWidth(double y, double y_full, double w_max, bool open) const {
    if (surcharge_method != SurchargeMethod::SLOT)
        return 0.0;
    if (y_full <= 0.0 || open)
        return 0.0;
    const double yNorm = y / y_full;
    if (yNorm < SLOT_CROWN_CUTOFF)
        return 0.0;
    if (yNorm > 1.78)
        return 0.01 * w_max;
    return w_max * 0.5423 * std::exp(-std::pow(yNorm, 2.4));
}

/**
 * @brief Remove above-crown numerical slot storage from a momentum area.
 *
 * Continuity and link volume keep slot-inclusive area. Velocity/friction/inertial/local-loss terms
 * use this capped conveyance area. No mutation or ownership.
 *
 * @param[in] a Per-barrel flow/storage area in ft2.
 * @param[in] a_full Per-barrel closed-section full area in ft2.
 * @return min(a,a_full) for ordinary finite inputs; no positive/dry floor is applied.
 */
static inline double conveyArea(double a, double a_full) {
    return (a > a_full) ? a_full : a;
}

/**
 * @brief Area of the static Sjoberg Preissmann slot above the crown at depth y.
 *
 * @details The integral of getSlotWidth() from the crown to y (Simpson's rule
 * on the Sjoberg formula up to 1.78 y_full, 1% of w_max above), so the slot
 * area grows with depth and matches the width given to node continuity. Same
 * as legacy dwflow.c getSlotArea().
 */
static double slotArea(double y, double y_full, double w_max) {
    const int n = 8;
    const double eta = std::min(y / y_full, 1.78);
    const double dx = (eta - 1.0) / n;
    double sum = 0.0;
    for (int i = 0; i <= n; ++i) {
        const double f = std::exp(-std::pow(1.0 + i * dx, 2.4));
        if (i == 0 || i == n)
            sum += f;
        else if (i % 2 == 1)
            sum += 4.0 * f;
        else
            sum += 2.0 * f;
    }
    double a = y_full * w_max * 0.5423 * sum * dx / 3.0;
    if (y > 1.78 * y_full)
        a += (y - 1.78 * y_full) * 0.01 * w_max;
    return a;
}

/**
 * @brief Top width a SLOT conduit end gives node continuity over a routing step.
 *
 * @details Once the step touches the slot (either depth above the crown) the
 * width is the secant (A(y) - A(y_old)) / (y - y_old) of the area the conduit
 * books, so the depth change a node takes from its surface area stores the
 * water the link volume gains. The Sjoberg width falls from 0.20 w_max at the
 * crown to 0.01 w_max at 1.78 y_full: on a rising step the width at the new
 * depth is the narrowest on the interval, and a node crossing the crown in
 * one step booked a fraction of the closed-section and slot area the link
 * then stored (issue #225). Same as legacy dwflow.c getStepWidth().
 *
 * @param[in] xs Closed conduit cross section.
 * @param[in] y Depth at the current iterate in ft.
 * @param[in] y_old Depth at the start of the routing step in ft.
 * @param[in] y_full Full depth in ft.
 * @param[in] a_full Full area in ft2.
 * @param[in] w_max Maximum width in ft.
 * @param[in] w_point Width at y (legacy getWidth), returned when the step stays
 *     at or below the crown or moves no more than FUDGE.
 * @return Top width in ft.
 */
static double slotStepWidth(const XSectParams& xs, double y, double y_old, double y_full,
                            double a_full, double w_max, double w_point) {
    if (std::max(y, y_old) <= y_full || std::fabs(y - y_old) <= FUDGE)
        return w_point;
    auto area = [&](double d) {
        return (d >= y_full) ? a_full + slotArea(d, y_full, w_max) : xsect::getAofY(xs, d);
    };
    return (area(y) - area(y_old)) / (y - y_old);
}

// ============================================================================
// Dynamic Preissmann Slot (DPS) — geometry override (head-first formulation)
// Sharior et al. (2023) Eqs. 14, 15, 19 — applied in link-node form.
//
// SWMM's DW solver evolves node depth as the prognostic variable, so the
// surcharge head `hs = max(depth_mid − y_full, 0)` is read off the node-head
// solution rather than integrated from area continuity.  The DPS relation is
// then used in its forward form `dAs = T_s · dhs` where
// `T_s = T_s_target · P² = (g·A_C/c_pT²)·P²` is the dynamic slot top width.
// Accumulating `As` from dhs increments — not from `(area_mid − A_C)` —
// keeps previously stored slot volume invariant under pure P decay, which is
// the conservation property the original DPS formulation was designed for.
// ============================================================================

double DWSolver::bookedMeanArea(const LinkData& links, std::size_t uj, std::size_t uci, double a1,
                                double a2) const {
    if (surcharge_method != SurchargeMethod::DYNAMIC_SLOT || is_open_[uj])
        return 0.5 * (a1 + a2);
    const double af = links.xsect_a_full[uj];
    return 0.5 * (std::min(a1, af) + std::min(a2, af)) + dps_As_iter_[uci];
}

void DWSolver::applyDPSGeometry(SimulationContext& ctx) {
    auto& links = ctx.links;
    std::fill(dps_node_slope_.begin(), dps_node_slope_.end(), 0.0);
    auto add_slope = [&](std::size_t uj, std::size_t uci) {
        const double gain = dps_link_slope_[uci] * tile_barrels_d_[uci];
        if (surf_area1_[uj] > 0.0)
            dps_node_slope_[static_cast<std::size_t>(links.node1[uj])] += gain;
        if (surf_area2_[uj] > 0.0)
            dps_node_slope_[static_cast<std::size_t>(links.node2[uj])] += gain;
    };

    for (int ci = 0; ci < n_conduits_; ++ci) {
        int j = conduit_idx_[static_cast<std::size_t>(ci)];
        auto uj = static_cast<std::size_t>(j);
        auto uci = static_cast<std::size_t>(ci);

        if (is_open_[uj])
            continue;
        // A bypassed conduit keeps the geometry of its last pass; so does its slot.
        if (bypassed_[uj]) {
            add_slope(uj, uci);
            continue;
        }

        const double yf = links.xsect_y_full[uj];
        const double af = links.xsect_a_full[uj];
        const double rf = links.xsect_r_full[uj];
        if (yf <= 0.0 || af <= 0.0)
            continue;

        const double y1 = depth1_[uj];
        const double y2 = depth2_[uj];
        const double yMid = depth_mid_[uj];

        // The surcharge head the latest node-depth solution implies (hs_iter, clamped at the
        // crown) against the state committed at the start of the step: hs_c, the head the last
        // step ended at, and As_c, the area it held. Every Picard iterate evaluates the slot
        // along the path from that one anchor, so the converged area is a function of the
        // step's end state and not of the iterates that led to it (an iterate that overshoots
        // and comes back changes nothing). The step's end is committed in updateDPSState.
        //
        // Rising, the path is Eq. 19 in its forward form dAs = T_s·dhs at the width the current
        // Preissmann number gives, T_s = T_s_target·P² (T_s_target = g·A_C/c_pT² is cached at
        // init): each increment is taken at the width in force when it arrives and past
        // contributions are never rewritten, so a decaying P cannot squeeze stored water into
        // a narrower slot (an energy source). Falling, the path runs straight to the origin,
        // dAs = (As_c/hs_c)·dhs, so the area is gone exactly when the head reaches the crown.
        //
        // The falling rule is where this head-first form departs from Sharior et al. Because
        // P decays toward 1 while a conduit stays surcharged, their relation is hysteretic:
        // falling at the narrowed width the head reaches the crown while area remains, and
        // their finite-volume solver then holds the head at the crown, treats the element as
        // full but unpressurised, and lets the outflow drain the residual, which is conserved.
        // A node-link solver cannot hold a head while its ledger moves: a pinning surface area
        // at the crown makes the Picard iterates alternate across the crown and the step ends
        // unconverged. Draining along the secant instead gives the conduit's ends the surface
        // area (As_c/hs_c)·L/2 on the way down, wider than T_s, so the volume the nodes remove
        // is the volume the conduit gives up and the head falls more slowly than at the slot
        // width; the same water leaves over the same fall, the last of it at the crown instead
        // of after it. Until 2027-01-01 the fall ran at T_s and updateDPSState cleared the
        // residual the moment the mid depth fell below the crown, so its volume left the books
        // (issue #490; docs/validation/dynamic_slot_depressurization).
        const double hs_iter = (yMid > yf) ? (yMid - yf) : 0.0;
        const double hs_c = dps_.hs_prev_iter[uci];
        const double As_c = dps_.As[uci];
        const double P = dps_.P[uci];
        const double Ts = dps_.T_s_target[uci] * P * P;
        double As_new, Tw;
        if (hs_iter >= hs_c) {
            As_new = As_c + Ts * (hs_iter - hs_c);
            Tw = Ts;
        } else if (hs_c > 0.0 && As_c > 0.0) {
            Tw = As_c / hs_c;
            As_new = Tw * hs_iter;
        } else {
            As_new = 0.0;
            Tw = Ts;
        }
        if (As_new < 0.0)
            As_new = 0.0;

        const bool slot_active = (hs_iter > 0.0) || (As_new > 0.0);

        // The iterate's state: hs is the geometric surcharge head (consistent with depth_mid);
        // the area goes to the iterate array and is committed with the head at the end of the
        // step. Before 2027-01-01 both were advanced every pass, so the path ran through the
        // iterates.
        dps_As_iter_[uci] = As_new;
        dps_.hs[uci] = hs_iter;

        // The slot's surface area at each end is the chord of As over the step's own change of
        // mid depth, (As_new - As_c)/(yMid - y_c), not the local width: the slot volume As·L
        // changes by chord·L·(dy1 + dy2)/2, so the nodes remove exactly what the conduit gives
        // up, also in the step that falls through the crown and hands over all that is left.
        // y_c is the mid depth the step started from.
        const double L = tile_links_length_[uci];
        double y_c = yf + hs_c;
        if (hs_c <= 0.0) {
            const auto un1 = static_cast<std::size_t>(links.node1[uj]);
            const auto un2 = static_cast<std::size_t>(links.node2[uj]);
            y_c = std::min(yf, 0.5 * (std::max(ctx.nodes.old_depth[un1] - links.offset1[uj], 0.0) +
                                      std::max(ctx.nodes.old_depth[un2] - links.offset2[uj], 0.0)));
        }
        const double dy_mid = yMid - y_c;
        const double chord = std::fabs(dy_mid) > FUDGE ? (As_new - As_c) / dy_mid : Tw;
        const double slot_surf_per_end = 0.5 * std::max(chord, 0.0) * L;
        // In a step that rises through the crown the chord starts near zero and the local width
        // is Ts. A sealed node's Newton step needs both: the chord for the volume it has
        // stored, the local width for its slope. With the chord in both, the head overshot,
        // came back below the crown and cycled.
        dps_link_slope_[uci] = hs_iter > 0.0 ? 0.5 * std::max(Tw - chord, 0.0) * L : 0.0;
        // An end below its crown that STEP C gave no area (a free or critical outlet, an offset
        // above the node's head) has a depth its node does not set, so the node takes no share.
        const bool tied1 = y1 > yf || surf_area1_[uj] > 0.0;
        const bool tied2 = y2 > yf || surf_area2_[uj] > 0.0;

        if (!slot_active) {
            // At or below the crown: the batch's section geometry stands, and a step that
            // started surcharged still charges its nodes for the slot area it releases.
            if (As_c > 0.0) {
                surf_area1_[uj] += tied1 ? slot_surf_per_end : 0.0;
                surf_area2_[uj] += tied2 ? slot_surf_per_end : 0.0;
            }
            continue;
        }

        // ---- Effective geometry overrides for surcharged closed conduit ----
        // Total midpoint area = closed-section + accumulated slot volume per
        // unit length.  Used by the momentum solve and routing-step CFL.
        const double A_total = af + As_new;
        area_mid_[uj] = A_total;
        if (y1 > yf)
            area1_[uj] = A_total;
        if (y2 > yf)
            area2_[uj] = A_total;

        // Slot width drives node-continuity surface area.  The batch width
        // kernel clamps depth to y_full and returns ~0 at the crown for
        // closed shapes, so for surcharged links we must overwrite both
        // width_mid AND the surf_area1/2 contributions that STEP C computed
        // from that ~0 width.  Without this the slot is decoupled from node
        // depth evolution and the reviewer's invariance argument is vacuous.
        // The width is the path's slope: T_s rising, the secant As_c/hs_c falling.
        width_mid_[uj] = Tw;

        // The conduit books L·(0.5·(A1 + A2) + As), the sections' areas capped at af
        // (bookedMeanArea), so both ends carry the slot's share and an end still below its
        // crown carries its own half section besides, w·L/2. L is the length the conduit books
        // its volume over, the input length (tile_links_length_, legacy dwflow.c:288), not the
        // lengthened one (S6-13).
        if (tied1)
            surf_area1_[uj] = slot_surf_per_end + (y1 > yf ? 0.0 : 0.5 * width1_[uj] * L);
        if (tied2)
            surf_area2_[uj] =
                slot_surf_per_end + (y2 > yf ? 0.0 : 0.5 * width2_[uj] * L * fasnh_[uj]);
        add_slope(uj, uci);

        // Friction excludes slot — hydraulic radius stays at full-pipe value.
        hrad_mid_[uj] = rf;
    }
}

// ============================================================================
// TPA (issue #156 Phase 5) — latch update + geometry override
// ============================================================================

// Once per routing step, BEFORE the Picard loop, from last-committed state:
// the operator stays fixed within the iteration (mirrors how DPS advances its
// state outside the iteration). Vent rule carries P4's SUBMERGENCE lesson:
// air enters only where a VENTED node's water level sits below the pipe crown
// at that end — a submerged connection holds the column. Sealed = virtual
// junction or SUR_DEPTH > 0. Column separation at yMid < y_full − 30 ft
// clears unconditionally (documented two-phase limitation).
void DWSolver::updateTpaLatch(SimulationContext& ctx) {
    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    constexpr double kCavHead = 30.0; // ft, mirrors the FV closure
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        const int j = conduit_idx_[uci];
        const auto uj = static_cast<std::size_t>(j);
        tpa_latch_changed_[uci] = 0;
        if (is_open_[uj]) {
            tpa_latch_[uci] = 0;
            continue;
        }
        const double yf = links.xsect_y_full[uj];
        if (yf <= 0.0) {
            tpa_latch_[uci] = 0;
            continue;
        }
        const double y1 = depth1_[uj];
        const double y2 = depth2_[uj];
        const uint8_t old = tpa_latch_[uci];
        uint8_t latched = old;
        if (!old) {
            // Set when the conduit reaches full — the same condition that
            // engages the slot branch today (TPA plan §B2).
            latched = (y1 >= yf && y2 >= yf) ? uint8_t{1} : uint8_t{0};
        } else {
            const double yMid = depth_mid_[uj];
            if (yMid < yf - kCavHead) {
                latched = 0; // column separation
            } else {
                // Clear on atmosphere contact: a vented end whose level is
                // below the crown AT THAT END.
                auto vented_end = [&](int n, double y_end) -> bool {
                    if (n < 0)
                        return false;
                    const auto un2 = static_cast<std::size_t>(n);
                    const bool sealed =
                        (un2 < nodes.is_virtual.size() && nodes.is_virtual[un2] != 0) ||
                        (un2 < nodes.sur_depth.size() && nodes.sur_depth[un2] > 0.0);
                    return !sealed && y_end < yf;
                };
                if (vented_end(links.node1[uj], y1) || vented_end(links.node2[uj], y2))
                    latched = 0;
            }
        }
        tpa_latch_[uci] = latched;
        tpa_latch_changed_[uci] = (latched != old) ? uint8_t{1} : uint8_t{0};
    }
}

// Sub-atmospheric override (called where applyDPSGeometry is): a LATCHED
// conduit — both ends sealed and full when the latch set — keeps the signed
// slot line A = A_full + w_tpa·(y − y_full) below the crown ("shrinkage" for
// sub-atmospheric heads), width w_tpa, hydraulic radius r_full (the slot
// carries no wetted perimeter), and both ends contribute slot surface area to
// node continuity. Above the crown every closed conduit rides the same line
// through STEP B (width) and STEP E (area) of the ordinary geometry pass, so
// A(y) is continuous and the end nodes' heads are booked in the link volume.
void DWSolver::applyTpaGeometry(SimulationContext& ctx) {
    auto& links = ctx.links;
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        const int j = conduit_idx_[uci];
        const auto uj = static_cast<std::size_t>(j);
        if (!tpa_engaged_.empty())
            tpa_engaged_[uci] = 0;
        if (is_open_[uj])
            continue;
        const double yf = links.xsect_y_full[uj];
        const double af = links.xsect_a_full[uj];
        const double rf = links.xsect_r_full[uj];
        if (yf <= 0.0 || af <= 0.0)
            continue;
        const double w = tpa_w_[uci];
        if (w <= 0.0)
            continue;
        const bool latched = tpa_latch_[uci] != 0;
        const double y1 = depth1_[uj];
        const double y2 = depth2_[uj];
        const double yMid = depth_mid_[uj];
        const bool pressurized = latched || y1 >= yf || y2 >= yf || yMid >= yf;
        if (!tpa_engaged_.empty())
            tpa_engaged_[uci] = pressurized ? uint8_t{1} : uint8_t{0};
        if (!pressurized)
            continue;
        const double L = cached_length_[uj];
        if (latched) {
            auto line_area = [&](double y) { return std::max(af + w * (y - yf), 0.05 * af); };
            area_mid_[uj] = line_area(yMid);
            area1_[uj] = line_area(y1);
            area2_[uj] = line_area(y2);
            width_mid_[uj] = w;
            surf_area1_[uj] = 0.5 * w * L;
            surf_area2_[uj] = 0.5 * w * L;
            hrad_mid_[uj] = rf; // slot/elastic area carries no wetted perimeter
        } else if (links.flow_class[uj] == FlowClass::SUBCRITICAL) {
            // A half-pipe's surface area is the derivative of the half-volume it books,
            // 0.5·L·A(y_end): the top width at the end — w above the crown (STEP B), the
            // section's own width below it. Legacy's (B_end + B_mid)·L/4 average assumes a
            // water surface running from the end to the midpoint; a conduit pressurized at
            // one end has none, its "mid depth" is a head average and its mid width w, so
            // the average halved the free end's area and the node there moved twice as far
            // as the water it received allowed, creating volume in the pipe.
            surf_area1_[uj] = 0.5 * L * width1_[uj];
            surf_area2_[uj] = 0.5 * L * width2_[uj] * fasnh_[uj];
        }
    }
}

// ---- SWMM_TPA_BUDGET diagnostic: node volume + half-conduit volumes per node ----
void DWSolver::tpaBudgetStore(const SimulationContext& ctx, std::vector<double>& out) const {
    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    out.assign(nodes.volume.size(), 0.0);
    for (std::size_t ui = 0; ui < out.size(); ++ui)
        out[ui] = nodes.volume[ui];
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        const auto uj = static_cast<std::size_t>(conduit_idx_[uci]);
        const double half = 0.5 * cached_length_[uj] * barrels_d_[uj];
        const int n1 = links.node1[uj], n2 = links.node2[uj];
        if (n1 >= 0)
            out[static_cast<std::size_t>(n1)] += half * area1_[uj];
        if (n2 >= 0)
            out[static_cast<std::size_t>(n2)] += half * area2_[uj];
    }
}

void DWSolver::tpaBudgetSnapshot(const SimulationContext& ctx) {
    tpaBudgetStore(ctx, tpa_budget_store_);
    tpa_budget_depth_.assign(ctx.nodes.depth.begin(), ctx.nodes.depth.end());
    std::fill(tpa_budget_dV_.begin(), tpa_budget_dV_.end(), 0.0);
}

void DWSolver::tpaBudgetWrite(const SimulationContext& ctx, double dt) {
    (void)dt;
    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    std::vector<double> store;
    tpaBudgetStore(ctx, store);
    const std::size_t un = store.size();
    std::vector<int> n_cond(un, 0), n_full_uneng(un, 0), n_switch(un, 0), n_eng(un, 0);
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        const auto uj = static_cast<std::size_t>(conduit_idx_[uci]);
        const double yf = links.xsect_y_full[uj];
        const bool eng = tpa_engaged_[uci] != 0;
        const bool sw = tpa_engaged_[uci] != tpa_budget_engaged_prev_[uci];
        const int ends[2] = {links.node1[uj], links.node2[uj]};
        const double yend[2] = {depth1_[uj], depth2_[uj]};
        for (int k = 0; k < 2; ++k) {
            if (ends[k] < 0)
                continue;
            const auto ue = static_cast<std::size_t>(ends[k]);
            ++n_cond[ue];
            if (!eng && yf > 0.0 && yend[k] >= yf)
                ++n_full_uneng[ue];
            if (sw)
                ++n_switch[ue];
            if (eng)
                ++n_eng[ue];
        }
    }
    ++tpa_budget_step_;
    double sum_dV = 0.0, sum_ds = 0.0;
    for (std::size_t ui = 0; ui < un; ++ui) {
        const int type = static_cast<int>(nodes.type[ui]);
        const double dV = tpa_budget_dV_[ui];
        const double ds = store[ui] - tpa_budget_store_[ui];
        if (type != static_cast<int>(NodeType::OUTFALL)) {
            sum_dV += dV;
            sum_ds += ds;
        }
        std::fprintf(tpa_budget_file_, "%d,%zu,%d,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%d,%d,%d,%d\n",
                     tpa_budget_step_, ui, type, dV, ds, dV - ds, tpa_budget_depth_[ui],
                     nodes.depth[ui], xnode_.new_surf_area[ui], n_cond[ui], n_full_uneng[ui],
                     n_switch[ui], n_eng[ui]);
    }
    std::fprintf(tpa_budget_file_, "%d,-1,-1,%.9g,%.9g,%.9g,0,0,0,0,0,0,0\n", tpa_budget_step_,
                 sum_dV, sum_ds, sum_dV - sum_ds);
    std::fflush(tpa_budget_file_);
    tpa_budget_engaged_prev_.assign(tpa_engaged_.begin(), tpa_engaged_.end());
}

// ============================================================================
// DPS post-Picard state update — P decay, surcharge tracking
// Sharior et al. (2023) Eqs. 22, 23
// ============================================================================

void DWSolver::updateDPSState(SimulationContext& ctx, double dt) {
    auto& links = ctx.links;
    sim_time_ += dt;

    for (int ci = 0; ci < n_conduits_; ++ci) {
        int j = conduit_idx_[static_cast<std::size_t>(ci)];
        auto uj = static_cast<std::size_t>(j);
        auto uci = static_cast<std::size_t>(ci);

        if (is_open_[uj])
            continue;

        double yf = links.xsect_y_full[uj];
        // Commit the step's end state: the last iterate's area and head are the anchor the
        // next step's passes evaluate the slot from (applyDPSGeometry).
        dps_.As[uci] = dps_As_iter_[uci];
        dps_.hs_prev_iter[uci] = dps_.hs[uci];
        bool was_surcharged = dps_.surcharged[uci] != 0;
        bool now_surcharged = (depth_mid_[uj] > yf && dps_.As[uci] > 0.0);

        // Track surcharge onset time
        if (now_surcharged && !was_surcharged) {
            dps_.t_s[uci] = sim_time_;
        }

        // Eq. 22: P_hat(t - t_s) = (P_hat_0 - 1) * exp(-10*(t - t_s)/r) + 1
        if (now_surcharged) {
            double dt_surcharge = sim_time_ - dps_.t_s[uci];
            dps_.P_hat[uci] =
                (dps_.P_hat_0[uci] - 1.0) * std::exp(-10.0 * dt_surcharge / dps_config_.r) + 1.0;
        } else {
            // Unpressurised: the provisional Preissmann number returns to its initial value
            // (Eq. 23) and the slot state is cleared, so the next surcharge episode starts
            // from a clean baseline and its first pass sees no phantom increment. The falling
            // path of applyDPSGeometry has drained the area by the time the head reaches the
            // crown, so nothing is discarded here.
            dps_.P_hat[uci] = dps_.P_hat_0[uci];
            dps_.As[uci] = 0.0;
            dps_.hs[uci] = 0.0;
            dps_.hs_prev_iter[uci] = 0.0;
            dps_As_iter_[uci] = 0.0;
        }

        dps_.surcharged[uci] = now_surcharged ? 1 : 0;
    }

    // Spatial smoothing of P across node boundaries
    spatialSmoothP(ctx);
}

// ============================================================================
// DPS spatial smoothing — element → face → element interpolation
// Adapted from Sharior et al. (2023) for link-node topology
// ============================================================================

void DWSolver::spatialSmoothP(const SimulationContext& ctx) {
    auto& links = ctx.links;

    // Step 1: Accumulate P_hat at nodes from connecting conduits
    auto un = static_cast<std::size_t>(n_nodes_);
    thread_local std::vector<double> node_P_sum;
    thread_local std::vector<int> node_P_count;
    node_P_sum.assign(un, 0.0);
    node_P_count.assign(un, 0);

    for (int ci = 0; ci < n_conduits_; ++ci) {
        int j = conduit_idx_[static_cast<std::size_t>(ci)];
        auto uj = static_cast<std::size_t>(j);
        auto uci = static_cast<std::size_t>(ci);

        if (is_open_[uj])
            continue;

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 >= 0 && n1 < n_nodes_) {
            node_P_sum[static_cast<std::size_t>(n1)] += dps_.P_hat[uci];
            node_P_count[static_cast<std::size_t>(n1)]++;
        }
        if (n2 >= 0 && n2 < n_nodes_) {
            node_P_sum[static_cast<std::size_t>(n2)] += dps_.P_hat[uci];
            node_P_count[static_cast<std::size_t>(n2)]++;
        }
    }

    // Step 2: Compute smoothed P for each conduit from face averages
    for (int ci = 0; ci < n_conduits_; ++ci) {
        int j = conduit_idx_[static_cast<std::size_t>(ci)];
        auto uj = static_cast<std::size_t>(j);
        auto uci = static_cast<std::size_t>(ci);

        if (is_open_[uj])
            continue;

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];

        double P_face1 = dps_.P_hat[uci];
        double P_face2 = dps_.P_hat[uci];
        if (n1 >= 0 && n1 < n_nodes_ && node_P_count[static_cast<std::size_t>(n1)] > 0)
            P_face1 = node_P_sum[static_cast<std::size_t>(n1)] /
                      node_P_count[static_cast<std::size_t>(n1)];
        if (n2 >= 0 && n2 < n_nodes_ && node_P_count[static_cast<std::size_t>(n2)] > 0)
            P_face2 = node_P_sum[static_cast<std::size_t>(n2)] /
                      node_P_count[static_cast<std::size_t>(n2)];

        // Linear smoothing: average of upstream and downstream face values
        dps_.P[uci] = 0.5 * (P_face1 + P_face2);
        dps_.P[uci] = std::max(dps_.P[uci], 1.0); // P >= 1 always
    }
}

// ============================================================================
// Init
// ============================================================================

// Defined below (with the per-element cross-section helpers); forward-declared
// so init() can seed each conduit's initial area from its initial flow depth.
/**
 * @brief Declare the source-local link-to-section geometry adapter.
 *
 * @param[in] ctx Resolved context supplying native per-link coefficients and stable profile tables.
 * @param[in] uk Valid global link index.
 * @return Copied scalar geometry with borrowed transect/profile table pointers; their context
 *     storage must outlive use.
 */
static XSectParams buildXSP(const SimulationContext& ctx, std::size_t uk);
static double chamberEndArea(const SimulationContext& ctx, int link, double depth);

void DWSolver::init(int n_nodes, int n_links, const XSectGroups& groups,
                    const SimulationContext& ctx) {
    n_nodes_ = n_nodes;
    n_links_ = n_links;
    groups_ = &groups;
    last_step_ = 0.0;
    variable_step_on_ = ctx.options.variable_step > 0.0;

    // Resolve the effective MIN_SURFAREA floor: user override (from
    // INP [OPTIONS] MIN_SURFAREA) if > 0, else the compiled default.
    // Matches legacy dynwave.c:180-181:
    //   if (MinSurfArea == 0.0) MinSurfArea = DEFAULT_SURFAREA;
    //   else MinSurfArea /= UCF(LENGTH) * UCF(LENGTH);
    // The user value is entered in project area units (ft² for US, m² for SI),
    // so it must be divided by UCF(LENGTH)² to reach internal ft².  Without
    // this an SI model's 1.167 m² floor was used as 1.167 ft² (~10.8× too
    // small), driving large per-iteration depth swings and non-convergence.
    {
        const double ucf_len =
            ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
        min_surf_area_ = (ctx.options.min_surf_area > 0.0)
                             ? ctx.options.min_surf_area / (ucf_len * ucf_len)
                             : constants::MIN_SURFAREA;
    }

    auto un = static_cast<std::size_t>(n_nodes);
    auto ul = static_cast<std::size_t>(n_links);

    // Nodes with an orifice, weir or outlet attached keep the free-surface update above their
    // crown under a slot (setNodeDepth slot_sealed): the regulator's flow swings with the head,
    // and with only the slot's area to damp it the iterations oscillate (One_Sub_Pump_Model).
    regulator_node_.assign(un, 0);
    for (std::size_t j = 0; j < ul; ++j) {
        const auto lt = ctx.links.type[j];
        if (lt != LinkType::ORIFICE && lt != LinkType::WEIR && lt != LinkType::OUTLET)
            continue;
        for (const int n : {ctx.links.node1[j], ctx.links.node2[j]})
            if (n >= 0 && static_cast<std::size_t>(n) < un)
                regulator_node_[static_cast<std::size_t>(n)] = 1;
    }

    // Unsteady-friction cross-link stencil (issue #156): see the member
    // comment in DynamicWave.hpp. Topology is static, so build once.
    if (unsteady_friction != 0) {
        uf_nb_up_.assign(ul, -1);
        uf_nb_dn_.assign(ul, -1);
        uf_sg_up_.assign(ul, 0);
        uf_sg_dn_.assign(ul, 0);
        // Per-node incidence: count of incident CONDUITS (any other link
        // type attached disqualifies the node as a "simple" pass-through),
        // plus the first two conduit indices.
        std::vector<int> ccount(un, 0), other(un, 0);
        std::vector<std::array<int, 2>> inc(un, {-1, -1});
        for (int j = 0; j < n_links; ++j) {
            const auto ujj = static_cast<std::size_t>(j);
            const bool is_cond = (ctx.links.type[ujj] == LinkType::CONDUIT);
            for (const int nd : {ctx.links.node1[ujj], ctx.links.node2[ujj]}) {
                if (nd < 0 || nd >= n_nodes)
                    continue;
                const auto und = static_cast<std::size_t>(nd);
                if (!is_cond) {
                    ++other[und];
                    continue;
                }
                if (ccount[und] < 2)
                    inc[und][ccount[und]] = j;
                ++ccount[und];
            }
        }
        for (int j = 0; j < n_links; ++j) {
            const auto ujj = static_cast<std::size_t>(j);
            if (ctx.links.type[ujj] != LinkType::CONDUIT)
                continue;
            const int n1 = ctx.links.node1[ujj];
            const int n2 = ctx.links.node2[ujj];
            if (n1 >= 0 && n1 < n_nodes) {
                const auto u1 = static_cast<std::size_t>(n1);
                if (ccount[u1] == 2 && other[u1] == 0) {
                    const int k = (inc[u1][0] == j) ? inc[u1][1] : inc[u1][0];
                    if (k >= 0) {
                        uf_nb_up_[ujj] = k;
                        uf_sg_up_[ujj] = (ctx.links.node2[static_cast<std::size_t>(k)] == n1)
                                             ? int8_t{1}
                                             : int8_t{-1};
                    }
                }
            }
            if (n2 >= 0 && n2 < n_nodes) {
                const auto u2 = static_cast<std::size_t>(n2);
                if (ccount[u2] == 2 && other[u2] == 0) {
                    const int k = (inc[u2][0] == j) ? inc[u2][1] : inc[u2][0];
                    if (k >= 0) {
                        uf_nb_dn_[ujj] = k;
                        uf_sg_dn_[ujj] = (ctx.links.node1[static_cast<std::size_t>(k)] == n2)
                                             ? int8_t{1}
                                             : int8_t{-1};
                    }
                }
            }
        }
    }

    // Seepage possibility is static input — scan once so the loss recompute
    // pass can be skipped bit-exactly on loss-free models (see
    // recomputeConduitLosses).
    any_conduit_seep_ = false;
    losses_all_zero_ = true;
    {
        const auto& CD = ctx.link_subtypes.conduits;
        for (int r = 0; r < CD.count(); ++r) {
            if (CD.seep_rate[static_cast<std::size_t>(r)] > 0.0) {
                any_conduit_seep_ = true;
                break;
            }
        }
    }

    xnode_.resize(un); // SoA: allocates all per-node arrays

    area1_.resize(ul, 0.0);
    area2_.resize(ul, 0.0);
    area_mid_.resize(ul, 0.0);
    hrad_mid_.resize(ul, 0.0);
    width_mid_.resize(ul, 0.0);
    depth1_.resize(ul, 0.0);
    depth2_.resize(ul, 0.0);
    depth_mid_.resize(ul, 0.0);

    velocity_.resize(ul, 0.0);
    froude_.resize(ul, 0.0);
    sigma_.resize(ul, 0.0);
    dqdh_.resize(ul, 0.0);
    new_flow_.resize(ul, 0.0);
    q1_.assign(ul, 0.0);
    area_old_.resize(ul, 0.0);
    bypassed_.assign(ul, 0);
    surf_area1_.resize(ul, 0.0);
    surf_area2_.resize(ul, 0.0);
    hrad1_.resize(ul, 0.0);
    width1_.resize(ul, 0.0);
    width2_.resize(ul, 0.0);
    h1_.resize(ul, 0.0);
    h2_.resize(ul, 0.0);
    fasnh_.resize(ul, 1.0);
    wcap_d1_.resize(ul, 0.0);
    wcap_d2_.resize(ul, 0.0);
    wcap_dm_.resize(ul, 0.0);

    // Build conduit index list. DUMMY cross-sections are excluded to match
    // legacy isTrueConduit (dynwave.c:411-414): a dummy conduit is never
    // momentum-solved — findNonConduitFlow passes the upstream node's
    // inflow + overflow straight through (conduit_getInflow). Solving it
    // here instead gives zero-area geometry, zero flow, and an upstream
    // node that fills without bound (221-h-h-si-units-elements node "1").
    conduit_idx_.clear();
    conduit_idx_.reserve(ul);
    for (int j = 0; j < n_links; ++j) {
        auto ujc = static_cast<std::size_t>(j);
        if (ctx.links.type[ujc] == LinkType::CONDUIT &&
            ctx.links.xsect_shape[ujc] != XsectShape::DUMMY)
            conduit_idx_.push_back(j);
    }
    n_conduits_ = static_cast<int>(conduit_idx_.size());

    // Pre-compute per-link invariants (shape flags, barrels, lengths)
    is_open_.resize(ul, 0);
    is_force_main_.resize(ul, 0);
    has_losses_.resize(ul, 0);
    barrels_d_.resize(ul, 1.0);
    cached_length_.resize(ul, 0.0);
    inv_length_.resize(ul, 0.0);

    const auto& links = ctx.links;
    const auto& CD = ctx.link_subtypes.conduits;
    for (int ci = 0; ci < n_conduits_; ++ci) {
        int j = conduit_idx_[static_cast<std::size_t>(ci)];
        auto uj = static_cast<std::size_t>(j);
        const auto ucr = static_cast<std::size_t>(ctx.link_subtypes.conduit_row(j));
        XsectShape shape = links.xsect_shape[uj];

        // POLYGON carries no shape code isOpenShape() can classify — a compiled
        // boundary's own is_open is authoritative there (mirrors the cheb-vs-
        // shape fallback in recomputeConduitLossOne below). Every other shape
        // uses upstream's legacy-faithful isOpenShape (Amax == 1), which also
        // covers DUMMY/POWER/IRREGULAR/STREET that this branch's older
        // four-shape test missed. This precompute feeds is_open_/
        // tile_is_open_, which every DYNWAVE crown-cap and slot-exclusion
        // check downstream reads, so getting it right here is what makes an
        // open POLYGON channel behave like RECT_OPEN instead of a closed pipe.
        if (shape == XsectShape::POLYGON) {
            const int cheb_i = links.xsect_cheb_idx[uj];
            is_open_[uj] =
                (cheb_i >= 0 && static_cast<std::size_t>(cheb_i) < ctx.cheb_sections.size()) &&
                ctx.cheb_sections[static_cast<std::size_t>(cheb_i)].is_open;
        } else {
            is_open_[uj] = isOpenShape(shape); // legacy xsect_isOpen (Amax == 1)
        }
        is_force_main_[uj] = (shape == XsectShape::FORCE_MAIN);
        has_losses_[uj] =
            (CD.loss_inlet[ucr] != 0.0 || CD.loss_outlet[ucr] != 0.0 || CD.loss_avg[ucr] != 0.0);
        barrels_d_[uj] = static_cast<double>(std::max(CD.barrels[ucr], 1));
        // legacy initLinks (flowrout.c:498): Conduit.q1 = newFlow / barrels.
        q1_[uj] = links.flow[uj] / barrels_d_[uj];
        double len = CD.mod_length[ucr];
        if (len <= 0.0)
            len = CD.length[ucr];
        cached_length_[uj] = len;
        inv_length_[uj] = (len > 0.0) ? 1.0 / len : 0.0;

        // Seed the conduit's initial mid-area from its initial flow depth,
        // matching legacy initLinks (flowrout.c:502): Conduit.a1 = a2 =
        // xsect_getAofY(xsect, newDepth). area_mid_ is copied into area_old_
        // at the top of the first execute() (the legacy "a2 = a1" of
        // initRoutingStep), so this value becomes the aOld used in step 0's
        // unsteady momentum term dq3 = 2·v·(aMid − aOld)·σ. Without it a
        // conduit that starts with flow (q0 ≠ 0, e.g. extran8a's IRREGULAR
        // 10081 with q0 = 20) began step 0 with aOld = 0 instead of its
        // normal-depth area (~25.9 ft²), biasing the first-step flow by
        // ~0.7 cfs and seeding a slowly-decaying startup transient.
        XSectParams xs0 = buildXSP(ctx, uj);
        area_mid_[uj] = xsect::getAofY(xs0, links.depth[uj]);
    }

    // Issue #272: the nodes an open-channel conduit joins (DUMMY conduits, absent from
    // conduit_idx_, are not channels). PARITY dynwave.c dynwave_init (Node.openCrown).
    node_open_link_.assign(static_cast<std::size_t>(n_nodes), 0);
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uj = static_cast<std::size_t>(conduit_idx_[static_cast<std::size_t>(ci)]);
        if (is_open_[uj]) {
            node_open_link_[static_cast<std::size_t>(links.node1[uj])] = 1;
            node_open_link_[static_cast<std::size_t>(links.node2[uj])] = 1;
        }
    }

    // Momentum category arrays
    category_.resize(ul, MomentumCategory::SKIP_DRY);

    // Phase A: build conduit-dense hot tile of timestep-invariant data.
    // Sized n_conduits_ so the inner loops index by ci with sequential
    // access — better L1 hit rate than sparse links.X[uj] reads.
    refreshConduitTile(ctx);

    // B2 threading: node→incident-conduit CSR for the parallel flow gather.
    buildConduitNodeCSR(ctx);

    // Virtual-junction pair table (empty for models without [VIRTUAL_JUNCTIONS]).
    buildVirtualJunctionPairs(ctx);

    // Anderson acceleration state arrays (allocated regardless; only used when enabled)
    aa_y_prev_.resize(un, 0.0);
    aa_g_prev_.resize(un, 0.0);
    aa_r_prev_.resize(un, 0.0);
    aa_skip_.resize(un, 0);

    // TPA initialization (issue #156 Phase 5): per-conduit constant slot
    // width w = g·A_full/a², a in PROJECT units converted like the other
    // length-per-time options.
    if (surcharge_method == SurchargeMethod::TPA) {
        const double ucf_len2 =
            ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
        const double a_fts = std::max(tpa_celerity / ucf_len2, 1.0);
        const auto ucn = static_cast<std::size_t>(n_conduits_);
        tpa_w_.assign(ucn, 0.0);
        tpa_latch_.assign(ucn, 0);
        tpa_latch_changed_.assign(ucn, 0);
        tpa_engaged_.assign(ucn, 0);
        if (const char* path = openswmm::io::trace_env("SWMM_TPA_BUDGET")) {
            if (tpa_budget_file_)
                std::fclose(tpa_budget_file_);
            tpa_budget_file_ = openswmm::io::fopen_write(path, "w");
            if (tpa_budget_file_) {
                const auto un = static_cast<std::size_t>(n_nodes);
                tpa_budget_dV_.assign(un, 0.0);
                tpa_budget_store_.assign(un, 0.0);
                tpa_budget_depth_.assign(un, 0.0);
                tpa_budget_engaged_prev_.assign(ucn, 0);
                tpa_budget_step_ = 0;
                std::fprintf(tpa_budget_file_,
                             "step,node,type,dV,dstore,gap,depth_old,depth_new,surf_area,"
                             "n_conduits,n_full_unengaged,n_switched,n_engaged\n");
            }
        }
        for (int ci = 0; ci < n_conduits_; ++ci) {
            const auto uj = static_cast<std::size_t>(conduit_idx_[static_cast<std::size_t>(ci)]);
            const double af = ctx.links.xsect_a_full[uj];
            tpa_w_[static_cast<std::size_t>(ci)] =
                (af > 0.0) ? GRAVITY * af / (a_fts * a_fts) : 0.0;
        }
    }

    // Dynamic Preissmann Slot (DPS) initialization
    if (surcharge_method == SurchargeMethod::DYNAMIC_SLOT) {
        // Convert c_pT from m/s to ft/s (internal units)
        dps_config_.c_pT = ctx.options.dps_target_celerity / ucf::FT_TO_M;
        dps_config_.alpha = std::max(ctx.options.dps_alpha, 2.0);
        dps_config_.r = std::max(ctx.options.dps_decay_time, 0.001);
        dps_config_.c_pT_sq = dps_config_.c_pT * dps_config_.c_pT;

        dps_.resize(static_cast<std::size_t>(n_conduits_));
        dps_As_iter_.assign(static_cast<std::size_t>(n_conduits_), 0.0);
        dps_link_slope_.assign(static_cast<std::size_t>(n_conduits_), 0.0);
        dps_node_slope_.assign(static_cast<std::size_t>(n_nodes_), 0.0);
        sim_time_ = 0.0;

        for (int ci = 0; ci < n_conduits_; ++ci) {
            int j = conduit_idx_[static_cast<std::size_t>(ci)];
            auto uj = static_cast<std::size_t>(j);
            auto uci = static_cast<std::size_t>(ci);

            // Skip open shapes — no slot needed
            if (is_open_[uj]) {
                dps_.P_hat_0[uci] = 1.0;
                dps_.P[uci] = dps_.P_hat[uci] = 1.0;
                continue;
            }

            // Compute gravity-wave celerity at full depth:
            // c_g = sqrt(g * hydraulic_depth) where hydraulic_depth = A_full / T_w
            double af = links.xsect_a_full[uj];
            double tw = links.xsect_w_max[uj];
            double l_D = (tw > 0.0) ? af / tw : 0.0;
            double c_g = (l_D > 0.0) ? std::sqrt(GRAVITY * l_D) : 1.0;

            // Initial Preissmann Number: P_hat_0 = c_pT / (alpha * c_g) (Eq. 23)
            dps_.P_hat_0[uci] = dps_config_.c_pT / (dps_config_.alpha * c_g);
            dps_.P_hat_0[uci] = std::max(dps_.P_hat_0[uci], 1.0);

            dps_.P[uci] = dps_.P_hat[uci] = dps_.P_hat_0[uci];
            dps_.As[uci] = 0.0;
            dps_.hs[uci] = 0.0;
            dps_.hs_prev_iter[uci] = 0.0;

            // T_s_target = g · A_C / c_pT².  This is the slot top width at
            // steady-state (P = 1) and follows directly from inverting Eq. 19
            // for the increment: dAs/dhs = g · A_C · P² / c_pT².  The per-iter
            // dynamic width is then T_s = T_s_target · P².
            dps_.T_s_target[uci] =
                (dps_config_.c_pT_sq > 0.0) ? (GRAVITY * af) / dps_config_.c_pT_sq : 0.0;

            dps_.surcharged[uci] = 0;
            dps_.t_s[uci] = 0.0;
        }
    }
}

// Issue #304 (S6-17): the outfall node whose stage boundary (FIXED, TIDAL or TIMESERIES) sets one
// end depth of a conduit, or -1. A FREE or NORMAL outfall's end depth follows the conduit's own
// flow and is left alone; a 2D-coupled surface outfall takes its head from the mesh.
int DWSolver::stageBoundaryEnd(const SimulationContext& ctx, int link) const {
    const auto uj = static_cast<std::size_t>(link);
    for (const int n : {ctx.links.node2[uj], ctx.links.node1[uj]}) {
        if (n < 0 || ctx.nodes.type[static_cast<std::size_t>(n)] != NodeType::OUTFALL)
            continue;
        const auto un = static_cast<std::size_t>(n);
        if (un < ctx.surface_outfall_link_limit.size() &&
            std::isfinite(ctx.surface_outfall_link_limit[un]))
            return -1;
        const int row = ctx.node_subtypes.outfall_row(n);
        if (row < 0)
            return -1;
        const auto bc = ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(row)];
        return bc == OutfallType::FIXED || bc == OutfallType::TIDAL || bc == OutfallType::TIMESERIES
                   ? n
                   : -1;
    }
    return -1;
}

double DWSolver::stageEndDepth(int ci, double node_depth, bool at_node2) const {
    const auto uci = static_cast<std::size_t>(ci);
    const double z_off = at_node2 ? tile_z2_off_[uci] : tile_z1_off_[uci];
    double y = std::max(node_depth - z_off, FUDGE);
    const bool slot_mode = surcharge_method == SurchargeMethod::SLOT ||
                           surcharge_method == SurchargeMethod::DYNAMIC_SLOT;
    if (!slot_mode)
        y = std::min(y, tile_y_full_[uci]);
    return y;
}

void DWSolver::seedOpeningVolumes(SimulationContext& ctx) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;
    // The first step sets the outfall stages before it reads the node heads (Router::step).
    // Read them the same way here, then put the outfalls back: the step applies them itself.
    std::vector<std::pair<double, double>> outfall_state(static_cast<std::size_t>(n_nodes_));
    for (int i = 0; i < n_nodes_; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        outfall_state[ui] = {nodes.depth[ui], nodes.head[ui]};
    }
    outfall::setAllOutfallDepths(ctx, 0.0);
    const bool slot_mode = surcharge_method == SurchargeMethod::SLOT ||
                           surcharge_method == SurchargeMethod::DYNAMIC_SLOT;
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        const int j = conduit_idx_[uci];
        const auto uj = static_cast<std::size_t>(j);
        const int n1 = links.node1[uj];
        const int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0 || ctx.link_subtypes.conduit_row(j) < 0)
            continue;
        const double yf = links.xsect_y_full[uj];
        const double af = links.xsect_a_full[uj];
        if (yf <= 0.0 || af <= 0.0)
            continue;
        // The end depths legacy initLinks averages for the seed below: from the node heads (a LID
        // node's port head, issue #294) behind the offsets, floored at 0 rather than at the first
        // step's FUDGE, capped at the full depth unless a slot is in use. With FUDGE, a dry end
        // against a stage of exactly twice the crown averaged above the crown and seeded a slot
        // that legacy does not (benchmarks backinflow-slot).
        double y1 =
            std::max(lidnode::portDepth(ctx, n1, links.offset1[uj]) - links.offset1[uj], 0.0);
        double y2 =
            std::max(lidnode::portDepth(ctx, n2, links.offset2[uj]) - links.offset2[uj], 0.0);
        if (!slot_mode) {
            y1 = std::min(y1, yf);
            y2 = std::min(y2, yf);
        }
        const double y = 0.5 * (y1 + y2);
        const bool closed = is_open_[uj] == 0;
        const double wm = links.xsect_w_max[uj];

        // A closed conduit whose ends average above its crown holds the slot's water from the
        // first step: seed the mid-point area the step starts from (issues #249, #250).
        double dps_area = 0.0; // DYNAMIC_SLOT: af + As above the crown
        if (closed && y > yf) {
            if (surcharge_method == SurchargeMethod::SLOT) {
                if (getSlotWidth(y, yf, wm, !closed) > 0.0)
                    area_mid_[uj] = af + slotArea(y, yf, wm);
            } else if (surcharge_method == SurchargeMethod::DYNAMIC_SLOT) {
                // DYNAMIC_SLOT accumulates dAs = T_s * dhs with T_s = T_s_target * P^2
                // (applyDPSGeometry). A conduit that starts pressurized holds the area
                // one increment from a dry start to this head gives at the initial P;
                // the anchor moves with it so the first geometry pass adds nothing.
                const double hs = y - yf;
                const double ts = dps_.T_s_target[uci] * dps_.P[uci] * dps_.P[uci];
                if (ts > 0.0) {
                    dps_.As[uci] = ts * hs;
                    dps_.hs[uci] = hs;
                    dps_.hs_prev_iter[uci] = hs;
                    dps_As_iter_[uci] = dps_.As[uci];
                    dps_area = af + dps_.As[uci];
                    area_mid_[uj] = dps_area;
                }
            }
        }

        const double vol = openingVolume(ctx, j, dps_area);
        links.volume[uj] = vol;
        links.old_volume[uj] = vol;
    }
    for (int i = 0; i < n_nodes_; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (nodes.type[ui] == NodeType::OUTFALL) {
            nodes.depth[ui] = outfall_state[ui].first;
            nodes.head[ui] = outfall_state[ui].second;
        }
    }
}

// ============================================================================
// refreshConduitTile — Phase A: gather timestep-invariant SoA fields into a
//                       conduit-dense tile for fast inner-loop access.
//
// Each ci-indexed read in the Picard hot path now hits a contiguous block
// of memory holding 8 doubles per cache line. Compared to sparse
// links.X[conduit_idx_[ci]] / nodes.X[links.node1[uj]] indirection, this
// removes ~3–4 wasted L1 fills per conduit per Picard iteration.
//
// Fields gathered are constants throughout the simulation (network topology,
// cross-section dimensions, conveyance parameters) so the gather runs ONCE
// at init, not per timestep or per Picard iter.
// ============================================================================

void DWSolver::refreshConduitTile(const SimulationContext& ctx) {
    auto nc = static_cast<std::size_t>(n_conduits_);
    tile_uj_.resize(nc);
    tile_crow_.resize(nc);
    tile_n1_.resize(nc);
    tile_n2_.resize(nc);
    tile_inv1_elev_.resize(nc);
    tile_inv2_elev_.resize(nc);
    tile_z1_off_.resize(nc);
    tile_z2_off_.resize(nc);
    tile_y_full_.resize(nc);
    tile_a_full_.resize(nc);
    tile_r_full_.resize(nc);
    tile_w_max_.resize(nc);
    tile_length_.resize(nc);
    tile_inv_length_.resize(nc);
    tile_links_length_.resize(nc);
    tile_beta_.resize(nc);
    tile_q_max_.resize(nc);
    tile_rough_factor_.resize(nc);
    tile_barrels_d_.resize(nc);
    tile_is_open_.resize(nc);
    tile_is_force_main_.resize(nc);
    tile_is_closed_.resize(nc);
    tile_has_losses_.resize(nc);
    tile_xsect_batch_shape_.resize(nc);
    tile_shape_.resize(nc);
    tile_has_offset_.resize(nc);
    tile_culvert_code_.resize(nc);
    tile_slope_.resize(nc);
    tile_q_limit_.resize(nc);
    tile_loss_inlet_.resize(nc);
    tile_loss_outlet_.resize(nc);
    tile_loss_avg_.resize(nc);
    tile_roughness_.resize(nc);
    tile_fm_sbot_.resize(nc);
    tile_fm_rbot_.resize(nc);
    tile_has_flap_gate_.resize(nc);
    tile_direction_.resize(nc);
    // Reverse map sized n_links_, -1 for non-conduits
    tile_uj_to_ci_.assign(static_cast<std::size_t>(n_links_), -1);

    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    const auto& CD = ctx.link_subtypes.conduits;
    // Phase 6 Stage D: the side-tables are populated by parse/resolve/Router::init
    // (which all run before this, during router_.init) so the tile gathers its
    // conduit invariants directly from ConduitData.
    for (int ci = 0; ci < n_conduits_; ++ci) {
        auto uci = static_cast<std::size_t>(ci);
        int j = conduit_idx_[uci];
        auto uj = static_cast<std::size_t>(j);
        const auto ucr = static_cast<std::size_t>(ctx.link_subtypes.conduit_row(j));
        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        auto un1 = static_cast<std::size_t>(n1);
        auto un2 = static_cast<std::size_t>(n2);

        tile_uj_[uci] = j;
        tile_crow_[uci] = static_cast<int>(ucr);
        tile_n1_[uci] = n1;
        tile_n2_[uci] = n2;
        tile_inv1_elev_[uci] = nodes.invert_elev[un1];
        tile_inv2_elev_[uci] = nodes.invert_elev[un2];
        tile_z1_off_[uci] = links.offset1[uj];
        tile_z2_off_[uci] = links.offset2[uj];
        tile_y_full_[uci] = links.xsect_y_full[uj];
        tile_a_full_[uci] = links.xsect_a_full[uj];
        tile_r_full_[uci] = links.xsect_r_full[uj];
        tile_w_max_[uci] = links.xsect_w_max[uj];
        tile_length_[uci] = cached_length_[uj];
        tile_inv_length_[uci] = inv_length_[uj];
        tile_links_length_[uci] =
            (CD.true_length[ucr] > 0.0) ? CD.true_length[ucr] : CD.length[ucr];
        tile_beta_[uci] = CD.beta[ucr];
        tile_q_max_[uci] = CD.q_max[ucr];
        tile_rough_factor_[uci] = CD.rough_factor[ucr];
        tile_barrels_d_[uci] = barrels_d_[uj];
        tile_is_open_[uci] = is_open_[uj];
        tile_is_force_main_[uci] = is_force_main_[uj];
        tile_is_closed_[uci] = links.is_closed[uj] ? 1 : 0;
        tile_has_losses_[uci] = has_losses_[uj];
        tile_xsect_batch_shape_[uci] = links.xsect_batch_shape[uj];
        tile_shape_[uci] = links.xsect_shape[uj];
        tile_has_offset_[uci] = (links.offset1[uj] > 0.0 || links.offset2[uj] > 0.0) ? 1 : 0;
        tile_culvert_code_[uci] = CD.culvert_code[ucr];
        tile_slope_[uci] = CD.slope[ucr];
        tile_q_limit_[uci] = links.q_limit[uj];
        tile_loss_inlet_[uci] = CD.loss_inlet[ucr];
        tile_loss_outlet_[uci] = CD.loss_outlet[ucr];
        tile_loss_avg_[uci] = CD.loss_avg[ucr];
        tile_roughness_[uci] = CD.roughness[ucr];
        tile_fm_sbot_[uci] = links.xsect_s_bot[uj];
        tile_fm_rbot_[uci] = links.xsect_r_bot[uj];
        tile_has_flap_gate_[uci] = links.has_flap_gate[uj] ? 1 : 0;
        tile_direction_[uci] = static_cast<int8_t>(links.direction[uj]);
        tile_uj_to_ci_[uj] = ci;
    }
}

// ============================================================================
// buildConduitNodeCSR — node→incident-conduit adjacency for the parallel
//                       node-centric flow gather (built once at init).
//
// Entries per node are stored in ascending conduit LINK index, with the
// node1-end entry preceding the node2-end entry of the same link — exactly
// the per-node projection of the serial per-link scatter order (legacy
// dynwave.c:385-388 iterates links ascending; each link updates node1 then
// node2). gatherConduitNodeFlows therefore performs the identical FP
// accumulation sequence per node accumulator — bit-exact at any thread count.
// ============================================================================

void DWSolver::buildConduitNodeCSR(const SimulationContext& ctx) {
    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    const auto un = static_cast<std::size_t>(n_nodes_);

    // Degree count over conduit ends
    csr_row_.assign(un + 1, 0);
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uj = static_cast<std::size_t>(conduit_idx_[static_cast<std::size_t>(ci)]);
        const int n1 = links.node1[uj];
        const int n2 = links.node2[uj];
        if (n1 >= 0 && n1 < n_nodes_)
            ++csr_row_[static_cast<std::size_t>(n1) + 1];
        if (n2 >= 0 && n2 < n_nodes_)
            ++csr_row_[static_cast<std::size_t>(n2) + 1];
    }
    for (std::size_t i = 0; i < un; ++i)
        csr_row_[i + 1] += csr_row_[i];

    const std::size_t n_entries = static_cast<std::size_t>(csr_row_[un]);
    csr_link_.assign(n_entries, 0);
    csr_is_n2_.assign(n_entries, 0);
    csr_other_outfall_.assign(n_entries, 0);
    csr_crow_.assign(n_entries, 0);
    csr_barrels_d_.assign(n_entries, 1.0);

    // Fill in ascending conduit link index (conduit_idx_ is ascending-j), so
    // each node's entry list is automatically in serial-scatter order.
    std::vector<int> cursor(csr_row_.begin(), csr_row_.end() - 1);
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const int j = conduit_idx_[static_cast<std::size_t>(ci)];
        const auto uj = static_cast<std::size_t>(j);
        const int n1 = links.node1[uj];
        const int n2 = links.node2[uj];
        const bool of1 = (n1 >= 0 && n1 < n_nodes_ &&
                          nodes.type[static_cast<std::size_t>(n1)] == NodeType::OUTFALL);
        const bool of2 = (n2 >= 0 && n2 < n_nodes_ &&
                          nodes.type[static_cast<std::size_t>(n2)] == NodeType::OUTFALL);
        if (n1 >= 0 && n1 < n_nodes_) {
            const auto k = static_cast<std::size_t>(cursor[static_cast<std::size_t>(n1)]++);
            csr_link_[k] = j;
            csr_is_n2_[k] = 0;
            csr_other_outfall_[k] = of2 ? 1 : 0;
            csr_crow_[k] = tile_crow_[static_cast<std::size_t>(ci)];
            csr_barrels_d_[k] = tile_barrels_d_[static_cast<std::size_t>(ci)];
        }
        if (n2 >= 0 && n2 < n_nodes_) {
            const auto k = static_cast<std::size_t>(cursor[static_cast<std::size_t>(n2)]++);
            csr_link_[k] = j;
            csr_is_n2_[k] = 1;
            csr_other_outfall_[k] = of1 ? 1 : 0;
            csr_crow_[k] = tile_crow_[static_cast<std::size_t>(ci)];
            csr_barrels_d_[k] = tile_barrels_d_[static_cast<std::size_t>(ci)];
        }
    }
}

// ============================================================================
// buildVirtualJunctionPairs — vjunc_ pair table (built once at init, post-CSR)
// ============================================================================
//
// One row per virtual junction. Orientation is recorded AFTER the adverse-
// slope reversal in PostParseResolver, so up_link/dn_link reflect the actual
// node1/node2 wiring. A pair with a through orientation (node2(up) == node ==
// node1(dn)) gets the full §3.2 momentum coupling; sag/peak orientations
// (both conduits pointing into or out of the node) still get zero-storage
// continuity but skip the directional pair coupling.

void DWSolver::buildVirtualJunctionPairs(const SimulationContext& ctx) {
    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    const auto& CD = ctx.link_subtypes.conduits;

    vjunc_.clear();
    vj_pair_n1_.assign(static_cast<std::size_t>(n_links_), -1);
    vj_pair_n2_.assign(static_cast<std::size_t>(n_links_), -1);
    vj_wet_floor_.assign(static_cast<std::size_t>(n_nodes_), 0.0);

    std::vector<int> row_of_node(static_cast<std::size_t>(n_nodes_), -1);
    for (int i = 0; i < n_nodes_; ++i) {
        if (i < static_cast<int>(nodes.is_virtual.size()) &&
            nodes.is_virtual[static_cast<std::size_t>(i)]) {
            row_of_node[static_cast<std::size_t>(i)] = static_cast<int>(vjunc_.size());
            VJuncPair p;
            p.node = i;
            vjunc_.push_back(p);
        }
    }
    if (vjunc_.empty())
        return;

    for (int j = 0; j < n_links_; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (links.type[uj] != LinkType::CONDUIT)
            continue;
        for (const bool at_node1 : {true, false}) {
            const int n = at_node1 ? links.node1[uj] : links.node2[uj];
            if (n < 0 || n >= n_nodes_)
                continue;
            const int r = row_of_node[static_cast<std::size_t>(n)];
            if (r < 0)
                continue;
            VJuncPair& p = vjunc_[static_cast<std::size_t>(r)];
            if (p.link_a < 0)
                p.link_a = j;
            else if (p.link_b < 0)
                p.link_b = j;
            // A chain link belongs to two pairs — record each end separately
            // (the old single vj_of_link_ map was last-write-wins, which left
            // interior links coupled only to their downstream pair: the
            // upwinding mechanism never fired and the convective correction
            // was applied one-sided).
            if (at_node1)
                vj_pair_n1_[uj] = r;
            else
                vj_pair_n2_[uj] = r;
        }
    }

    for (VJuncPair& p : vjunc_) {
        if (p.link_a < 0 || p.link_b < 0)
            continue; // validation rejects these
        const auto ua = static_cast<std::size_t>(p.link_a);
        const auto ub = static_cast<std::size_t>(p.link_b);

        // Through orientation: node2 of one conduit and node1 of the other.
        if (links.node2[ua] == p.node && links.node1[ub] == p.node) {
            p.up_link = p.link_a;
            p.dn_link = p.link_b;
            p.through = 1;
        } else if (links.node2[ub] == p.node && links.node1[ua] == p.node) {
            p.up_link = p.link_b;
            p.dn_link = p.link_a;
            p.through = 1;
        } else {
            p.through = 0; // sag (both node2) or peak (both node1)
        }

        const int ca = ctx.link_subtypes.conduit_row(p.link_a);
        const int cb = ctx.link_subtypes.conduit_row(p.link_b);
        const double la = (ca >= 0) ? CD.length[static_cast<std::size_t>(ca)] : 0.0;
        const double lb = (cb >= 0) ? CD.length[static_cast<std::size_t>(cb)] : 0.0;
        p.lambda = 0.5 * (la + lb);

        // Wetting floor for a fed pair: end and mid widths both at the seed
        // depth, through the same (w_end + w_mid)·L/4 per-link accumulation
        // computeLinkGeometry feeds the node — two links ⇒ w·(L_a+L_b)/2 —
        // per barrel. Read by setNodeDepth only while the node carries a
        // lateral inflow (plans/VJ_LATERAL_INFLOW_PLAN_2026-09-04.md §E2).
        {
            const XSectParams xs = buildXSP(ctx, ua);
            const double y_seed = kVjWetSeedFrac * links.xsect_y_full[ua];
            const double w_seed = (y_seed > 0.0) ? xsect::getWofY(xs, y_seed) : 0.0;
            const int barrels = (ca >= 0) ? CD.barrels[static_cast<std::size_t>(ca)] : 1;
            vj_wet_floor_[static_cast<std::size_t>(p.node)] =
                w_seed * p.lambda * static_cast<double>(barrels);
        }
    }
}

// ============================================================================
// vjPrepareIteration — per-Picard-iteration virtual-junction pair cache
// ============================================================================
//
// Computes for each through pair: the shared junction sigma from the
// through-flow Froude number (velocity from the pair-average discharge and
// the junction-end area, hydraulic depth from the junction-end area/width —
// both evaluated from the shared node head on the identical cross-section),
// the cross-junction upwind states (up-link mid area / hyd. radius), and in
// FULL momentum mode the cross-junction convective correction
//   dq4_j = dt · σ_j · [(v²A)_dn,mid − (v²A)_up,mid] / Λ .
// Uses the pre-STEP-E geometry of this iteration; when the pair surcharges
// the per-link kernels force sig = 0 anyway (closed-full), so the small
// slot-override inconsistency is irrelevant.

void DWSolver::vjPrepareIteration(const SimulationContext& ctx, double dt) {
    const auto& links = ctx.links;
    const bool full_momentum = (ctx.options.virtual_junction_momentum == 1);

    for (VJuncPair& p : vjunc_) {
        p.active = 0;
        p.dirn = 0;
        p.dq4j = 0.0;
        if (!p.through || p.up_link < 0 || p.dn_link < 0)
            continue;

        // Inlet junctions run mechanism 1 (zero storage) ONLY. Mechanisms 2-4
        // — the shared junction sigma, the cross-junction upwind state and the
        // dq4_j convective correction — assume a SEALED pair with no lateral
        // exchange at the node; an inlet junction is unsealed (it floods) and
        // carries a capture sink, so leaving p.active at 0 keeps the pair's
        // per-link momentum treatment. See
        // plans/INLET_JUNCTION_IMPLEMENTATION_PLAN_2026-09-05.md §4.1.
        if (p.node >= 0 && static_cast<std::size_t>(p.node) < ctx.nodes.is_inlet.size() &&
            ctx.nodes.is_inlet[static_cast<std::size_t>(p.node)] != 0)
            continue;

        const auto uu = static_cast<std::size_t>(p.up_link);
        const auto ud = static_cast<std::size_t>(p.dn_link);
        const auto ucu = static_cast<std::size_t>(tile_uj_to_ci_[uu]);
        const auto ucd = static_cast<std::size_t>(tile_uj_to_ci_[ud]);

        // Junction-end state from the up-link's downstream end (same node
        // head, identical xsect ⇒ same as the dn-link's upstream end).
        const double aj = area2_[uu];
        const double wj = width2_[uu];
        if (aj <= FUDGE)
            continue; // dry junction — per-link behaviour

        // #144: the junction through-flow velocity and the upwind state handed
        // to the neighbour's aWtd are momentum quantities, so both use
        // conveyance areas. `dh` keeps `aj` — the hydraulic depth is a
        // free-surface property, and a surcharged closed pipe leaves width2_
        // at the crown-capped value so the wj > FUDGE gate already zeroes it.
        const double ajFull = links.xsect_a_full[uu];
        const double qU = links.flow[uu] / tile_barrels_d_[ucu];
        const double qD = links.flow[ud] / tile_barrels_d_[ucd];
        double vj = 0.5 * (qU + qD) / conveyArea(aj, ajFull);
        if (std::fabs(vj) > MAX_VELOCITY)
            vj = (vj > 0.0) ? MAX_VELOCITY : -MAX_VELOCITY;

        const double dh = (wj > FUDGE) ? aj / wj : 0.0;
        const double frj = (dh > 0.0) ? std::fabs(vj) / std::sqrt(constants::GRAVITY * dh) : 0.0;
        p.sigma_j = std::max(0.0, std::min(1.0, 2.0 * (1.0 - frj)));

        p.a_up_mid = conveyArea(area_mid_[uu], ajFull);
        p.r_up_mid = hrad_mid_[uu];
        p.active = 1;
        // Coherent signed through-flow: momentum is transmitted across the
        // node only when both conduits carry flow the same way through it.
        // Opposing/still flows (seiche antinode, converging fill fronts)
        // have no momentum stream to transmit — the correction must vanish.
        if (qU >= 0.0 && qD >= 0.0 && qU + qD > 0.0)
            p.dirn = 1;
        else if (qU <= 0.0 && qD <= 0.0 && qU + qD < 0.0)
            p.dirn = -1;

        if (full_momentum && p.lambda > 0.0 && p.dirn != 0) {
            const double aMu = std::max(area_mid_[uu], FUDGE);
            const double aMd = std::max(area_mid_[ud], FUDGE);
            const double vu = qU / aMu;
            const double vd = qD / aMd;
            // MEASURED DEFECT (2026-08-14, epaswmm5_qa suites/swashes
            // runs/_fv_vj_probe/vj_full_sign_test.py). This term is
            // SIGN-INVERTED relative to the per-link convective term it
            // supplements. At constant Q, Δ(v²A) = Q²Δ(1/A) = −v²ΔA, whereas
            // the per-link dq4 = σ·v²·(A₂−A₁)/L below is the correct
            // non-conservative EXTRAN form (d(v²A)/dx = −v²dA/dx at constant
            // Q is exactly what makes gA·dH/dx = v²dA/dx − gA·Sf reproduce
            // the steady momentum equation at σ=1). Negating dq4j on
            // macdonald-periodic restores mass conservation outright at
            // dx=10 (−224.2 % → 0.000 %) and moves the depth bias from +0.629
            // to +0.135 velocity heads. It does NOT make FULL useful: even
            // sign-corrected it is l1 5.24 % against BASIC's 0.163 % and
            // plain DW's 0.141 %, because dq4j is also added to BOTH adjacent
            // links (2485/2503) on top of each link's own full-length dq4, so
            // the convective term is applied ~3x. Attributing it to one side
            // instead is worse still (l1 86-103 %). No term-level correction
            // salvages this; see plans/VJ_MOMENTUM_SCOPE.md Phase 3.
            p.dq4j = dt * p.sigma_j * (vd * vd * aMd - vu * vu * aMu) / p.lambda;
        }
    }
}

// ============================================================================
// vjAccumulateResiduals — post-step momentum-residual diagnostic
// ============================================================================
//
// R_j = (Q²/A)_up,end − (Q²/A)_dn,start + g·Ā·(y_up,end − y_dn,start)
// per barrel, evaluated at the converged state of the routing step. With
// equal cross-sections and matching end depths the hydrostatic terms cancel
// exactly; the mean-area form keeps the diagnostic first-order accurate when
// flow-classification patches leave the two end depths unequal. Mirrored
// into ctx.vj_diag for the .rpt Virtual Junction Summary.

void DWSolver::vjAccumulateResiduals(SimulationContext& ctx) {
    if (vjunc_.empty())
        return;

    auto& d = ctx.vj_diag;
    if (d.node_idx.size() != vjunc_.size()) {
        d.clear();
        for (const VJuncPair& p : vjunc_) {
            d.node_idx.push_back(p.node);
            d.up_link.push_back(p.up_link);
            d.dn_link.push_back(p.dn_link);
            d.resid_max.push_back(0.0);
            d.resid_sum.push_back(0.0);
            d.resid_n.push_back(0);
        }
    }

    const auto& links = ctx.links;
    for (std::size_t r = 0; r < vjunc_.size(); ++r) {
        VJuncPair& p = vjunc_[r];
        if (!p.through || p.up_link < 0 || p.dn_link < 0)
            continue;
        const auto uu = static_cast<std::size_t>(p.up_link);
        const auto ud = static_cast<std::size_t>(p.dn_link);
        const double aU = area2_[uu];
        const double aD = area1_[ud];
        if (aU <= FUDGE || aD <= FUDGE)
            continue;

        const auto ucu = static_cast<std::size_t>(tile_uj_to_ci_[uu]);
        const auto ucd = static_cast<std::size_t>(tile_uj_to_ci_[ud]);
        const double qU = links.flow[uu] / tile_barrels_d_[ucu];
        const double qD = links.flow[ud] / tile_barrels_d_[ucd];

        const double flux = qU * qU / aU - qD * qD / aD;
        const double hyd = constants::GRAVITY * 0.5 * (aU + aD) * (depth2_[uu] - depth1_[ud]);
        const double R = flux + hyd;
        const double aR = std::fabs(R);

        p.resid_max = std::max(p.resid_max, aR);
        p.resid_sum += aR;
        ++p.resid_n;
        d.resid_max[r] = p.resid_max;
        d.resid_sum[r] = p.resid_sum;
        d.resid_n[r] = p.resid_n;
    }
}

// ============================================================================
// setNumThreads — configure OpenMP parallelism
// ============================================================================

#if defined(__APPLE__)
// Pin the calling thread's QoS to USER_INTERACTIVE so the macOS scheduler
// keeps it on P-cores. Called once per team thread from the persistent
// parallel region prologue in execute() (thread_local latch). Errors are
// ignored — QoS is a scheduling hint, not a correctness requirement.
/**
 * @brief Apply a once-per-thread Apple scheduling hint for persistent solver workers.
 *
 * On Apple builds sets current pthread QoS to USER_INTERACTIVE once through a thread-local latch;
 * ignores platform failure because this is a performance hint. Does not pin affinity, query a core
 * identifier or change hydraulic state.
 */
static void darwinPinThreadToPerfCores() {
    static thread_local bool applied = false;
    if (!applied) {
        (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        applied = true;
    }
}
#endif

static double chamberPipeVolumeChange(const SimulationContext& ctx, int node, int link,
                                      double area1, double area2, const double* iteration_depth);

void DWSolver::setNumThreads(int n, std::vector<std::string>* warnings) {
    // A/B override: SWMM_DW_THREADS=<N> forces the DW Picard thread count,
    // bypassing the model-size gate below (unset or invalid → normal path).
    // Results are bit-identical at any thread count (single-producer writes,
    // integer-only cross-thread combines), so this is timing-only.
    if (const char* e = std::getenv("SWMM_DW_THREADS")) {
        const int forced = std::atoi(e);
        if (forced >= 1) {
            num_threads_ = forced;
            if (warnings) {
                char buf[160];
                std::snprintf(buf, sizeof buf,
                              "Dynamic-wave thread count forced to %d by the "
                              "SWMM_DW_THREADS environment variable ([OPTIONS] THREADS "
                              "ignored for dynamic wave).",
                              forced);
                warnings->emplace_back(buf);
            }
            return;
        }
    }

    // Resolution rules (THREADS = 0 auto vs explicit N, model-size gate,
    // Apple Silicon P-core clamp for auto only) live in ThreadInfo so the
    // C API's swmm_get_effective_threads() reports exactly what runs here.
    num_threads_ = threadinfo::dwThreads(n, n_conduits_, warnings);
}

// ============================================================================
// Main execute -- Picard iteration
// ============================================================================

int DWSolver::execute(SimulationContext& ctx, double dt,
                      DWSolver::NonConduitFlowFunc non_conduit_fn) {
    int steps = 0;
    bool converged = false;

    // Per-timestep constant
    last_step_ = dt;
    dt_gravity_ = dt * GRAVITY;

    // Zero-loss latch (see recomputeConduitLossOne): flips permanently the
    // first time a nonzero loss becomes possible. Hoisted out of the former
    // per-iteration loss pass — evap_rate is fixed for the whole execute()
    // call, so the per-iteration latch update was equivalent to this
    // per-step one. Keeping the member read-only inside the Picard loop also
    // makes it safely readable by every team thread.
    if (evap_rate > 0.0 || any_conduit_seep_)
        losses_all_zero_ = false;

    {
        const auto& lid_state = ctx.node_subtypes.storages.lid_state;
        any_lid_active_ = std::any_of(lid_state.begin(), lid_state.end(),
                                      [](const auto& s) { return !s.cells.empty(); });
    }

    // The node gather books a conduit's evap/seep loss only when it is nonzero.
    // While the latch holds nothing in this call rewrites the stored rates, so
    // one scan decides for every Picard iteration of the step. (They need not
    // be zero under the latch: a split run's network process is handed them.)
    {
        const auto& CD = ctx.link_subtypes.conduits;
        const auto nonzero = [](double r) { return r != 0.0; };
        gather_losses_ = !losses_all_zero_ ||
                         std::any_of(CD.evap_loss_rate.begin(), CD.evap_loss_rate.end(), nonzero) ||
                         std::any_of(CD.seep_loss_rate.begin(), CD.seep_loss_rate.end(), nonzero);
    }

    // Save area_mid from PREVIOUS TIMESTEP for the unsteady momentum term.
    // This must happen ONCE per timestep, BEFORE the iteration loop, matching
    // legacy dynwave.c:280 which sets a2 = a1 in initRoutingStep().
    // area_mid_ still holds the final midpoint areas from the previous timestep.
    std::copy(area_mid_.begin(), area_mid_.end(), area_old_.begin());

    // TPA latch (issue #156 Phase 5): advanced once per routing step from the
    // last committed state, so Picard/Anderson iterate a FIXED operator.
    if (surcharge_method == SurchargeMethod::TPA) {
        if (tpa_budget_file_)
            tpaBudgetSnapshot(ctx);
        updateTpaLatch(ctx);
    }

    // Clear bypass flags at the start of each timestep
    // (matching legacy initRoutingStep: Link[i].bypassed = FALSE)
    std::fill(bypassed_.begin(), bypassed_.end(), uint8_t{0});

    // Refresh the node-invariant tile for this step (see NodeTile). One
    // sequential pass here replaces seven scattered array reads per node per
    // Picard iteration inside setNodeDepth/updateNodeDepths.
    {
        const auto& nd = ctx.nodes;
        if (node_tile_.size() != static_cast<std::size_t>(n_nodes_))
            node_tile_.resize(static_cast<std::size_t>(n_nodes_));
        if (node_flags_.size() != static_cast<std::size_t>(n_nodes_))
            node_flags_.resize(static_cast<std::size_t>(n_nodes_));
        bool any_chamber = false;
        unit_sys_ = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        for (int i = 0; i < n_nodes_; ++i) {
            auto ui = static_cast<std::size_t>(i);
            NodeTile& t = node_tile_[ui];
            t.full_depth = nd.full_depth[ui];
            t.y_crown = nd.crown_elev[ui] - nd.invert_elev[ui];
            t.invert_elev = nd.invert_elev[ui];
            t.ponded_area = nd.ponded_area[ui];
            t.sur_depth = nd.sur_depth[ui];
            t.full_volume = nd.full_volume[ui];
            t.rpt_full_volume = nd.rpt_full_volume[ui];
            t.degree = nd.degree[ui];
            t.is_storage = (nd.type[ui] == NodeType::STORAGE || nd.storage_area[ui] > 0.0) ? 1 : 0;
            t.is_outfall = (nd.type[ui] == NodeType::OUTFALL) ? 1 : 0;
            t.is_virtual = (ui < nd.is_virtual.size() && nd.is_virtual[ui]) ? 1 : 0;
            // Issue #272: a plain junction an open channel joins (no chamber, wet well, virtual
            // or capture role), whose full depth rises above the channel's crown and no surcharge
            // depth seals. PARITY dynwave.c dynwave_init (Node.openCrown).
            const bool capture =
                ui < ctx.inlet_capture_node.size() && ctx.inlet_capture_node[ui] != 0;
            t.open_crown = (nd.type[ui] == NodeType::JUNCTION && nd.storage_area[ui] == 0.0 &&
                            t.rpt_full_volume == 0.0 && !t.is_virtual && !capture &&
                            t.sur_depth == 0.0 && t.full_depth - t.y_crown > FUDGE &&
                            ui < node_open_link_.size() && node_open_link_[ui])
                               ? 1
                               : 0;
            // Step-constant classes (see node_flags_): the same expressions the
            // Picard loop evaluated per node per iteration.
            node_flags_[ui] = static_cast<uint8_t>(
                (ctx.nodeMayPond(ui) ? kNodeMayPond : 0) |
                (ctx.coupledPondOpen(ui) ? kNodePondOpen : 0) | (capture ? kNodeCapture : 0) |
                ((ui < nd.is_inlet.size() && nd.is_inlet[ui] != 0) ? kNodeInlet : 0) |
                (nd.storage_area[ui] > 0.0 ? kNodeChamber : 0) |
                (nd.storage_area[ui] == 0.0 ? kNodeNoArea : 0));
            any_chamber = any_chamber || nd.storage_area[ui] > 0.0;
        }
        any_chamber_node_ = any_chamber;
    }

    // ------------------------------------------------------------------------
    // Persistent-team Picard loop (B2 threading).
    //
    // ONE `omp parallel` region wraps the whole Picard iteration loop, so the
    // team is forked once per ROUTING STEP instead of once per phase per
    // iteration (legacy findLinkFlows/findNodeDepths each fork per iteration
    // — the barrier/fork churn is why legacy threading is net-negative at
    // ~1000 links). Serial phases run inside `omp single`; the momentum and
    // node-depth loops are orphaned `omp for` worksharing constructs binding
    // to this team.
    //
    // Loop control (`steps`, `converged`) is REPLICATED per thread: every
    // thread computes it from shared data that is only read behind barriers,
    // so all replicas are identical and all threads take the same branches —
    // required, since OpenMP demands every thread encounter the same sequence
    // of worksharing constructs.
    //
    // BIT-EXACTNESS: every parallel loop writes disjoint single-producer
    // elements (per-link / per-node), and the only cross-thread combine is an
    // integer unconverged-node count (order-free). Results are therefore
    // bit-identical at any thread count, and identical to the pre-threading
    // serial phase order (which matches legacy dynwave_execute).
    //
    // At num_threads_ == 1 the `if` clause keeps the region inactive (team of
    // one; barriers/singles are no-ops on the encountering thread).
    // ------------------------------------------------------------------------
    int steps_final = 0;
    bool converged_final = false;
    int unconv_shared = 0; // shared team tally (see updateNodeDepthsTeam)
    const bool has_nc = static_cast<bool>(non_conduit_fn);
    // Phase timers (OPENSWMM_PERF): the master thread's wall time per phase, each with the
    // barrier that ends it. initNodeStates is nowait, so its tail lands in geometry.
    const bool perf_on = perf::enabled();

#pragma omp parallel num_threads(num_threads_) if (num_threads_ > 1) default(shared)
    {
#if defined(__APPLE__)
        // One-time per pool thread (thread_local latch inside): QoS pin to
        // P-cores. Without it, macOS may schedule active-spinning team
        // threads onto E-cores, making every barrier wait on an E-core
        // straggler (the T=8 collapse — see threadinfo::dwThreads).
        darwinPinThreadToPerfCores();
#endif
        int t_steps = 0;          // per-thread replica of legacy `Steps`
        bool t_converged = false; // per-thread replica of `converged`
        const bool t_on = perf_on && omp_get_thread_num() == 0;

        while (t_steps < max_trials) {
            // PARITY dynwave.c dynwave_execute (#32): re-solve submerged street
            // inlet exchanges for this iterate's heads before the node flows are
            // initialized from them (inlet_iterateSubmerged).
            if (t_steps > 0 && lateral_iterate_fn_) {
#pragma omp single
                lateral_iterate_fn_(ctx, dt);
            }

            // Step 0: init node states (team `omp for nowait` — overlaps with
            // geometry STEP A, which touches none of its outputs).
            {
                perf::ProcessTimer pt(perf::ProcessPhase::dw_node_init, t_on);
                initNodeStates(ctx);
            }

            // Step 1: batch compute ALL cross-section geometry (with slot
            // overrides). Team-callable: parallel per-conduit passes (STEP
            // A/C/E) interleaved with `omp single` batch kernels (STEP B/D).
            // The outfall conduit's downstream depth comes from the outfall
            // node depth set at the END of the PREVIOUS Picard iteration
            // (Step 4b below), exactly as legacy findLinkFlows[iter N] uses
            // the outfall depth from findNodeDepths[iter N-1].
            {
                perf::ProcessTimer pt(perf::ProcessPhase::dw_geometry, t_on);
                computeLinkGeometry(ctx);
            }

            // ---- Steps 1.5 + 2 fused (team): per-conduit loss recompute,
            // EXTRAN/static-slot STEP E overrides, momentum classification,
            // momentum kernel dispatch, links.flow commit — one `omp for`
            // over conduits (own-element sub-steps preserve the former
            // pass-by-pass per-element operation order exactly).
            perf::ProcessTimer pt_momentum(perf::ProcessPhase::dw_momentum, t_on);
            momentumKernels(ctx, dt, t_steps);

#pragma omp single
            {
                // Include bypassed conduits: a new routing step can have a
                // smaller reservoir even when its hydraulic head converged.
                if (!ctx.surface_outfall_link_limit.empty()) {
                    for (int ci = 0; ci < n_conduits_; ++ci) {
                        const int j = tile_uj_[ci];
                        const double accepted = boundSurfaceOutfallFlow(ctx, j, new_flow_[j]);
                        if (accepted != new_flow_[j]) {
                            new_flow_[j] = ctx.links.flow[j] = accepted;
                            q1_[j] = accepted / tile_barrels_d_[ci];
                            dqdh_[j] = ctx.links.dqdh[j] = 0.0;
                        }
                    }
                }
                lidnode::resetPorts(ctx);
                for (int ci = 0; any_lid_active_ && ci < n_conduits_; ++ci) {
                    const int j = tile_uj_[ci];
                    if (!lidnode::active(ctx, tile_n1_[ci]) && !lidnode::active(ctx, tile_n2_[ci]))
                        continue;
                    const double before = new_flow_[j];
                    const double after = lidnode::exchangePorts(ctx, j, before, dt);
                    new_flow_[j] = after;
                    ctx.links.flow[j] = after;
                    q1_[j] = after / tile_barrels_d_[ci];
                    if (before != 0.0 && before != after) {
                        dqdh_[j] *= after / before;
                        ctx.links.dqdh[j] = dqdh_[j];
                    }
                }
            }
            pt_momentum.stop();

            // ---- Step 3a: scatter conduit flows to nodes (team) ----
            // Production path (callback present): parallel CSR node-centric
            // gather — bit-exact per-node accumulation order (see
            // buildConduitNodeCSR). Non-conduit flows are scattered by the
            // callback in Step 4, exactly as legacy findLinkFlows scatters
            // conduits first (dynwave.c:385-388), then computes+scatters
            // each non-conduit serially (dynwave.c:391-398).
            if (has_nc) {
                perf::ProcessTimer pt(perf::ProcessPhase::dw_gather, t_on);
                gatherConduitNodeFlows(ctx);
            }

            // ---- Serial scatter/structures phase (one thread) ----
            perf::ProcessTimer pt_structures(perf::ProcessPhase::dw_structures, t_on);
#pragma omp single
            {
                // Step 3b: no-callback path (tests/standalone): serial
                // all-links scatter, matching the pre-threading behaviour.
                if (!has_nc)
                    updateNodeFlows(ctx);

                // Step 4: compute non-conduit flows (pumps, orifices, weirs,
                //         outlets) INSIDE the iteration loop, matching legacy
                //         dynwave.c:370-399 findLinkFlows() which calls
                //         findNonConduitFlow() per iteration.
                if (has_nc) {
                    non_conduit_fn(ctx, dt, t_steps);
                }

                // Step 4b: set outfall boundary depths from the CURRENT
                // iteration's link flows (now committed to links.flow by
                // updateNodeFlows / the non-conduit callback). This matches
                // legacy, which calls link_setOutfallDepth at the TOP of
                // findNodeDepths (dynwave.c:592) — i.e. AFTER findLinkFlows,
                // using the just-computed Link.newFlow. Running it at Step 0
                // with the previous iteration's flow lagged the free-outfall
                // critical/normal depth by one iteration (e.g. extran1's free
                // outfall 10208 read 0 while legacy had a non-zero yCrit),
                // seeding a per-iteration divergence.
                if (!losses_all_zero_)
                    limitConduitLosses(ctx, dt);
                openswmm::outfall::setAllOutfallDepths(ctx, dt);

                // Step 5: flag nodes where AA must be skipped (non-smooth
                // operator). Only needed when Anderson acceleration is active.
                if (anderson_accel)
                    computeAASkipFlags(ctx);

                // Step 5b: joint Newton step for adjoining slot-sealed junctions (#387).
                if ((surcharge_method == SurchargeMethod::SLOT ||
                     surcharge_method == SurchargeMethod::DYNAMIC_SLOT) &&
                    node_continuity == NodeContinuity::EXPLICIT)
                    solveSlotSealedHeads(ctx, dt);

                // Reset the shared unconverged tally for Step 6 (behind this
                // single's implicit barrier, so no thread has started adding).
                unconv_shared = 0;
            }
            pt_structures.stop();

            // ---- Step 6: update node depths, tally convergence (team) ----
            {
                perf::ProcessTimer pt(perf::ProcessPhase::dw_node_depths, t_on);
                updateNodeDepthsTeam(ctx, dt, t_steps, unconv_shared);
            }
            t_converged = (unconv_shared == 0);

            t_steps++;

            if (t_steps > 1) {
                if (t_converged)
                    break;

                // Mark links whose both end nodes converged so they can be
                // skipped in the next iteration (matching legacy
                // findBypassedLinks; contains a team `omp for`). Conditional
                // worksharing is legal here: every thread evaluates the
                // identical replicated condition.
                perf::ProcessTimer pt(perf::ProcessPhase::dw_bypass, t_on);
                findBypassedLinks(ctx);
            }
        }

#pragma omp master
        {
            steps_final = t_steps;
            converged_final = t_converged;
        }
    } // end persistent parallel region (implicit barrier)

    steps = steps_final;
    converged = converged_final;
    for (int i = 0; i < n_nodes_; ++i)
        if (ctx.nodes.storage_area[i] > 0.0) {
            double pipe_delta = 0.0;
            for (int k = csr_row_[i]; k < csr_row_[i + 1]; ++k) {
                const int link = csr_link_[k];
                if (ctx.links.type[link] == LinkType::CONDUIT &&
                    ctx.links.xsect_shape[link] != XsectShape::DUMMY)
                    pipe_delta += chamberPipeVolumeChange(ctx, i, link, area1_[link], area2_[link],
                                                          aa_y_prev_.data());
            }
            const double dv =
                .5 * (ctx.nodes.old_net_inflow[i] + ctx.nodes.inflow[i] - ctx.nodes.outflow[i]) *
                dt;
            double residual = ctx.nodes.old_volume[i] + dv - pipe_delta - ctx.nodes.volume[i];
            if (!(ctx.nodeMayPond(static_cast<std::size_t>(i)) && ctx.nodes.ponded_area[i] > 0.0))
                residual -= ctx.nodes.overflow[i] * dt;
            const double tolerance =
                std::max(4.e-7 * (ctx.nodes.storage_area[i] + xnode_.new_surf_area[i] +
                                  .5 * dt * xnode_.sumdqdh[i]),
                         std::max(1.e-8, .0005 * (std::abs(dv) + std::abs(pipe_delta))));
            if (std::abs(residual) > tolerance ||
                std::abs(aa_r_prev_[i]) > std::max(FUDGE, std::min(head_tol, .005))) {
                char detail[256];
                std::snprintf(
                    detail, sizeof(detail),
                    "Physical junction %s: continuity residual %.9g ft3 (tolerance %.9g), head iteration change %.9g ft; reduce ROUTING_STEP or increase MAX_TRIALS",
                    ctx.node_names.name_of(i).c_str(), residual, tolerance,
                    std::abs(aa_r_prev_[i]));
                throw std::runtime_error(detail);
            }
        }

    // Post-Picard: update per-node non-convergence counts (matching legacy
    // updateConvergenceStats: increment count for each unconverged node when
    // the overall step did not converge).
    //
    // Outfalls are excluded: their `converged` flag is deliberately left
    // FALSE by updateNodeDepthsTeam (to keep outfall-connected links from
    // being bypassed mid-Picard), but they are never tested for convergence
    // and cannot cause a step to fail. Counting them here ranked boundary
    // outfalls at the top of "Most Frequent Nonconverging Nodes" (at exactly
    // the overall failed-step percentage), hiding the junctions/storage nodes
    // actually responsible. Reporting-only change: does not touch the
    // converged flags, unconv_shared, step convergence, or findBypassedLinks.
    if (!converged) {
        for (int i = 0; i < n_nodes_; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (!node_tile_[ui].is_outfall && !xnode_.converged[ui])
                ++ctx.nodes.stat_non_converged_count[ui];
        }
    }

    // Post-Picard: update DPS temporal state (P decay, surcharge tracking)
    if (surcharge_method == SurchargeMethod::DYNAMIC_SLOT) {
        updateDPSState(ctx, dt);
    }
    if (tpa_budget_file_)
        tpaBudgetWrite(ctx, dt);

    // Post-Picard: add end-of-step submerged street-inlet conductance to
    // sumdqdh_reg for the next step's getPressureStep() check.
    if (tracksPressureStep() && inlet_conductance_fn_) {
        inlet_conductance_fn_(ctx, [this](int node, double g) {
            if (node >= 0 && static_cast<std::size_t>(node) < xnode_.sumdqdh_reg.size())
                xnode_.sumdqdh_reg[static_cast<std::size_t>(node)] += g;
        });
    }

    // Post-Picard: virtual-junction momentum-residual diagnostic (no-op when
    // the model has no virtual junctions).
    vjAccumulateResiduals(ctx);

    // Post-Picard: the conduit fill a LID node could not pay and a backwater
    // brought in from an outfall goes to the routing ledger as inflow from
    // that outfall (#295); the last iteration's value stands.
    for (int i = 0; i < n_nodes_; ++i)
        ctx.mass_balance.step_backwater_fill += xnode_.unpaid_fill[static_cast<std::size_t>(i)];

    // Post-Picard (#304, S6-17): a conduit's volume is (A(y1) + A(y2)) L / 2 from its end depths,
    // and each end node books its share of that storage through the surface area the flow class
    // gave it this step (surf_area1_/surf_area2_, legacy findSurfArea) times its depth change.
    // An outfall whose depth a stage boundary prescribes never runs that update, so the half of
    // the conduit that follows the stage changed storage with no flow to carry it. Give the
    // ledger the update the outfall would have made: its share times the change of its end depth
    // from the old node depth (rolled by save_hyd_state before this step's stage was set) to the
    // new one, both checkpointed state, so a restored run books what a continuous one does. The
    // share, not half the end area: the two shares of a conduit sum to its surface area only
    // together, so this keeps a stage-boundary conduit on the accounting an interior one gets.
    auto& stage_storage = ctx.mass_balance.step_stage_storage;
    if (stage_storage.size() != static_cast<std::size_t>(n_nodes_))
        stage_storage.assign(static_cast<std::size_t>(n_nodes_), 0.0);
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        const int j = conduit_idx_[uci];
        const int bnd = stageBoundaryEnd(ctx, j);
        if (bnd < 0)
            continue;
        const auto uj = static_cast<std::size_t>(j);
        const auto ub = static_cast<std::size_t>(bnd);
        const bool at_node2 = bnd == ctx.links.node2[uj];
        const double share = (at_node2 ? surf_area2_[uj] : surf_area1_[uj]) * tile_barrels_d_[uci];
        const double y_new = stageEndDepth(ci, ctx.nodes.depth[ub], at_node2);
        const double y_old = stageEndDepth(ci, ctx.nodes.old_depth[ub], at_node2);
        stage_storage[ub] += share * (y_new - y_old);
    }

    // Record the actual final convergence (legacy counts a step as
    // non-converging only when this is false, even if it used all MaxTrials —
    // a step that converges ON the last allowed iteration is "converged").
    last_converged_ = converged;
    return steps;
}

// ============================================================================
// initNodeStates
// ============================================================================

void DWSolver::initNodeStates(SimulationContext& ctx) {
    auto& nodes = ctx.nodes;
    const int unit_sys = unit_sys_; // set from the same expression once per step in execute()
// Team-callable: orphaned `omp for` on the persistent team (see execute()).
// Per-node single-producer writes — bit-exact at any thread count.
// `nowait`: the phase that follows in execute() (geometry STEP A / the
// serial prep single) neither reads nor writes any of this pass's outputs
// (node inflow/outflow/new_surf_area, xnode_ converged/sumdqdh), and every
// consumer (updateNodeFlows / the non-conduit callback / setNodeDepth)
// sits behind at least one later barrier.
#pragma omp for schedule(static) nowait
    for (int i = 0; i < n_nodes_; ++i) {
        auto ui = static_cast<std::size_t>(i);
        xnode_.converged[ui] = 0;
        xnode_.sumdqdh[ui] = 0.0;
        xnode_.sumdqdh_cond[ui] = 0.0;
        xnode_.sumdqdh_reg[ui] = 0.0;
        xnode_.coupling_dqdh[ui] = 0.0;

        // Initial nodal surface area, matching legacy initNodeStates
        // (dynwave.c:296-303): when ALLOW_PONDING is on, a node flooded above
        // its rim spreads over its ponded area, so the surface-area baseline
        // must come from node_getPondedArea(); otherwise node_getSurfArea()
        // (0 for non-storage, the curve area for STORAGE).  Always using
        // getSurfArea() understated the area of ponded nodes, so flood water
        // that legacy stores instead overflowed and broke routing continuity.
        //
        // 2D-coupled junctions always use the ponded-area baseline (their
        // ponded_area is the auto-assigned 2D-cell footprint) so the HGL can
        // rise above the crown to track the 2D surface, independent of the
        // global ALLOW_PONDING option. See ctx.coupled_node.
        const uint8_t ncls = node_flags_[ui];
        const bool node_can_pond = (ncls & kNodeMayPond) != 0;
        const NodeTile& t = node_tile_[ui];
        if (!t.is_storage) {
            // Fast path (bit-exact): non-storage nodes have zero curve area —
            // node::getSurfArea returns 0.0 (Node.cpp, legacy node.c) — and
            // node::getPondedArea reduces to the raw ponded_area only when
            // flooded above the rim with a positive ponded area
            // (legacy node.c:535-551); every other branch yields 0.0. This
            // avoids two function calls per node per Picard iteration for
            // the ~98% of nodes that are not storage units.
            xnode_.new_surf_area[ui] =
                (node_can_pond && nodes.depth[ui] > t.full_depth && t.ponded_area > 0.0)
                    ? t.ponded_area
                    : 0.0;
            // A 2D-coupled junction with a configured pond (COUPLING_POND_MODE
            // CHAMBER / TRACKING or a COUPLING_RIM_BAND): its area A_eq ramps
            // in C¹ over the band above the rim instead of stepping onto it.
            if (ui < ctx.coupled_pond_area.size() && (ncls & kNodePondOpen))
                xnode_.new_surf_area[ui] =
                    twoD::pond::area(nodes.depth[ui] - t.full_depth, ctx.coupled_pond_area[ui],
                                     ctx.coupled_pond_band[ui]);
        } else {
            xnode_.new_surf_area[ui] =
                node_can_pond ? node::getPondedArea(nodes, i, nodes.depth[ui], &ctx.tables,
                                                    unit_sys, &ctx.node_subtypes)
                              : node::getSurfArea(nodes, i, nodes.depth[ui], &ctx.tables, unit_sys,
                                                  &ctx.node_subtypes);
            // A closed storage unit (surcharge depth > 0) has no free surface
            // above its full depth: its volume is capped at the full volume
            // there, so giving it the curve area stored A·SurDepth of water the
            // ledger never booked (code review CON-01; issues #4 / #47). Above
            // the rim it moves with its links' areas, floored at MIN_SURFAREA,
            // like a surcharged junction. A unit that may pond keeps its pond.
            if (t.sur_depth > 0.0 && nodes.depth[ui] > t.full_depth &&
                !(node_can_pond && t.ponded_area > 0.0))
                xnode_.new_surf_area[ui] = 0.0;
        }

        if (ncls & kNodeChamber)
            aa_y_prev_[ui] =
                nodes.depth[ui]; // immutable head for chamber pipe shares this iteration

        // Reset node flows (matching legacy initNodeStates)
        nodes.inflow[ui] = 0.0;
        nodes.outflow[ui] = nodes.losses[ui];
        double lat = nodes.lat_flow[ui];
        if (lat >= 0.0) {
            nodes.inflow[ui] += lat;
        } else {
            nodes.outflow[ui] -= lat;
        }
    }
}

// ============================================================================
// findBypassedLinks -- skip converged links in next iteration
// (matching legacy dynwave.c::findBypassedLinks)
// ============================================================================

void DWSolver::findBypassedLinks(const SimulationContext& ctx) {
    const auto& links = ctx.links;
// PARITY: legacy findBypassedLinks (dynwave.c) marks EVERY link — conduits
// AND non-conduits (weirs/orifices/pumps/outlets) — whose both end nodes
// converged, and legacy findLinkFlows then skips dwflow_findConduitFlow /
// findNonConduitFlow for them (their flow is held). The non-conduit skip is
// honoured in the non_conduit_fn callback (SWMMEngine), which restores the
// held flow/dqdh for a bypassed structure. Without it, a weir/orifice whose
// nodes have settled kept being recomputed and drifted from legacy's held
// value (e.g. extran4 weir 90010).
//
// Team-callable: orphaned `omp for` on the persistent team (see execute()).
// Per-link single-producer writes from read-only converged flags —
// bit-exact at any thread count. The implicit closing barrier orders
// bypassed_ for the next iteration's geometry/mask readers.
#pragma omp for schedule(static)
    for (int j = 0; j < n_links_; ++j) {
        auto uj = static_cast<std::size_t>(j);
        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0) {
            bypassed_[uj] = 0;
            continue;
        }
        const uint8_t b = (xnode_.converged[static_cast<std::size_t>(n1)] &&
                           xnode_.converged[static_cast<std::size_t>(n2)])
                              ? 1
                              : 0;
        bypassed_[uj] = b;
    }

    // Virtual-junction pairing: the two conduits of a pair bypass together or
    // not at all — a frozen half-pair would break flux continuity at the
    // zero-storage node. Tiny serial fixup behind the `omp for` barrier;
    // every thread evaluates the identical replicated emptiness condition.
    if (!vjunc_.empty()) {
#pragma omp single
        {
            for (const VJuncPair& p : vjunc_) {
                if (p.link_a < 0 || p.link_b < 0)
                    continue;
                const auto ua = static_cast<std::size_t>(p.link_a);
                const auto ub = static_cast<std::size_t>(p.link_b);
                if (bypassed_[ua] != bypassed_[ub]) {
                    bypassed_[ua] = 0;
                    bypassed_[ub] = 0;
                }
            }
        }
    }
}

// ============================================================================
// computeLinkGeometry -- BATCH via XSectGroups with flow classification
// ============================================================================

/// Build XSectParams from link SoA data (with shape translation for batch API).
static XSectParams buildXSP(const SimulationContext& ctx, std::size_t uk) {
    const LinkData& links = ctx.links;
    XSectParams xs{};
    // PARITY: LinkData::XsectShape and the batch XSectShape are NOT a uniform +1
    // offset — the middle block (MODBASKET..ARCH, data 8-20) is ordered
    // differently, so `+1` mapped e.g. CATENARY (12) onto VERT_ELLIPSE (13)
    // and every tabular shape onto the wrong kernel. POLYGON=26 was then
    // appended to BOTH enums at the same value, breaking the offset again.
    // Use the canonical map (link::translateShape, Link.cpp).
    auto ls = links.xsect_shape[uk];
    xs.type = link::translateShape(ls);
    xs.y_full = links.xsect_y_full[uk];
    xs.a_full = links.xsect_a_full[uk];
    xs.w_max = links.xsect_w_max[uk];
    // Depth of maximum width. Read by the seepage clamp in
    // recomputeConduitLossOne (legacy link.c:1381 `if (d >= ywMax) d = ywMax`)
    // and by nothing else in xsect — leaving it 0 collapsed d_seep to 0, so the
    // wetted width was 0 and DYNWAVE conduit seepage was identically zero for
    // every shape. Router::computeConduitLosses (KINWAVE/STEADY/FV) always
    // passed it, which is why the loss appeared under those models only.
    xs.yw_max = links.xsect_yw_max[uk];
    xs.r_full = links.xsect_r_full[uk];
    xs.s_full = links.xsect_s_full[uk];
    xs.s_max = links.xsect_s_max[uk];
    xs.y_bot = links.xsect_y_bot[uk];
    xs.a_bot = links.xsect_a_bot[uk];
    xs.s_bot = links.xsect_s_bot[uk];
    xs.r_bot = links.xsect_r_bot[uk];
    // Tabulated shapes (IRREGULAR / CUSTOM / STREET) carry their A/R/W vs depth
    // in per-link transect tables — without these the scalar getters
    // (getWofY/getAofY/getRofY/getAofS/getYofA/getYcrit) return 0, which silently
    // collapses every per-element flow-class patch (UP/DN_CRITICAL, UP/DN_DRY)
    // and the Froude reclassification for transect conduits. Point the table
    // fields at ctx.transect_tables (stable for the run), matching the batch path.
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
    // Compiled Chebyshev boundary: every POLYGON link, and, under
    // XSECT_GEOMETRY EXACT, any other shape too. Same "otherwise the scalar
    // getters return 0" reasoning as the transect-table block above.
    {
        const int ci = links.xsect_cheb_idx[uk];
        if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.cheb_sections.size())
            xs.cheb = &ctx.cheb_sections[static_cast<std::size_t>(ci)];
    }
    return xs;
}

static double chamberEndArea(const SimulationContext& ctx, int link, double depth) {
    const auto xs = buildXSP(ctx, static_cast<std::size_t>(link));
    if (depth <= 0.0)
        return 0.0;
    if (depth < xs.y_full)
        return xsect::getAofY(xs, depth);
    double slot = 0.0;
    if (ctx.options.surcharge_method == static_cast<int>(SurchargeMethod::SLOT) &&
        !link::isOpenSection(ctx.links, static_cast<std::size_t>(link), ctx.cheb_sections)) {
        const double ratio = depth / xs.y_full;
        slot = ratio > 1.78 ? .01 * xs.w_max : xs.w_max * .5423 * std::exp(-std::pow(ratio, 2.4));
    }
    return xs.a_full + (depth - xs.y_full) * slot;
}

double openingVolume(const SimulationContext& ctx, int link, double dps_area) {
    const auto& links = ctx.links;
    const auto& nodes = ctx.nodes;
    const auto uj = static_cast<std::size_t>(link);
    const int cr = ctx.link_subtypes.conduit_row(link);
    const int n1 = links.node1[uj];
    const int n2 = links.node2[uj];
    if (links.type[uj] != LinkType::CONDUIT || cr < 0 || n1 < 0 || n2 < 0)
        return 0.0;
    const double yf = links.xsect_y_full[uj];
    const double af = links.xsect_a_full[uj];
    if (yf <= 0.0 || af <= 0.0)
        return 0.0;
    const auto method = static_cast<SurchargeMethod>(ctx.options.surcharge_method);
    const bool slot_mode =
        method == SurchargeMethod::SLOT || method == SurchargeMethod::DYNAMIC_SLOT;
    // The end depths the first step reads (computeDepthsAndWidths).
    double y1 = std::max(lidnode::portDepth(ctx, n1, links.offset1[uj]) - links.offset1[uj], FUDGE);
    double y2 = std::max(lidnode::portDepth(ctx, n2, links.offset2[uj]) - links.offset2[uj], FUDGE);
    if (!slot_mode) {
        y1 = std::min(y1, yf);
        y2 = std::min(y2, yf);
    }
    const XsectShape shape = links.xsect_shape[uj];
    bool open = isOpenShape(shape);
    if (shape == XsectShape::POLYGON) {
        const int cheb_i = links.xsect_cheb_idx[uj];
        open = cheb_i >= 0 && static_cast<std::size_t>(cheb_i) < ctx.cheb_sections.size() &&
               ctx.cheb_sections[static_cast<std::size_t>(cheb_i)].is_open;
    }
    const double wm = links.xsect_w_max[uj];
    // The end areas the first step books (computeDepthsAndWidths, applyDPSGeometry): the
    // section's area below the crown; above it the full area plus the slot's. The dynamic slot's
    // accumulated area is a function of the mid depth and is booked once (bookedMeanArea).
    const XSectParams xs = buildXSP(ctx, uj);
    auto end_area = [&](double d) {
        if (d < yf)
            return xsect::getAofY(xs, d);
        double a = af;
        // DWSolver::getSlotWidth is positive for every closed shape above its crown under SLOT.
        if (!open && d > yf && method == SurchargeMethod::SLOT)
            a += slotArea(d, yf, wm);
        return a;
    };
    double a1 = end_area(y1);
    double a2 = end_area(y2);
    // A dry end at a physical chamber holds nothing (the step's chamberEndArea rule).
    const auto un1 = static_cast<std::size_t>(n1);
    const auto un2 = static_cast<std::size_t>(n2);
    if (nodes.storage_area[un1] > 0.0 || nodes.storage_area[un2] > 0.0) {
        const double yc1 = std::max(0.0, nodes.depth[un1] - links.offset1[uj]);
        const double yc2 = std::max(0.0, nodes.depth[un2] - links.offset2[uj]);
        if (yc1 < FUDGE)
            a1 = chamberEndArea(ctx, link, yc1);
        if (yc2 < FUDGE)
            a2 = chamberEndArea(ctx, link, yc2);
    }
    const auto& CD = ctx.link_subtypes.conduits;
    const auto ucr = static_cast<std::size_t>(cr);
    // legacy flowrout.c books the initial volume over link_getLength(): the routing length, as
    // the cold-start seeding in SWMMEngine does.
    const double len = CD.true_length[ucr] > 0.0 ? CD.true_length[ucr] : CD.length[ucr];
    const double slot = dps_area > 0.0 ? dps_area - af : 0.0;
    return (0.5 * (a1 + a2) + slot) * len * static_cast<double>(std::max(CD.barrels[ucr], 1));
}

// Assign actual pipe inventory in proportion to its endpoint sections. This
// reduces to A_end*L/2 for the DW trapezoidal pipe volume and avoids charging
// a dry chamber for storage changes at the opposite, wet end. Fractions sum
// to one even for the cold-start pipe-volume convention.
static double chamberPipeVolumeChange(const SimulationContext& ctx, int node, int link,
                                      double area1, double area2, const double* iteration_depth) {
    const int n1 = ctx.links.node1[link], n2 = ctx.links.node2[link];
    const int other = n1 == node ? n2 : n1;
    if (ctx.nodes.type[other] == NodeType::OUTFALL)
        return ctx.links.volume[link] - ctx.links.old_volume[link];
    const double old1 =
        chamberEndArea(ctx, link, ctx.nodes.old_depth[n1] - ctx.links.offset1[link]);
    const double old2 =
        chamberEndArea(ctx, link, ctx.nodes.old_depth[n2] - ctx.links.offset2[link]);
    if (ctx.nodes.storage_area[n1] > 0.0)
        area1 = chamberEndArea(ctx, link, iteration_depth[n1] - ctx.links.offset1[link]);
    if (ctx.nodes.storage_area[n2] > 0.0)
        area2 = chamberEndArea(ctx, link, iteration_depth[n2] - ctx.links.offset2[link]);
    double before = old1 + old2 > 0.0 ? old1 / (old1 + old2) : 0.5;
    double after = area1 + area2 > 0.0 ? area1 / (area1 + area2) : 0.5;
    if (n1 != node) {
        before = 1.0 - before;
        after = 1.0 - after;
    }
    return after * ctx.links.volume[link] - before * ctx.links.old_volume[link];
}

/**
 * @brief Invert Manning section factor to a normal water depth.
 *
 * @param[in] xs Valid native per-barrel section geometry with live profile tables.
 * @param[in] beta Positive Manning conveyance coefficient; <=0 returns zero.
 * @param[in] q_max Positive optional per-barrel capacity cap in ft3/s; <=0 disables this cap.
 * @param[in] q Requested positive per-barrel flow in ft3/s; <=0 returns zero.
 * @return Normal depth in ft from getYofA(getAofS(q/beta)); no convergence status or independent
 *     finite validation.
 */
static double computeYnorm(const XSectParams& xs, double beta, double q_max, double q) {
    if (beta <= 0.0 || q <= 0.0)
        return 0.0;
    if (q_max > 0.0 && q > q_max)
        q = q_max;
    double s = q / beta;
    double a = xsect::getAofS(xs, s);
    return xsect::getYofA(xs, a);
}

void DWSolver::computeLinkGeometry(SimulationContext& ctx) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;

    // Restrict this iteration's batch triple kernels (STEP B widths, STEP D
    // areas/hyd-radii) to non-bypassed links. Legacy findLinkFlows skips a
    // bypassed link outright, HOLDING all its per-link state — including
    // values written by the momentum kernels after the geometry pass (e.g.
    // the DRY branch's Conduit.a1 = 0.5*(a1+a2), dwflow.c:168, mirrored in
    // processDryLink). The unmasked batch recompute clobbered those held
    // values with the raw shape-kernel result each iteration — a subtle
    // legacy deviation invisible to the fixed-step QA suite (dry links carry
    // v≈0 so dq3 never surfaces it) but visible through the variable-step
    // CFL, which reads area_mid_ of bypassed links (getLinkStep). Masking is
    // therefore BOTH the faster and the more legacy-faithful behaviour
    // (Bellinge: step_loop 95.8→80.7 s, −15.7%). With ~9 Picard iterations
    // per step on converging networks, most kernel invocations otherwise run
    // over a mostly-converged link set.
    // SWMM_DISABLE_BYPASS_MASK reverts to the old clobbering behaviour for
    // A/B verification only.
    //
    // The mask is passed whenever enabled (the old any_bypassed_ pre-gate is
    // gone): setBypassMask's own per-group byte pre-count already handles the
    // nothing-bypassed case with no packing work, and maskedGroup() returns
    // the identical full group either way — bit-exact, and it removes the
    // cross-thread OR that any_bypassed_ would need under the persistent team.
    // `single nowait`: one thread packs the mask while the rest start STEP A
    // (which never reads the mask); the mask's only consumers are the STEP B/D
    // triple kernels behind STEP A's closing barrier.
    static const bool mask_disabled = std::getenv("SWMM_DISABLE_BYPASS_MASK") != nullptr;
#pragma omp single nowait
    {
        groups_->setBypassMask(!mask_disabled ? bypassed_.data() : nullptr);
    }

    // ---- STEP A + STEP B prep (fused): depths/heads + width-cap buffers ----
    // Phase B-1: collapse the previous two per-conduit passes into one. STEP B
    // prep wrote wcap_d1/d2/dm based on STEP A's freshly written depth1/2/mid
    // — now we compute and write wcap_d* directly from the depth values that
    // are still in registers, avoiding a second cache traversal.
    // SLOT, DYNAMIC_SLOT and TPA skip the depth/width crown clamp so the
    // surcharged depth propagates through to applyDPSGeometry (DPS) or the
    // Sjoberg slot override (SLOT).  Without this, the midpoint depth clamps
    // to y_full and the slot machinery sees a non-surcharged state even when
    // node depth has clearly exceeded the crown.
    const bool slot_mode = (surcharge_method == SurchargeMethod::SLOT ||
                            surcharge_method == SurchargeMethod::DYNAMIC_SLOT ||
                            surcharge_method == SurchargeMethod::TPA);
// B2 threading: orphaned `omp for` on the persistent team. Per-conduit
// single-producer writes (depth1/2/mid, h1/h2, fasnh, wcap_*) from
// read-only node depths — bit-exact at any thread count. SIMD inside
// each shape-kernel call is preserved.
#pragma omp for schedule(static)
    for (int ci = 0; ci < n_conduits_; ++ci) {
        auto uci = static_cast<std::size_t>(ci);
        int j = tile_uj_[uci];
        auto uj = static_cast<std::size_t>(j);

        // Legacy parity + perf: a bypassed conduit (both end nodes converged)
        // is skipped entirely by legacy findLinkFlows, so its depths/widths/
        // areas are never recomputed.  Its end-node depths are unchanged, so
        // the depth1_/depth2_/depth_mid_/h1_/h2_/wcap_* values already in the
        // arrays are exactly correct — recomputing them is pure waste.  This
        // mirrors the bypass skip in solveMomentumBatch and classifyMomentum.
        if (bypassed_[uj])
            continue;

        auto un1 = static_cast<std::size_t>(tile_n1_[uci]);
        auto un2 = static_cast<std::size_t>(tile_n2_[uci]);

        const double inv1 = tile_inv1_elev_[uci];
        const double inv2 = tile_inv2_elev_[uci];
        const double z1 = inv1 + tile_z1_off_[uci];
        const double z2 = inv2 + tile_z2_off_[uci];
        const double d1 = any_lid_active_
                              ? lidnode::portDepth(ctx, static_cast<int>(un1), tile_z1_off_[uci])
                              : ctx.nodes.depth[un1];
        const double d2 = any_lid_active_
                              ? lidnode::portDepth(ctx, static_cast<int>(un2), tile_z2_off_[uci])
                              : ctx.nodes.depth[un2];
        const double h1 = std::max(d1 + inv1, z1);
        const double h2 = std::max(d2 + inv2, z2);

        double y1 = std::max(h1 - z1, FUDGE);
        double y2 = std::max(h2 - z2, FUDGE);

        const double yf = tile_y_full_[uci];
        if (!slot_mode) {
            y1 = std::min(y1, yf);
            y2 = std::min(y2, yf);
        }
        const double yMid = 0.5 * (y1 + y2);

        depth1_[uj] = y1;
        depth2_[uj] = y2;
        depth_mid_[uj] = yMid;
        h1_[uj] = h1;
        h2_[uj] = h2;
        fasnh_[uj] = 1.0;

        // STEP B prep — fused inline. yCap is the EXTRAN crown cap; SLOT
        // mode disables it (yCap = ∞). Branchless via select.
        if (!slot_mode) {
            // tile_is_open_ (not xsect::isOpen(int) on the shape code) is
            // POLYGON-correct — a compiled boundary's open/closed-ness is a
            // property of the ChebSection, not the shape code, and this
            // precomputed value already accounts for that (see is_open_'s
            // init in refreshConduitTile).
            const bool is_open = tile_is_open_[uci];
            const double yCap = (!is_open && yf > 0.0) ? EXTRAN_CROWN_CUTOFF * yf : 1e30;
            wcap_d1_[uj] = std::min(y1, yCap);
            wcap_d2_[uj] = std::min(y2, yCap);
            wcap_dm_[uj] = std::min(yMid, yCap);
        }
    }

    // ---- STEP B: Batch widths from depths (needed for surface area) ----
    // For EXTRAN/static-slot, the cap-buffers above feed the width kernel;
    // for SLOT mode, depths feed it directly (no crown cap).
    // Team-split (B3): each thread runs the triple kernels over ITS static
    // slice of every shape group (computeWidthsTripleTeam) — disjoint
    // single-producer element writes, including the shared group scratch
    // buffers which are sliced on cache-line boundaries, so results are
    // bit-identical to the former serial `omp single` at any thread count.
    // STEP A's closing barrier ordered the depth/cap inputs AND the bypass
    // mask (single nowait above); the explicit barrier below orders
    // width1/2/mid for their cross-slice consumers (STEP C / the SLOT
    // override loop, which partition conduits differently than the shape
    // groups do).
    {
        const int b_tid = omp_get_thread_num();
        const int b_nth = omp_get_num_threads();
        if (!slot_mode) {
            groups_->computeWidthsTripleTeam(wcap_d1_.data(), wcap_d2_.data(), wcap_dm_.data(),
                                             width1_.data(), width2_.data(), width_mid_.data(),
                                             n_links_, b_tid, b_nth);
        } else {
            groups_->computeWidthsTripleTeam(depth1_.data(), depth2_.data(), depth_mid_.data(),
                                             width1_.data(), width2_.data(), width_mid_.data(),
                                             n_links_, b_tid, b_nth);
        }
    }
#pragma omp barrier
    if (slot_mode) {
// For a surcharged closed conduit the tabulated top width goes to 0 at
// the crown (e.g. circular W_Circ[full]=0), so the surface-area that
// STEP C builds for the connected nodes would collapse to MinSurfArea.
// Legacy getWidth() instead returns the Preissmann slot width when
// surcharged (dwflow.c). Without this the SLOT node surface area is too
// small, the depth update overshoots the rim, and the excess is booked
// as phantom flooding (test1 SLOT continuity −16% vs legacy −2%).
// Team `omp for`: per-conduit single-producer overwrites of the width
// arrays, reading only STEP-A depths (ordered by STEP A's barrier) and
// kernel widths (ordered by the barrier above). Its implicit closing
// barrier orders the final widths for STEP C.
#pragma omp for schedule(static)
        for (int ci = 0; ci < n_conduits_; ++ci) {
            auto uci = static_cast<std::size_t>(ci);
            auto uj = static_cast<std::size_t>(tile_uj_[uci]);
            double yf = tile_y_full_[uci];
            double wm = tile_w_max_[uci];
            // An open POLYGON is open by its compiled boundary, not its shape code (is_open_).
            const bool open = tile_is_open_[uci];
            // PARITY dwflow.c getWidth(): the slot width replaces the
            // tabulated top width whenever getSlotWidth() is nonzero, i.e.
            // from the crown cutoff (0.985257·yFull) upward — not only above
            // full depth. Below the cutoff getSlotWidth() is 0 by itself.
            // TPA (issue #156): at and above the crown a closed conduit's top width is its
            // constant slot width w = g·A_full/a², so the end nodes see the same compliance
            // the link books (STEP E rides the matching line A_full + w·(y − y_full)).
            const bool tpa = surcharge_method == SurchargeMethod::TPA;
            const double w_tpa = tpa ? tpa_w_[uci] : 0.0;
            auto slot_w = [&](double y) {
                if (tpa)
                    return (w_tpa > 0.0 && !open && y >= yf) ? w_tpa : 0.0;
                return getSlotWidth(y, yf, wm, open);
            };
            double ws = slot_w(depth1_[uj]);
            if (ws > 0.0)
                width1_[uj] = ws;
            ws = slot_w(depth2_[uj]);
            if (ws > 0.0)
                width2_[uj] = ws;
            ws = slot_w(depth_mid_[uj]);
            if (ws > 0.0)
                width_mid_[uj] = ws;
        }
    } // end STEP B

// ---- STEP C: Flow classification + surface area (conduits only) ----
// Matches legacy dwflow.c findSurfArea + getFlowClass.
// Only links with offsets can trigger non-SUBCRITICAL classification,
// so the expensive getYnorm/getYcrit Newton solves are rarely needed.
// B2 threading: orphaned `omp for` on the persistent team. Per-conduit
// writes (surf_area1/2, flow_class, fasnh_, depth_mid_, h1_/h2_,
// width_mid_) are single-producer, and all cross-element reads
// (nodes.depth/type, links.flow, width buffers) are read-only in this
// phase — bit-exact at any thread count.
#pragma omp for schedule(static)
    for (int ci = 0; ci < n_conduits_; ++ci) {
        auto uci = static_cast<std::size_t>(ci);
        // Phase A: timestep-invariant data is read from the conduit-dense
        // tile (sequential cache lines). Only nodes.depth, links.flow, and
        // nodes.type are still read from the sparse SoA — those are the
        // only quantities that vary across Picard iters in this branch.
        int j = tile_uj_[uci];
        auto uj = static_cast<std::size_t>(j);

        // Legacy parity + perf: skip bypassed conduits (see STEP A skip above).
        // surf_area1/2, flow_class, fasnh and any critical-depth overrides are
        // unchanged for a bypassed link, so the cached values are correct.
        if (bypassed_[uj])
            continue;

        auto un1 = static_cast<std::size_t>(tile_n1_[uci]);
        auto un2 = static_cast<std::size_t>(tile_n2_[uci]);

        const double yf = tile_y_full_[uci];
        const double z1_off = tile_z1_off_[uci];
        const double z2_off = tile_z2_off_[uci];
        const double beta_j = tile_beta_[uci];
        const double qmax_j = tile_q_max_[uci];
        const double inv1 = tile_inv1_elev_[uci];
        const double inv2 = tile_inv2_elev_[uci];
        double y1 = depth1_[uj];
        double y2 = depth2_[uj];
        double h1 = h1_[uj];
        double h2 = h2_[uj];
        double length = tile_length_[uci];

        double surfArea1 = 0.0, surfArea2 = 0.0;
        FlowClass fc = FlowClass::SUBCRITICAL;
        double fasnh = 1.0;

        // Both ends full → always SUBCRITICAL (skip expensive classification)
        // Cache yN/yC to avoid recomputation in the surface area switch below.
        // Also cache the per-link XSectParams on its first construction so the
        // UP_CRITICAL / DN_CRITICAL / UP_DRY / DN_DRY switch bodies reuse it
        // without a second buildXSP gather (item 3 tail).
        double cached_yN = 0.0, cached_yC = 0.0;
        (void)cached_yN;
        XSectParams cached_xs;
        bool xs_built = false;
        auto xs_ref = [&]() -> XSectParams& {
            if (!xs_built) {
                cached_xs = buildXSP(ctx, uj);
                xs_built = true;
            }
            return cached_xs;
        };

        // Phase C: branchless fast path for the trivial cases.
        // Pre-compute the four mutually exclusive depth states once and
        // dispatch on them with a single integer code instead of nested
        // if/else cascades. The compiler can keep these as flags in
        // registers across the whole STEP C body.
        const bool both_full = (y1 >= yf) & (y2 >= yf);
        const bool both_wet = (y1 > FUDGE) & (y2 > FUDGE);
        const bool both_dry = (y1 <= FUDGE) & (y2 <= FUDGE);
        const bool up_dry_only = (y1 <= FUDGE) & (y2 > FUDGE);
        // dn_dry_only is the implicit remainder when none of the above match.

        if (both_full) {
            fc = FlowClass::SUBCRITICAL;
        } else if (both_dry) {
            fc = FlowClass::DRY;
        } else if (!tile_has_offset_[uci]) {
            // Phase C fast-path: no offsets → no Newton solver needed.
            // The legacy cascade for offset-free conduits collapses to:
            //   both_wet               → SUBCRITICAL (no critical depth check)
            //   up_dry_only & h2<z1    → UP_DRY     (z1_off=0 → z1_elev=inv1)
            //   up_dry_only & h2>=z1   → SUBCRITICAL  (else branch, no Newton)
            //   dn_dry_only & h1<z2    → DN_DRY     (z2_off=0 → z2_elev=inv2)
            //   dn_dry_only & h1>=z2   → SUBCRITICAL  (else branch)
            // Branchless via short-circuit comparisons; default fc is
            // already SUBCRITICAL.
            if (up_dry_only) {
                if (h2 < inv1)
                    fc = FlowClass::UP_DRY;
            } else if (!both_wet) { // dn_dry_only
                if (h1 < inv2)
                    fc = FlowClass::DN_DRY;
            }
            // else both_wet → keep fc=SUBCRITICAL
        } else {
            // ---- Slow path: at least one end has an offset → may need Newton ----
            // (legacy dwflow.c getFlowClass lines 294-409)
            double z1_off_eff = z1_off;
            double z2_off_eff = z2_off;
            if (nodes.type[un1] == NodeType::OUTFALL)
                z1_off_eff = std::max(0.0, z1_off_eff - nodes.depth[un1]);
            if (nodes.type[un2] == NodeType::OUTFALL)
                z2_off_eff = std::max(0.0, z2_off_eff - nodes.depth[un2]);

            // legacy findSurfArea -> getFlowClass(j, qLast, ...) with qLast =
            // Conduit.q1, the per-barrel flow itself (sign and magnitude).
            const double q = std::fabs(q1_[uj]);

            if (both_wet) {
                if (q1_[uj] < 0.0) {
                    // Reverse flow: check upstream end
                    if (z1_off_eff > 0.0) {
                        XSectParams& xs = xs_ref();
                        cached_yN = computeYnorm(xs, beta_j, qmax_j, q);
                        cached_yC = xsect::getYcrit(xs, q);
                        double ycMin = std::min(cached_yN, cached_yC);
                        if (y1 < ycMin)
                            fc = FlowClass::UP_CRITICAL;
                    }
                } else {
                    // Normal flow: check downstream end
                    if (z2_off_eff > 0.0) {
                        XSectParams& xs = xs_ref();
                        cached_yN = computeYnorm(xs, beta_j, qmax_j, q);
                        cached_yC = xsect::getYcrit(xs, q);
                        double ycMin = std::min(cached_yN, cached_yC);
                        double ycMax = std::max(cached_yN, cached_yC);
                        if (y2 < ycMin) {
                            fc = FlowClass::DN_CRITICAL;
                        } else if (y2 < ycMax) {
                            if (ycMax - ycMin < FUDGE)
                                fasnh = 0.0;
                            else
                                fasnh = (ycMax - y2) / (ycMax - ycMin);
                        }
                    }
                }
            } else if (up_dry_only) {
                const double z1_elev = inv1 + z1_off;
                if (h2 < z1_elev) {
                    fc = FlowClass::UP_DRY;
                } else if (z1_off_eff > 0.0) {
                    XSectParams& xs = xs_ref();
                    cached_yN = computeYnorm(xs, beta_j, qmax_j, q);
                    cached_yC = xsect::getYcrit(xs, q);
                    fc = FlowClass::UP_CRITICAL;
                }
            } else { // dn_dry_only
                const double z2_elev = inv2 + z2_off;
                if (h1 < z2_elev) {
                    fc = FlowClass::DN_DRY;
                } else if (z2_off_eff > 0.0) {
                    XSectParams& xs = xs_ref();
                    cached_yN = computeYnorm(xs, beta_j, qmax_j, q);
                    cached_yC = xsect::getYcrit(xs, q);
                    fc = FlowClass::DN_CRITICAL;
                }
            }
        }

        // ---- Apply flow classification to surface area and depths ----
        // Reuse cached yN/yC from classification above to avoid recomputation.
        switch (fc) {
        case FlowClass::SUBCRITICAL: {
            // Surface-area contribution matches legacy findSurfArea (dwflow.c:464-472):
            //   surfArea1 = (w1 + wMid) * length / 4
            //   surfArea2 = (wMid + w2) * length / 4 * fasnh
            // For closed conduits in surcharge, w1/w2/wMid come from STEP B
            // with a CrownCutoff cap (not zero), matching legacy getWidth(),
            // so we must NOT skip this branch when y1/y2 >= yf — the capped
            // widths provide the correct (small, non-zero) contribution that
            // keeps the Picard denominator at end nodes bounded.
            double w1 = width1_[uj];
            double wM = width_mid_[uj];
            double w2 = width2_[uj];
            // PARITY dwflow.c findSurfArea: under SLOT each width is the secant of
            // the booked area over the step once the step touches the slot
            // (slotStepWidth, issue #225); the step-start end depths take the
            // same clamps as STEP A, from the committed node depths.
            if (surcharge_method == SurchargeMethod::SLOT && !tile_is_open_[uci]) {
                const double z1 = inv1 + z1_off;
                const double z2 = inv2 + z2_off;
                const double y1_old =
                    std::max(std::max(nodes.old_depth[un1] + inv1, z1) - z1, FUDGE);
                const double y2_old =
                    std::max(std::max(nodes.old_depth[un2] + inv2, z2) - z2, FUDGE);
                const double yM_old = std::max(0.5 * (y1_old + y2_old), FUDGE);
                const XSectParams& xs = xs_ref();
                const double af = tile_a_full_[uci];
                const double wmx = tile_w_max_[uci];
                w1 = slotStepWidth(xs, y1, y1_old, yf, af, wmx, w1);
                w2 = slotStepWidth(xs, y2, y2_old, yf, af, wmx, w2);
                wM = slotStepWidth(xs, depth_mid_[uj], yM_old, yf, af, wmx, wM);
            }
            // No width floor: legacy assigns the area unconditionally
            // (dwflow.c:550-554). Gating on width_mid_ > FUDGE dropped the
            // whole contribution of a barely-wet conduit, so its end nodes
            // fell back to MIN_SURFAREA and their depth update overshot —
            // 1950-h-h-elements' S147-283 at routing step 197.
            surfArea1 = (w1 + wM) * length / 4.0;
            surfArea2 = (wM + w2) * length / 4.0 * fasnh;
            break;
        }
        case FlowClass::UP_CRITICAL: {
            // Use cached yN/yC (already computed during classification)
            y1 = cached_yC;
            if (cached_yN < cached_yC)
                y1 = cached_yN;
            y1 = std::max(y1, FUDGE);
            const double z1_elev = inv1 + z1_off;
            h1 = z1_elev + y1;
            double yMid = std::max(0.5 * (y1 + y2), FUDGE);
            double w2 = width2_[uj];
            XSectParams& xs = xs_ref();
            double wM = xsect::getWofY(xs, yMid);
            // PARITY dwflow.c:521-523 + getWidth() (dwflow.c:632-641):
            // the surface-area midpoint width is getWidth(yMid) — the
            // Preissmann slot width when active, else capped at
            // CrownCutoff*yFull for closed sections. Only width_mid_
            // (Froude) keeps the raw getWofY value, matching legacy
            // link_getFroude's uncapped xsect_getWofY.
            double wMsa;
            double wSlotM = getSlotWidth(yMid, yf, tile_w_max_[uci], tile_is_open_[uci]);
            if (wSlotM > 0.0)
                wMsa = wSlotM;
            else if (yMid / yf >= getCrownCutoff() && !xsect::isOpen(xs))
                wMsa = xsect::getWofY(xs, getCrownCutoff() * yf);
            else
                wMsa = wM;
            surfArea2 = (wMsa + w2) * length * 0.5;
            depth1_[uj] = y1;
            depth_mid_[uj] = yMid;
            width_mid_[uj] = wM; // patch width for modified depth
            h1_[uj] = h1;
            break;
        }
        case FlowClass::DN_CRITICAL: {
            // Use cached yN/yC (already computed during classification)
            y2 = cached_yC;
            if (cached_yN < cached_yC)
                y2 = cached_yN;
            y2 = std::max(y2, FUDGE);
            const double z2_elev = inv2 + z2_off;
            h2 = z2_elev + y2;
            double yMid = std::max(0.5 * (y1 + y2), FUDGE);
            double w1 = width1_[uj];
            XSectParams& xs = xs_ref();
            double wM = xsect::getWofY(xs, yMid);
            // PARITY dwflow.c:531-535 + getWidth() (dwflow.c:632-641):
            // the surface-area midpoint width is getWidth(yMid) — the
            // Preissmann slot width when active, else capped at
            // CrownCutoff*yFull for closed sections. Only width_mid_
            // (Froude) keeps the raw getWofY value, matching legacy
            // link_getFroude's uncapped xsect_getWofY.
            double wMsa;
            double wSlotM = getSlotWidth(yMid, yf, tile_w_max_[uci], tile_is_open_[uci]);
            if (wSlotM > 0.0)
                wMsa = wSlotM;
            else if (yMid / yf >= getCrownCutoff() && !xsect::isOpen(xs))
                wMsa = xsect::getWofY(xs, getCrownCutoff() * yf);
            else
                wMsa = wM;
            surfArea1 = (w1 + wMsa) * length * 0.5;
            depth2_[uj] = y2;
            depth_mid_[uj] = yMid;
            width_mid_[uj] = wM; // patch width for modified depth
            h2_[uj] = h2;
            break;
        }
        case FlowClass::UP_DRY: {
            y1 = FUDGE;
            double yMid = std::max(0.5 * (FUDGE + y2), FUDGE);
            double w1 = width1_[uj];
            double w2 = width2_[uj];
            double wM = width_mid_[uj]; // use current width for surface area
            surfArea2 = (wM + w2) * length / 4.0;
            if (z1_off <= 0.0)
                surfArea1 = (w1 + wM) * length / 4.0;
            depth1_[uj] = FUDGE;
            depth_mid_[uj] = yMid;
            // Patch width_mid for modified depth (used by momentum solver)
            {
                XSectParams& xs = xs_ref();
                width_mid_[uj] = xsect::getWofY(xs, yMid);
            }
            break;
        }
        case FlowClass::DN_DRY: {
            y2 = FUDGE;
            double yMid = std::max(0.5 * (y1 + FUDGE), FUDGE);
            double w1 = width1_[uj];
            double w2 = width2_[uj];
            double wM = width_mid_[uj]; // use current width for surface area
            surfArea1 = (wM + w1) * length / 4.0;
            if (z2_off <= 0.0)
                surfArea2 = (w2 + wM) * length / 4.0;
            depth2_[uj] = FUDGE;
            depth_mid_[uj] = yMid;
            // Patch width_mid for modified depth (used by momentum solver)
            {
                XSectParams& xs = xs_ref();
                width_mid_[uj] = xsect::getWofY(xs, yMid);
            }
            break;
        }
        case FlowClass::DRY:
            surfArea1 = FUDGE * length / 2.0;
            surfArea2 = surfArea1;
            break;
        default:
            break;
        }

        surf_area1_[uj] = surfArea1;
        surf_area2_[uj] = surfArea2;
        fasnh_[uj] = fasnh;
        links.flow_class[uj] = fc;
    }

    // ---- STEP D: Batch compute areas and hyd-rad from (modified) depths ----
    // Fused from previous 4-pass (computeAreas d1, computeAreas d2,
    // computeAreaAndHydRad dm, computeHydRad d1) into 3 passes:
    //   d1 → (a1, hrad1)   via computeAreaAndHydRad (was 2 passes + slot)
    //   d2 → a2            via computeAreas
    //   dm → (am, hrad_mid) via computeAreaAndHydRad
    // Saves one gather of depth1_ plus kernel bookkeeping per Picard iter.
    double* OPENSWMM_RESTRICT p_d1 = depth1_.data();
    double* OPENSWMM_RESTRICT p_d2 = depth2_.data();
    double* OPENSWMM_RESTRICT p_dm = depth_mid_.data();
    double* OPENSWMM_RESTRICT p_a1 = area1_.data();
    double* OPENSWMM_RESTRICT p_a2 = area2_.data();
    double* OPENSWMM_RESTRICT p_am = area_mid_.data();
    double* OPENSWMM_RESTRICT p_hm = hrad_mid_.data();
    double* OPENSWMM_RESTRICT p_h1 = hrad1_.data();
    double* OPENSWMM_RESTRICT p_wm = width_mid_.data();
    (void)p_wm; // width_mid_ already computed in STEP B

    // Team-split (B3) — same slice contract as STEP B (see
    // computeAreaHydRadTripleTeam): disjoint single-producer element writes,
    // bit-identical to the former serial `omp single` at any thread count.
    // STEP C's closing barrier ordered the (modified) depth inputs; the
    // explicit barrier below orders areas/hyd-radii for their cross-slice
    // consumers (STEP E / momentumKernels, which partition by conduit, not
    // by shape group).
    {
        const int d_tid = omp_get_thread_num();
        const int d_nth = omp_get_num_threads();
        groups_->computeAreaHydRadTripleTeam(p_d1, p_d2, p_dm, p_a1, p_a2, p_am, p_h1, p_hm,
                                             n_links_, d_tid, d_nth);
    }
#pragma omp barrier
    // width_mid_ already computed in STEP B; UP/DN_CRITICAL/DRY cases
    // patched inline in STEP C.

    // ---- STEP E: Preissmann slot overrides (conduits only) ----
    //   Overrides area1/2/mid, width_mid, hrad_mid, hrad1 for surcharged
    //   conduits (depth > xsect_y_full). Applied AFTER the batch geometry
    //   kernels above so the slot overwrites whatever the shape kernel
    //   produced for above-full depth.
    if (surcharge_method == SurchargeMethod::DYNAMIC_SLOT) {
// Dynamic Preissmann Slot: area-based transient storage (Sharior et
// al. 2023). Serial inside `omp single`: dps_ state accumulation is
// kept off the team on purpose (not a hot path; not used by the
// parity models).
#pragma omp single
        {
            applyDPSGeometry(ctx);
        }
    } else if (surcharge_method == SurchargeMethod::TPA) {
// TPA (issue #156): same serialization rationale as DPS — the
// override is a cheap per-conduit pass and stays off the team.
#pragma omp single
        {
            applyTpaGeometry(ctx);
        }
    }
    // Static slot (Sjoberg formula) / EXTRAN STEP E overrides are FUSED into
    // the per-conduit momentumKernels loop (own-element writes only; a
    // bypassed conduit's overrides are held — identical values, since its
    // depth inputs are held by the bypass mask above). See momentumKernels.
}

// ============================================================================
// recomputeConduitLossOne -- per-Picard-iteration evap/seepage (legacy parity)
//
// Mirrors legacy dwflow_findConduitFlow: link_getLossRate (link.c:1337) is
// called EVERY iteration for each conduit that is NOT DRY/UP_DRY/DN_DRY (those
// hit the dwflow.c:162 early return, so their stored loss rate is left
// unchanged). Uses depth = 0.5*(oldDepth + newDepth) at the current iterate and
// the FAITHFUL transect top width (xsect::getWofY via buildXSP), with the DW
// volume cap = newVolume/(barrels*tstep) and per-component clamp order
// (comp*q/total). The once-per-step Router::computeConduitLosses used the
// start-of-step depth with NO flow-class gate, which (a) leaked a spurious
// evap/seep loss onto dry/up-dry conduits (e.g. user2 TW01250) and (b) froze
// the rate for the whole step — both seeds amplified by surcharge.
//
// Per-element form: called from the fused momentumKernels team loop for one
// conduit at a time (own-element reads/writes only — parallel-safe). Callers
// must skip the call while losses_all_zero_ (dead-work latch, bit-exact:
// with zero evaporation and no conduit seepage anywhere the pass would write
// zeros over already-zero rates; the latch is updated once per timestep in
// execute()).
// ============================================================================

void DWSolver::recomputeConduitLossOne(SimulationContext& ctx, double dt, int ci) {
    auto& links = ctx.links;
    auto& CD = ctx.link_subtypes.conduits;
    const double evap = evap_rate;

    {
        const auto uci = static_cast<std::size_t>(ci);
        const int uj = conduit_idx_[uci];
        const auto u = static_cast<std::size_t>(uj);
        // ConduitData is indexed by conduit ROW, which is NOT the tile index:
        // conduit_idx_ skips DUMMY-shaped conduits, so on any deck holding one
        // the two diverge from that conduit on. Reading `CD.length[uci]` /
        // `CD.seep_rate[uci]` took ANOTHER conduit's geometry (greenville's
        // 407OF evaporated over 215 ft instead of its own 415), and writing
        // the loss rates at `[uci]` put them in a row that SWMMEngine's mass
        // balance, QualityRouting and the KW solver then read as some other
        // conduit's.
        const auto ucr = static_cast<std::size_t>(tile_crow_[uci]);

        // PARITY dwflow.c:118-119 + :189-203: findConduitFlow ZEROES
        // Conduit.evapLossRate/seepLossRate on entry and only recomputes them
        // (link_getLossRate at :261) past the dry/closed/empty early return —
        // a conduit that comes out DRY, UP_DRY, DN_DRY, closed by its setting,
        // or with aMid <= FUDGE books NO loss that iteration. Retaining the
        // previous value here left a stale evaporation loss on a near-dry
        // reach (50-transects CDT-521), halved into both end nodes' outflow.
        // A bypassed conduit keeps its last-computed class and aMid, so this
        // recompute reproduces the value legacy retains for it.
        const FlowClass fc = links.flow_class[u];
        if (fc == FlowClass::DRY || fc == FlowClass::UP_DRY || fc == FlowClass::DN_DRY ||
            area_mid_[u] <= FUDGE || tile_is_closed_[uci] || links.setting[u] == 0.0) {
            CD.evap_loss_rate[ucr] = 0.0;
            CD.seep_loss_rate[ucr] = 0.0;
            return;
        }

        // depth = 0.5*(oldDepth + newDepth) — current iterate (legacy link.c:1349)
        const double depth = 0.5 * (links.old_depth[u] + links.depth[u]);
        double evap_loss = 0.0;
        double seep_loss = 0.0;

        if (depth > FUDGE) {
            // Routing length (legacy conduit_getLength), not modLength.
            double length = CD.true_length[ucr];
            if (length <= 0.0)
                length = CD.length[ucr];
            if (length <= 0.0)
                length = CD.mod_length[ucr];
            const int shape = links.xsect_batch_shape[u];

            // The compiled boundary decides for a POLYGON (or an EXACT section);
            // see link::isOpenSection. (Named is_open_sect, not isOpenShape: that
            // is a file-scope function here and a local would shadow it.)
            const bool is_open_sect = link::isOpenSection(links, u, ctx.cheb_sections);
            // G-X4: an aquifer-coupled conduit runs the signed law even
            // with no [LOSSES] seepage rate — `[2D_AQUIFER_LINKS] KC` is
            // what lets a pipe that never leaked GAIN below the table.
            const bool gw_two_way = !CD.gw_coupled.empty() && CD.gw_coupled[ucr] != 0;
            const double k_seep = gw_two_way ? CD.gw_kc[ucr] : CD.seep_rate[ucr];
            const bool wantEvap = is_open_sect && evap > 0.0;
            const bool wantSeep = k_seep > 0.0;
            if (wantEvap || wantSeep) {
                const XSectParams xs = buildXSP(ctx, u); // faithful incl. transect
                if (wantEvap) {
                    const double topWidth = xsect::getWofY(xs, depth);
                    evap_loss = topWidth * length * evap;
                }
                if (wantSeep) {
                    double d_seep = depth;
                    if (shape != static_cast<int>(XSectShape::RECT_CLOSED) && d_seep >= xs.yw_max)
                        d_seep = xs.yw_max;
                    const double width = (shape == static_cast<int>(XSectShape::RECT_CLOSED))
                                             ? xs.w_max
                                             : xsect::getWofY(xs, d_seep);
                    seep_loss = k_seep * width * length;
                    // Monthly conductivity adjustment (legacy link.c:1378:
                    // seepLossRate *= Adjust.hydconFactor). infil_factor
                    // mirrors adjust_hydcon[mon] each step (A2d) and is 1.0
                    // exactly on unadjusted decks.
                    seep_loss *= ctx.climate_state.infil_factor;
                    // G-X4: the signed conductance about the invert. The
                    // factor is 1.0 — this line a no-op — for a full pipe
                    // over a table at or below its invert, which is the
                    // regime legacy's unit gradient assumes.
                    if (gw_two_way) {
                        seep_loss *= hydraulics::aquiferSeepFactor(depth, CD.gw_head_rel[ucr],
                                                                   CD.gw_dc[ucr]);
                        seep_loss = hydraulics::capAquiferGain(seep_loss, CD.gw_gain_max[ucr]);
                    }
                }
            }

            // Rates are per barrel; links.volume covers all barrels (USEPA #234).
            // If loss exceeds per-barrel inventory/dt, scale both components.
            // G-X4: a GAINING conduit (seep_loss < 0) adds water rather than
            // taking it, so it is not part of what the conduit can afford —
            // the cap sees the losing components only, and the gain passes
            // through untouched (it is bounded by the aquifer instead).
            double total = evap_loss + std::max(seep_loss, 0.0);
            if (total > 0.0) {
                const double q = links.volume[u] / (dt * CD.barrels[ucr]);
                if (total > q) {
                    evap_loss = evap_loss * q / total;
                    if (seep_loss > 0.0)
                        seep_loss = seep_loss * q / total;
                }
            }
        }

        // G-X4: a host's exchange (swmm_forcing_link_seepage) has the last
        // word — it is applied after the volume cap, because the host is
        // asserting a flux the conduit is required to carry, not competing
        // for the water the conduit happens to hold.
        hydraulics::applySeepageForcing(ctx, u, seep_loss);

        CD.evap_loss_rate[ucr] = evap_loss;
        CD.seep_loss_rate[ucr] = seep_loss;
    }
}

// ============================================================================
// momentumKernels -- fused per-conduit Picard tail (formerly the separate
// solveMomentumBatch pre-init + classifyMomentumCategories + STEP E slot
// overrides + recomputeConduitLosses passes + kernel dispatch + flow commit).
//
// An orphaned `omp for` over conduits on the persistent team, except when
// UF's in-place neighbor stencil requires the established serial link order.
// The fused kernel retains each conduit's geometry/momentum/commit sequence.
// ============================================================================

void DWSolver::momentumKernels(SimulationContext& ctx, double dt, int step) {
    auto& links = ctx.links;
    // Replicated per-thread constants — identical across the team.
    const bool static_slot_e = (surcharge_method != SurchargeMethod::DYNAMIC_SLOT);
    const bool do_losses = !losses_all_zero_;
    const bool any_chamber = any_chamber_node_;

    // Virtual-junction pair cache for this Picard iteration (shared sigma,
    // cross-junction upwind states, dq4j). Serial: pair count is tiny; the
    // single's implicit barrier orders the cache before the kernel loop.
    // No-op (no single, no barrier) for models without virtual junctions.
    if (!vjunc_.empty()) {
#pragma omp single
        vjPrepareIteration(ctx, dt);
    }

    auto solve_conduit = [&](int ci) {
        auto uci = static_cast<std::size_t>(ci);
        int j = tile_uj_[uci];
        auto uj = static_cast<std::size_t>(j);

        // Pre-init conduit flow: copy current flow (non-conduit flows are
        // handled by the non_conduit_fn callback).
        //
        // A BYPASSED conduit (both end nodes already converged) skips the
        // momentum solve below, so it must RETAIN its last-computed dqdh —
        // exactly as legacy does (it never clears Link[i].dqdh; findLinkFlows
        // still scatters the cached value via updateNodeFlows for every
        // conduit, bypassed or not). Zeroing it dropped each bypassed link's
        // dQ/dH from the node's sumdqdh, collapsing the surcharge
        // depth-update denominator to 0 and wrecking Picard convergence
        // (90% non-converging vs legacy's ~36%).
        new_flow_[uj] = links.flow[uj];

        // A BYPASSED conduit (both end nodes converged) is not solved this
        // iteration, and legacy findLinkFlows does not call findConduitFlow
        // for it — so its evap/seepage loss rates stay at whatever its LAST
        // solve left (dwflow.c:118-119 zero them on entry, :261 recomputes
        // them). Its depth keeps moving with its end nodes, so recomputing
        // the loss here from that fresher depth booked a different loss than
        // legacy into both end nodes (50-transects: node PURGATORY_7's
        // outflow after step 1 was half a stale-vs-fresh evaporation loss).
        if (bypassed_[uj])
            return;

        // Per-iterate evap/seepage loss recompute (flow-class gated inside).
        if (do_losses)
            recomputeConduitLossOne(ctx, dt, ci);

        dqdh_[uj] = 0.0;

        // ---- STEP E: Preissmann slot overrides (static slot / EXTRAN) ----
        // Overrides own-element area1/2/mid, width_mid, hrad_mid, hrad1 for
        // surcharged depths (depth > y_full), AFTER the batch geometry
        // kernels (behind computeLinkGeometry's STEP D barrier) and BEFORE
        // classification/kernel below, preserving the former phase order.
        // Bypassed conduits keep their held overrides — identical values,
        // since their depth inputs are held by the bypass mask.
        // (DYNAMIC_SLOT applies its DPS overrides inside computeLinkGeometry.)
        if (static_slot_e) {
            double yf = tile_y_full_[uci];
            double af = tile_a_full_[uci];
            double rf = tile_r_full_[uci];
            double wm = tile_w_max_[uci];
            const bool open = tile_is_open_[uci];

            // legacy getArea / getHydRad (dwflow.c): AT or above full depth
            // the area is aFull (+ the slot's share, below) and the
            // hydraulic radius is rFull — the geometry kernels do not all
            // reproduce the setup's rFull at exactly y == yFull: the
            // FILLED_CIRCULAR scalar fallback forms a/p through the circular
            // tables and lands an ulp off (user1-filled-circular, a 1-ulp
            // flow difference on step 559 that grew to 0.3 %).
            if (depth1_[uj] >= yf) {
                area1_[uj] = af;
                hrad1_[uj] = rf;
            }
            if (depth2_[uj] >= yf) {
                area2_[uj] = af;
            }
            if (depth_mid_[uj] >= yf) {
                area_mid_[uj] = af;
                hrad_mid_[uj] = rf;
            }

            // PARITY dwflow.c getArea()/getHydRad(): above full depth the
            // area is aFull + (y - yFull)·wSlot UNCONDITIONALLY — wSlot is 0
            // for an open shape under SLOT (its depth is not capped, so its
            // area stops at aFull while its width keeps growing) — and the
            // hydraulic radius is rFull. Legacy tests `y >= yFull`; at exactly
            // full depth every kernel already returns aFull/rFull (tables end
            // at 1.0, formula shapes reproduce setParams), so the strict test
            // is numerically the same and leaves the kernel values in place.
            // TPA (issue #156): above the crown the conduit rides its constant slot line
            // A = A_full + w·(y − y_full), top width w — the width STEP B gave the end
            // nodes, so the head they carry is booked in the link's volume.
            const bool tpa_line = surcharge_method == SurchargeMethod::TPA && !tile_is_open_[uci] &&
                                  tpa_w_[uci] > 0.0;
            if (depth1_[uj] > yf) {
                if (tpa_line) {
                    area1_[uj] = af + tpa_w_[uci] * (depth1_[uj] - yf);
                } else {
                    const double wSlot = getSlotWidth(depth1_[uj], yf, wm, open);
                    area1_[uj] = af + (wSlot > 0.0 ? slotArea(depth1_[uj], yf, wm) : 0.0);
                }
                hrad1_[uj] = rf;
            }
            if (depth2_[uj] > yf) {
                if (tpa_line) {
                    area2_[uj] = af + tpa_w_[uci] * (depth2_[uj] - yf);
                } else {
                    const double wSlot = getSlotWidth(depth2_[uj], yf, wm, open);
                    area2_[uj] = af + (wSlot > 0.0 ? slotArea(depth2_[uj], yf, wm) : 0.0);
                }
            }
            const double yMid = depth_mid_[uj];
            if (yMid > yf) {
                if (tpa_line) {
                    area_mid_[uj] = af + tpa_w_[uci] * (yMid - yf);
                    width_mid_[uj] = tpa_w_[uci];
                } else {
                    const double wSlot = getSlotWidth(yMid, yf, wm, open);
                    area_mid_[uj] = af + (wSlot > 0.0 ? slotArea(yMid, yf, wm) : 0.0);
                    if (wSlot > 0.0)
                        width_mid_[uj] = wSlot;
                }
                hrad_mid_[uj] = rf;
            }
        }

        // ---- Momentum category classification (own-element inputs) ----
        FlowClass fc = links.flow_class[uj];
        double aMid = area_mid_[uj];
        double yf_c = tile_y_full_[uci];
        bool isFull = (depth1_[uj] >= yf_c && depth2_[uj] >= yf_c);

        MomentumCategory cat;
        // dwflow.c:111 `if (Link.setting == 0) isClosed = TRUE`: a conduit a
        // control rule has CLOSED (setting 0, e.g. `CONDUIT X STATUS =
        // CLOSED`) takes the zero-flow branch every iteration. The tile flag
        // is the C-API's static closure; the rule's setting changes at run
        // time (miami-usgs-rdii's valve conduit kept flowing while closed).
        if (fc == FlowClass::DRY || fc == FlowClass::UP_DRY || fc == FlowClass::DN_DRY ||
            aMid <= FUDGE || tile_is_closed_[uci] || links.setting[uj] == 0.0) {
            cat = MomentumCategory::SKIP_DRY;
        } else if (tile_is_force_main_[uci] && isFull) {
            // Legacy selects by the global FORCE_MAIN_EQUATION option
            // (forcmain.c ForceMainEqn), not by inspecting the coefficient.
            cat = (ctx.options.force_main_eqn == 1) ? MomentumCategory::FORCE_MAIN_DW
                                                    : MomentumCategory::FORCE_MAIN_HW;
        } else if (!tile_is_open_[uci] && isFull) {
            cat = MomentumCategory::MANNING_CLOSED_FULL;
        } else if (tile_is_open_[uci]) {
            cat = MomentumCategory::MANNING_OPEN;
        } else {
            cat = MomentumCategory::MANNING_CLOSED_FS;
        }
        category_[uj] = cat;

        // ---- Momentum kernel dispatch ----
        switch (cat) {
        case MomentumCategory::SKIP_DRY:
            processDryLink(ctx, dt, uj);
            break;
        case MomentumCategory::MANNING_OPEN:
        case MomentumCategory::MANNING_CLOSED_FS:
        case MomentumCategory::MANNING_CLOSED_FULL:
            processManningLink(ctx, dt, step, uj, cat);
            break;
        case MomentumCategory::FORCE_MAIN_HW:
        case MomentumCategory::FORCE_MAIN_DW:
            processForceMainLink(ctx, dt, step, uj, cat);
            break;
        default:
            break;
        }

        if (any_chamber && (ctx.nodes.storage_area[links.node1[uj]] > 0.0 ||
                            ctx.nodes.storage_area[links.node2[uj]] > 0.0)) {
            double a1 = area1_[uj], a2 = area2_[uj];
            const double y1 = std::max(0.0, ctx.nodes.depth[links.node1[uj]] - links.offset1[uj]);
            const double y2 = std::max(0.0, ctx.nodes.depth[links.node2[uj]] - links.offset2[uj]);
            if (y1 < FUDGE)
                a1 = chamberEndArea(ctx, static_cast<int>(uj), y1);
            if (y2 < FUDGE)
                a2 = chamberEndArea(ctx, static_cast<int>(uj), y2);
            // Wetting-depth geometry conditions momentum, never inventory.
            links.volume[uj] = bookedMeanArea(links, uj, uci, a1, a2) * tile_links_length_[uci] *
                               tile_barrels_d_[uci];
        }

        // UF reads neighboring flow/area in this loop. Its ordered path
        // below preserves which neighbors have already been updated.
        // Bypassed links hold links.flow == new_flow_ from their last commit.
        links.flow[uj] = new_flow_[uj];
        // Publish the conduit dqdh alongside (legacy keeps Link.dqdh
        // current for every link). Nothing in the conduit path reads it —
        // the CSR gather uses dqdh_ directly — but the SWMM_TRACE_DUMP_STEP
        // element dump prints links.dqdh, which held 0 for conduits and
        // made per-element dqdh comparison against legacy impossible.
        links.dqdh[uj] = dqdh_[uj];
    };

    if (unsteady_friction != 0 && uf_k3 > 0.0) {
// Preserve the established serial UF stencil, including slot-area
// overrides and flow commits. A previous-iterate snapshot would
// change that numerical method; concurrent in-place reads are a race.
// The single barrier publishes the completed momentum phase.
#pragma omp single
        {
            for (int ci = 0; ci < n_conduits_; ++ci)
                solve_conduit(ci);
        }
    } else {
#pragma omp for schedule(static)
        for (int ci = 0; ci < n_conduits_; ++ci)
            solve_conduit(ci);
    }
}

// ============================================================================
// processDryLink -- trivial: zero flow, minimal bookkeeping (per-element)
// ============================================================================

void DWSolver::processDryLink(SimulationContext& ctx, double dt, std::size_t uj) {
    (void)dt; // unused — kept for signature uniformity across kernels
    auto& links = ctx.links;
    const double dt_g = dt_gravity_;

    auto uci = static_cast<std::size_t>(tile_uj_to_ci_[uj]);
    double aMid = area_mid_[uj];
    double barrels_d = tile_barrels_d_[uci];
    area_mid_[uj] = 0.5 * (area1_[uj] + area2_[uj]);
    // PARITY dwflow.c:171: dry-link dqdh = GRAVITY*dt*aMid / length * barrels.
    // Divide by the cached (mod)length directly — x/L != x*(1/L) in IEEE-754,
    // and this dqdh is scattered into the node sumdqdh denominator, so a 1-ULP
    // error here (e.g. high-offset dry conduit TW01221) shifts the surcharge
    // head solve and gets amplified by the sign-flip clamp. (dt_g == dt*GRAVITY
    // matches legacy GRAVITY*dt by commutativity.)
    dqdh_[uj] = dt_g * aMid / tile_length_[uci] * barrels_d;
    froude_[uj] = 0.0;
    new_flow_[uj] = 0.0;
    q1_[uj] = 0.0; // legacy dwflow.c:196 Conduit.q1 = 0
    double yf = tile_y_full_[uci];
    links.depth[uj] = std::min(depth_mid_[uj], yf);
    // Volume uses RAW user-input length to match legacy. Legacy
    // `dwflow.c:174` computes `Link[j].newVolume = aMid * link_getLength(j)
    // * barrels`, where `link_getLength` returns `Conduit[k].length` for
    // non-IRREGULAR conduits (`link.c:1211`). `Conduit[k].length` is set
    // once at parse-time (`link.c:346`) and never reassigned — it is the
    // raw input length, NOT the routing-lengthened `Conduit[k].modLength`.
    // The lengthened length is used only in the momentum equation
    // (dq2/dq4/dq5/dqdh) per `dwflow.c:133`.
    links.volume[uj] = bookedMeanArea(links, uj, uci, area1_[uj], area2_[uj]) *
                       tile_links_length_[uci] * barrels_d;
}

// ============================================================================
// applyFlowLimits -- shared post-processing (inlet, normal flow, relaxation,
//                    flap gates, dry node checks, depth/volume update)
// ============================================================================

void DWSolver::applyFlowLimits(SimulationContext& ctx, double dt, int step, std::size_t uj,
                               double& q, double qLast, double barrels_d, bool isFull) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;
    auto& CD =
        ctx.link_subtypes.conduits; // inlet_control / normal_flow_limited, indexed by conduit ROW
    const int normal_flow_ltd = ctx.options.normal_flow_ltd;
    // Phase A extension: read invariants from the conduit-dense tile.
    auto uci = static_cast<std::size_t>(tile_uj_to_ci_[uj]);
    double yf = tile_y_full_[uci];
    double h1 = h1_[uj];
    int n1 = tile_n1_[uci];
    int n2 = tile_n2_[uci];
    auto un1 = static_cast<std::size_t>(n1);
    auto un2 = static_cast<std::size_t>(n2);

    // Inlet control and normal flow limiting
    const auto ucr = static_cast<std::size_t>(tile_crow_[uci]);
    CD.inlet_control[ucr] = uint8_t{0};
    CD.normal_flow_limited[ucr] = uint8_t{0};
    if (q > 0.0) {
        if (tile_culvert_code_[uci] > 0 && !isFull) {
            // legacy culvert_getInflow(j, q, h1): the head above the
            // culvert's upstream invert, the conduit's own section (the
            // Form-1 codes solve for critical depth on it), and — when the
            // inlet controls — legacy's dQdH replaces the link's dqdh.
            const double y_in = h1 - (tile_inv1_elev_[uci] + tile_z1_off_[uci]);
            double dqdh_culv = 0.0;
            bool inlet = false;
            const XSectParams xs_c = buildXSP(ctx, uj);
            const double q_inlet = culvert::getInflow(q, y_in, xs_c, tile_slope_[uci],
                                                      tile_culvert_code_[uci], dqdh_culv, inlet);
            if (inlet) {
                q = q_inlet;
                dqdh_[uj] = dqdh_culv;
                CD.inlet_control[ucr] = uint8_t{1};
            }
        } else {
            FlowClass fc2 = links.flow_class[uj];
            int nfl = normal_flow_ltd;
            if (nfl != 3 && depth1_[uj] < yf &&
                (fc2 == FlowClass::SUBCRITICAL || fc2 == FlowClass::SUPERCRITICAL)) {
                bool hasOutfall = false;
                if (n1 >= 0 && n2 >= 0) {
                    hasOutfall = (nodes.type[un1] == NodeType::OUTFALL ||
                                  nodes.type[un2] == NodeType::OUTFALL);
                }
                bool slope_check =
                    (nfl == 0 || nfl == 2 || hasOutfall) && (depth1_[uj] < depth2_[uj]);
                bool froude_check = false;
                if (!slope_check && (nfl == 1 || nfl == 2) && !hasOutfall) {
                    if (depth1_[uj] > FUDGE && depth2_[uj] > FUDGE) {
                        // PARITY dwflow.c checkNormalFlow → link_getFroude
                        // (link.c:860-873): the hydraulic depth uses the RAW
                        // top width xsect_getWofY(y1) — NOT the STEP-B
                        // CrownCutoff-capped width1_ (which overstates Froude
                        // for a nearly-full pipe and spuriously fires the
                        // normal-flow limit) — and a CLOSED conduit within
                        // FUDGE of full has Froude 0 (no limit check).
                        const double y1d = depth1_[uj];
                        const bool closed_nearfull = !tile_is_open_[uci] && (yf - y1d <= FUDGE);
                        if (!closed_nearfull) {
                            double v1 = q / area1_[uj];
                            XSectParams xs = buildXSP(ctx, uj);
                            double w1 = xsect::getWofY(xs, y1d);
                            // Legacy divides A/W with no zero guard; y1 < yf
                            // and not near-full keeps W finite here.
                            double dh1 = area1_[uj] / w1;
                            double f1 = std::fabs(v1) / std::sqrt(constants::GRAVITY * dh1);
                            froude_check = (f1 >= 1.0);
                        }
                    }
                }
                if (slope_check || froude_check) {
                    // PARITY dwflow.c:675: qNorm = beta*a1*pow(r1,2./3.) — (beta*a1)
                    // grouped first, libm std::pow (NOT cbrt(x*x)), raw upstream
                    // hyd radius (no FUDGE clamp). §6 fast-mode: cbrt(x*x) (opt-in).
#ifdef SWMM_FAST_MANNING_POW
                    double qNorm = tile_beta_[uci] * area1_[uj] * fastmath::pow2_3(hrad1_[uj]);
#else
                    double qNorm = tile_beta_[uci] * area1_[uj] * std::pow(hrad1_[uj], 2.0 / 3.0);
#endif
                    if (qNorm < q) {
                        q = qNorm;
                        CD.normal_flow_limited[ucr] = uint8_t{1};
                    }
                }
            }
        }
    }

    // Under-relaxation (after first iteration)
    if (step > 0) {
        q = (1.0 - omega) * qLast + omega * q;
        if (q * qLast < 0.0)
            q = 0.001 * ((q > 0.0) ? 1.0 : -1.0);
    }

    // Flow limit
    if (tile_q_limit_[uci] > 0.0) {
        if (std::fabs(q) > tile_q_limit_[uci])
            q = ((q > 0.0) ? 1.0 : -1.0) * tile_q_limit_[uci];
    }

    // Flap gate checks
    if (tile_has_flap_gate_[uci]) {
        if (q * static_cast<double>(tile_direction_[uci]) < 0.0)
            q = 0.0;
    }
    if (q < 0.0 && n2 >= 0 && nodes.type[un2] == NodeType::OUTFALL) {
        const int ofr = ctx.node_subtypes.outfall_row(n2);
        if (ofr >= 0 && ctx.node_subtypes.outfalls.has_flap_gate[static_cast<std::size_t>(ofr)])
            q = 0.0;
    }
    if (q > 0.0 && n1 >= 0 && nodes.type[un1] == NodeType::OUTFALL) {
        const int ofr = ctx.node_subtypes.outfall_row(n1);
        if (ofr >= 0 && ctx.node_subtypes.outfalls.has_flap_gate[static_cast<std::size_t>(ofr)])
            q = 0.0;
    }

    // Dry node check
    if (q > FUDGE && (any_lid_active_ ? lidnode::portDepth(ctx, n1, tile_z1_off_[uci])
                                      : nodes.depth[un1]) <= FUDGE)
        q = FUDGE;
    if (q < -FUDGE && (any_lid_active_ ? lidnode::portDepth(ctx, n2, tile_z2_off_[uci])
                                       : nodes.depth[un2]) <= FUDGE)
        q = -FUDGE;

    // Save new flow
    new_flow_[uj] = q * barrels_d;
    q1_[uj] = q; // legacy dwflow.c:365 Conduit.q1 = q (per barrel)

    // Update link depth and volume
    links.depth[uj] = std::min(depth_mid_[uj], yf);
    double aMidAvg = bookedMeanArea(links, uj, uci, area1_[uj], area2_[uj]);
    // Volume uses RAW user-input length (matching legacy `dwflow.c:288`:
    // `Link[j].newVolume = aMid * link_getLength(j) * barrels`).
    // `link_getLength` returns the raw `Conduit[k].length`, not the
    // routing-lengthened `Conduit[k].modLength`. See processDryLink note.
    links.volume[uj] = aMidAvg * tile_links_length_[uci] * barrels_d;

    // legacy dwflow.c:370 Conduit.fullState = link_getFullState(a1, a2, aFull)
    // (the dry exit leaves it as it was); bit 4 records Conduit.a1 >= aFull,
    // where dwflow has stored the MIDPOINT area in a1 — what dynwave
    // checkCapacity tests. Read only by the report statistics.
    const double a_full = links.xsect_a_full[uj];
    const bool up_full = area1_[uj] >= a_full;
    const bool dn_full = area2_[uj] >= a_full;
    const bool mid_full = area_mid_[uj] >= a_full;
    CD.full_state[ucr] =
        static_cast<int8_t>((up_full ? 1 : 0) | (dn_full ? 2 : 0) | (mid_full ? 4 : 0));
}

// ============================================================================
// processManningLink -- per-element kernel for MANNING_OPEN,
//                       MANNING_CLOSED_FS, and MANNING_CLOSED_FULL
// ============================================================================

void DWSolver::processManningLink(SimulationContext& ctx, double dt, int step, std::size_t uj,
                                  MomentumCategory cat) {
    auto& links = ctx.links;
    const auto& CD = ctx.link_subtypes.conduits; // Phase 6 Stage B: per-step evap/seep
    const int inert_damping = ctx.options.inertial_damping;
    const double dt_g = dt_gravity_;
    const bool is_closed_full = (cat == MomentumCategory::MANNING_CLOSED_FULL);
    const bool is_open_cat = (cat == MomentumCategory::MANNING_OPEN);

    // Phase A extension: read invariants from the conduit-dense tile.
    auto uci = static_cast<std::size_t>(tile_uj_to_ci_[uj]);
    double barrels_d = tile_barrels_d_[uci];
    double length = tile_length_[uci];
    double inv_len = tile_inv_length_[uci];
    double aMid = area_mid_[uj];
    double rMid = hrad_mid_[uj];
    double qLast = q1_[uj]; // legacy Conduit.q1 (per barrel)
    double yf = tile_y_full_[uci];
    bool isFull = (depth1_[uj] >= yf && depth2_[uj] >= yf);

    // Conveyance areas for the momentum equation — Preissmann slot excluded
    // (issue #144, see conveyArea). aMid/area1_/area2_ keep the slot for
    // storage and node continuity; only the momentum terms below are clamped.
    const double aFull = tile_a_full_[uci];
    const double a1Conv = conveyArea(area1_[uj], aFull);
    const double a2Conv = conveyArea(area2_[uj], aFull);
    const double aMidConv = conveyArea(aMid, aFull);

    // Velocity (clamped)
    double v = qLast / aMidConv;
    double absv = std::fabs(v);
    if (absv > MAX_VELOCITY) {
        v = (v > 0.0) ? MAX_VELOCITY : -MAX_VELOCITY;
        absv = MAX_VELOCITY;
    }
    velocity_[uj] = v;

    // Froude number — skip entirely for MANNING_CLOSED_FULL (fr=0, sig=0)
    double fr = 0.0;
    double sig = 0.0;
    if (!is_closed_full) {
        double wMid = width_mid_[uj];
        // PARITY: legacy link_getFroude (link.c) always uses the UNCAPPED top
        // width xsect_getWofY(yMid). STEP B stored a CrownCutoff-CAPPED width in
        // width_mid_ (correct for surface area). The flow-class branches
        // (UP/DN_CRITICAL, UP/DN_DRY) already re-patched width_mid_ to the
        // uncapped getWofY(depth_mid_) at their modified depths, so the ONLY
        // residual capped case is SUBCRITICAL with the mid-depth above the crown
        // cutoff. Recompute the uncapped width there to match legacy exactly;
        // every other path leaves width_mid_ untouched (bit-identical).
        if (links.flow_class[uj] == FlowClass::SUBCRITICAL && wcap_dm_[uj] < depth_mid_[uj]) {
            XSectParams xs = buildXSP(ctx, uj);
            wMid = xsect::getWofY(xs, depth_mid_[uj]);
        }
        // PARITY: legacy link_getFroude (link.c:864-873) zeros Froude ONLY for a
        // CLOSED conduit within FUDGE of full (yFull - yMid <= FUDGE); for an OPEN
        // conduit it computes a real Froude even when full (NO isFull short-
        // circuit). Use that exact per-shape gate, not the both-ends-full isFull
        // test — otherwise open/IRREGULAR channels that fill (user2/5) get fr=0
        // (and sigma=1) and closed pipes straddling the crown (user3) get a
        // spurious nonzero fr, both seeding surcharge divergence.
        const bool closed_nearfull = !tile_is_open_[uci] && (yf - depth_mid_[uj] <= FUDGE);
        if (depth_mid_[uj] > FUDGE && !closed_nearfull) {
            // #144: aMid, not aMidConv, is deliberate and equivalent here.
            // The slot only inflates area once depth_mid > y_full, and that
            // case is unreachable in this branch: a closed conduit above its
            // crown trips closed_nearfull above (fr = 0), and an open shape
            // gets slot width 0 from getSlotWidth() so STEP E never overrides
            // it. Keeping aMid preserves the legacy hydraulic-depth grouping.
            // PARITY: legacy link_getFroude re-evaluates xsect_getAofY(yMid)
            // rather than reusing the momentum area. Below full the two are
            // the same bits; ABOVE full (an open shape under SLOT, where yMid
            // is not clamped) aMid is clamped to aFull while getAofY
            // extrapolates — a trapezoid at 5.013 of 5 ft reads 65.30 ft2,
            // not 65.00, and the 0.46% hydraulic-depth gap moved user5-slot's
            // Courant step across a millisecond boundary.
            double aFr = aMid;
            if (depth_mid_[uj] > yf)
                aFr = xsect::getAofY(buildXSP(ctx, uj), depth_mid_[uj]);
            // PARITY: legacy divides A/W with no width guard. A top width
            // below FUDGE is real on sliver sections (an ellipse authored
            // 0.0001 ft wide has W ~ 3e-5 ft at shallow depth): the huge
            // hydraulic depth gives a small NONZERO Froude that can still
            // pass getLinkStep's 0.01 gate and set the variable step. Only
            // W == 0 short-circuits — legacy's A/0 = inf gives Fr = 0 too.
            double dh = (wMid > 0.0) ? aFr / wMid : 0.0;
            // PARITY: legacy link_getFroude computes fabs(v) / sqrt(GRAVITY * y)
            // (link.c); froudeNumber() is that expression in that order. A
            // precomputed sqrt(g) times sqrt(dh) reorders the FP ops and shifts
            // Froude across the sigma (0.5/1.0) and SUB/SUPER critical
            // knife-edges, amplifying into macroscopic transients.
            fr = (dh > 0.0) ? hydkernels::froudeNumber(absv, dh) : 0.0;
        }

        // Reclassify SUBCRITICAL → SUPERCRITICAL
        FlowClass fc = links.flow_class[uj];
        if (fc == FlowClass::SUBCRITICAL && fr > 1.0)
            links.flow_class[uj] = FlowClass::SUPERCRITICAL;

        // Branchless sigma
        sig = std::max(0.0, std::min(1.0, 2.0 * (1.0 - fr)));
    }
    froude_[uj] = fr;

    // Head values
    double h1 = h1_[uj];
    double h2 = h2_[uj];

    // Upstream weighting (use Froude-based sigma for rho BEFORE override)
    double r1_val = hrad1_[uj];
    double rho = 1.0;
    if (!is_closed_full && !isFull && qLast > 0.0 && h1 >= h2)
        rho = sig;
    double aWtd = a1Conv + (aMidConv - a1Conv) * rho;
    // PARITY dwflow.c:198: legacy uses the raw interpolated rWtd in pow(rWtd,
    // 1.33333) — no clamp. The DRY / aMid<=FUDGE branch already returned, and
    // r1_val/rMid > 0 for any wet section, so rWtd > 0 here (no div-by-zero).
    double rWtd = r1_val + (rMid - r1_val) * rho;

    // ---- Virtual-junction pair coupling (plan §3.2, mechanisms 3–4) ----
    // Chain-aware: this link may sit on TWO pairs (its node1's and its
    // node2's). Mechanism 3 — when coherent through-flow ENTERS this link
    // across its upstream (node1) interface, the junction-end upstream
    // weighting uses the neighbour link's mid-state as the upwind state
    // (rho keeps the per-link value; reversed flow stays central, matching
    // the per-link rho convention). Mechanism 4 (FULL mode) — each active
    // interface contributes its convective flux correction to BOTH adjacent
    // links; dq4j is direction-gated in vjPrepareIteration (zero when the
    // through-flow is incoherent).
    // Mechanism 2 (blanket σ_j override) is REMOVED: the SWASHES bump probes
    // showed it destabilizes frictionless chains (l1 76% alone vs 0.2% off);
    // EXTRAN's per-link Froude sigma already carries the damping policy.
    // Diagnostic toggles (SWMM_VJ_M3/M4=0 disables; default on).
    static const bool vj_m3 = [] {
        const char* s = std::getenv("SWMM_VJ_M3");
        return !(s && *s == '0');
    }();
    static const bool vj_m4 = [] {
        const char* s = std::getenv("SWMM_VJ_M4");
        return !(s && *s == '0');
    }();
    double vj_dq4 = 0.0;
    if (!vjunc_.empty()) {
        const int r1 = vj_pair_n1_[uj];
        const int r2 = vj_pair_n2_[uj];
        if (r1 >= 0) {
            const VJuncPair& p = vjunc_[static_cast<std::size_t>(r1)];
            if (p.active) {
                if (vj_m3 && p.dirn > 0 && static_cast<int>(uj) == p.dn_link && !is_closed_full &&
                    !isFull && qLast > 0.0) {
                    // p.a_up_mid is already a conveyance area (#144).
                    aWtd = p.a_up_mid + (aMidConv - p.a_up_mid) * rho;
                    rWtd = p.r_up_mid + (rMid - p.r_up_mid) * rho;
                }
                if (vj_m4)
                    vj_dq4 += p.dq4j;
            }
        }
        // NOTE (2026-08-14): each interface's dq4j spans midpoint-to-midpoint
        // (Λ = ½(L_a+L_b)) and is added HERE as well as at r1 above, so an
        // interior link picks up two of them on top of its own full-length
        // dq4. Attributing each interface to a single link instead was
        // measured and is far worse (l1 86-103 % vs 4-9 %), so the
        // duplication is not the primary defect — the sign inversion noted at
        // vjPrepareIteration is. See plans/VJ_MOMENTUM_SCOPE.md Phase 3.
        if (r2 >= 0) {
            const VJuncPair& p = vjunc_[static_cast<std::size_t>(r2)];
            if (p.active && vj_m4)
                vj_dq4 += p.dq4j;
        }
    }

    // Apply InertDamping override AFTER rho computation
    if (!is_closed_full) {
        if (inert_damping == 0)
            sig = 1.0; // NO_DAMPING
        else if (inert_damping == 2)
            sig = 0.0; // FULL_DAMPING
        // MANNING_CLOSED_FS: full damping when surcharged closed conduit
        if (!is_open_cat && isFull)
            sig = 0.0;
    }
    sigma_[uj] = sig;

    // Manning friction — rWtd > 0 (wet section; DRY branch already returned), so
    // r43 > 0 always. The legacy (dwflow.c:211) applies this unconditionally on
    // the raw rWtd; the damping from large dq1 (small rWtd) is correct physics.
    // PARITY: legacy uses the truncated literal exponent pow(rWtd, 1.33333),
    // NOT the exact 4/3. The two differ by ~3.3e-6 in the exponent, which is a
    // ~2e-6..1e-5 relative error in r^exp (largest for nearly-dry conduits with
    // small rWtd) — the dominant timestep-by-timestep divergence from legacy.
    // Match the legacy literal exactly (dwflow.c:211) for bit-level parity.
    //
    // §6 fast-mode (opt-in, NOT bit-exact): std::pow(x,1.33333) via
    // exp(1.33333*log(x)) is the single hottest transcendental in DW routing
    // (~10% of compute in profiling). fastmath::pow4_3(x)=x*cbrt(x) computes the
    // exact 4/3 power with a ~10-15 cycle cbrt instead of ~60-80 cycle pow. It
    // differs from legacy by the exponent truncation (~1e-5 rel) — within the
    // fast-mode tolerance gate. Default OFF keeps the legacy std::pow.
#ifdef SWMM_FAST_MANNING_POW
    double r43 = fastmath::pow4_3(rWtd);
#else
    // EXACT legacy literal (dwflow.c:211): 1.33333, six digits — NOT
    // 1.33333333333 and NOT 4.0/3.0. The exponent value itself is part of
    // the parity contract; a longer literal shifts r^exp by ~1e-9 relative
    // and seeds macroscopic divergence within a few routing steps.
    double r43 = std::pow(rWtd, 1.33333);
#endif
    double dq1 = dt * tile_rough_factor_[uci] / r43 * absv;

    // Head gradient. PARITY dwflow.c:214: divide by length directly
    // (x/L != x*(1/L) in IEEE-754); dt_g == dt*GRAVITY matches legacy grouping.
    double dq2 = dt_g * aWtd * (h2 - h1) / length;

    // Unsteady + convective acceleration (skip if sig==0)
    // #144: area_old_ is a copy of the slot-inclusive area_mid_ taken at the
    // start of the step, so it must be clamped alongside aMid — otherwise the
    // dq3 difference mixes a conveyance area with a slot area and manufactures
    // a spurious inertial impulse on any step that crosses the crown.
    double aOld = std::max(conveyArea(area_old_[uj], aFull), FUDGE);
    double dq3 = 0.0, dq4 = 0.0;
    if (sig > 0.0) {
        dq3 = 2.0 * v * (aMidConv - aOld) * sig;
        if (length > 0.0)
            dq4 = dt * v * v * (a2Conv - a1Conv) / length * sig; // PARITY dwflow.c:222
        // Cross-junction convective correction for virtual-junction pairs
        // (0 unless VIRTUAL_JUNCTION_MOMENTUM FULL and the pair is active);
        // gated on sig so the inertial-damping overrides silence it too.
        dq4 += vj_dq4;
    }

    // Local losses
    double dq5 = 0.0;
    if (tile_has_losses_[uci]) {
        double absq = std::fabs(qLast);
        double losses = 0.0;
        // #144: local losses are velocity heads — conveyance areas.
        if (a1Conv > FUDGE)
            losses += tile_loss_inlet_[uci] * (absq / a1Conv);
        if (a2Conv > FUDGE)
            losses += tile_loss_outlet_[uci] * (absq / a2Conv);
        if (aMidConv > FUDGE)
            losses += tile_loss_avg_[uci] * (absq / aMidConv);
        dq5 = losses / 2.0 / length * dt; // PARITY dwflow.c:229
    }

    // Evaporation/seepage. Length divisor uses RAW length (matching legacy
    // `dwflow.c:233`: `dq6 = ... / link_getLength(j)`, where
    // `link_getLength` returns `Conduit[k].length` (raw, not modLength).
    double dq6 = 0.0;
    {
        double conduit_length = tile_links_length_[uci];
        const auto ucr6 = static_cast<std::size_t>(tile_crow_[uci]);
        double loss_rate = CD.evap_loss_rate[ucr6] + CD.seep_loss_rate[ucr6];
        if (loss_rate > 0.0 && conduit_length > 0.0)
            dq6 = loss_rate * 2.5 * dt * v / conduit_length;
    }

    // Flow update
    double qOld = links.old_flow[uj] / barrels_d;
    double denom = 1.0 + dq1 + dq5;

    // Unsteady friction (issue #156 Phase 3). S_fu = (k3/g)(∂V/∂t +
    // c·sgn(V)|∂V/∂x|), Pinto et al. (2025). The local-acceleration half is
    // folded into the SAME denominator the dqdh Jacobian is built from
    // (q·(denom + k3) = ... + k3·aWtd·vOld), so the surcharge node iteration
    // stays consistent by construction; the convective half is explicit from
    // the end-velocity difference (same |Q| through both ends, conveyance
    // areas), clamped to half the incoming momentum. Celerity is
    // regime-consistent through width_mid_: the slot width when surcharged
    // under SLOT/DYNAMIC_SLOT (acoustic), the free-surface width otherwise,
    // and the near-crown width under EXTRAN (plan §3.2 O-1 default). The
    // 0.01 ft/s dead-band mirrors kernels::ufUpdate (added-inertia noise
    // amplification, measured on the FV side). When inactive, the original
    // expression is evaluated verbatim so the default path stays bit-exact.
    bool uf_applied = false;
    double uf_num = 0.0;
    if (unsteady_friction != 0 && uf_k3 > 0.0) {
        constexpr double kUfVelFloor = 0.01; // ft/s, mirrors FvKernels
        const double vOld = (aOld > FUDGE) ? qOld / aOld : 0.0;
        if (std::fabs(vOld) >= kUfVelFloor || absv >= kUfVelFloor) {
            const double wMid = width_mid_[uj];
            const double c_wave =
                (wMid > FUDGE && aMid > FUDGE) ? std::sqrt(GRAVITY * aMid / wMid) : 0.0;
            // ∂V/∂x: cross-link stencil first (a full link has equal end
            // areas, so the within-link estimator is structurally zero in
            // exactly the pressurized cases UF exists for — measured
            // anti-damping without this). Ordered in-place neighbor
            // velocities, sign-mapped into this link's frame; falls back to
            // the within-link end-velocity difference when no simple
            // degree-2 conduit neighbor exists on either side.
            double dv_dx = 0.0;
            {
                auto nb_vel = [&](int nbj, int8_t sg) -> double {
                    const auto unb = static_cast<std::size_t>(nbj);
                    const auto uci_nb = static_cast<std::size_t>(tile_uj_to_ci_[unb]);
                    const double a_nb =
                        std::max(conveyArea(area_mid_[unb], tile_a_full_[uci_nb]), FUDGE);
                    return static_cast<double>(sg) * (links.flow[unb] / tile_barrels_d_[uci_nb]) /
                           a_nb;
                };
                double vL = v, vR = v, dsum = 0.0;
                if (uf_nb_up_[uj] >= 0) {
                    const auto uci_nb = static_cast<std::size_t>(
                        tile_uj_to_ci_[static_cast<std::size_t>(uf_nb_up_[uj])]);
                    vL = nb_vel(uf_nb_up_[uj], uf_sg_up_[uj]);
                    dsum += 0.5 * (length + tile_length_[uci_nb]);
                }
                if (uf_nb_dn_[uj] >= 0) {
                    const auto uci_nb = static_cast<std::size_t>(
                        tile_uj_to_ci_[static_cast<std::size_t>(uf_nb_dn_[uj])]);
                    vR = nb_vel(uf_nb_dn_[uj], uf_sg_dn_[uj]);
                    dsum += 0.5 * (length + tile_length_[uci_nb]);
                }
                if (dsum > 0.0) {
                    dv_dx = std::fabs(vR - vL) / dsum;
                } else if (length > 0.0) {
                    const double absq = std::fabs(qLast);
                    const double v1e = (a1Conv > FUDGE) ? absq / a1Conv : 0.0;
                    const double v2e = (a2Conv > FUDGE) ? absq / a2Conv : 0.0;
                    dv_dx = std::fabs(v2e - v1e) / length;
                }
            }
            const double sgn = (v > 0.0) ? 1.0 : ((v < 0.0) ? -1.0 : 0.0);
            double dq_grad = dt * uf_k3 * aWtd * c_wave * sgn * dv_dx;
            const double cap = 0.5 * std::fabs(qOld);
            if (std::fabs(dq_grad) > cap)
                dq_grad = (dq_grad > 0.0) ? cap : -cap;
            denom += uf_k3;
            uf_num = uf_k3 * aWtd * vOld - dq_grad;
            uf_applied = true;
        }
    }
    double q = uf_applied ? (qOld - dq2 + dq3 + dq4 + dq6 + uf_num) / denom
                          : (qOld - dq2 + dq3 + dq4 + dq6) / denom;
    // PARITY dwflow.c:240: legacy groups ((1/denom)*GRAVITY)*dt and divides by
    // length directly (NOT dt_g=dt*GRAVITY). dqdh feeds the surcharge node-depth
    // Jacobian (sumdqdh denominator), so the grouping/divide must match exactly.
    dqdh_[uj] = 1.0 / denom * GRAVITY * dt * aWtd / length * barrels_d;

    traceLinkTerms(ctx, uj, qLast, v, sig, rho, aWtd, rWtd, dq1, dq2, dq3, dq4, dq5, dq6, qOld, q,
                   aMidConv);

    // Shared post-processing
    applyFlowLimits(ctx, dt, step, uj, q, qLast, barrels_d, isFull);
}

// A3 parity term tracing for one link (SWMM_TRACE_LINK=<index>, first 64
// invocations; format-matched to the legacy trace in dwflow.c). Shared by
// the Manning and force-main kernels.
void DWSolver::traceLinkTerms(const SimulationContext& ctx, std::size_t uj, double qLast, double v,
                              double sig, double rho, double aWtd, double rWtd, double dq1,
                              double dq2, double dq3, double dq4, double dq5, double dq6,
                              double qOld, double q, double aMidConv) {
    const auto& links = ctx.links;
    {
        static FILE* lf = nullptr;
        static long lf_target = -2;
        static long lf_skip = 0;
        static long lf_step = 0;
        static int lf_count = 0;
        static int lf_rows = 0;
        // C++ static initialization synchronizes this configuration across
        // workers, including the ordinary trace-disabled path.
        static const bool trace_initialized = [] {
            const char* p = std::getenv("SWMM_TRACE_LINK");
            const char* tr = openswmm::io::trace_env("SWMM_TRACE_RSTEP");
            const char* sk = std::getenv("SWMM_TRACE_SKIP");
            const char* ls = std::getenv("SWMM_TRACE_LSTEP");
            lf_target = -1;
            if (sk && *sk)
                lf_skip = std::atol(sk);
            if (ls && *ls)
                lf_step = std::atol(ls);
            if (p && *p && tr && *tr) {
                char fname[512];
                lf_target = std::atol(p);
                std::snprintf(fname, sizeof(fname), "%s.link%ld", tr, lf_target);
                lf = openswmm::io::fopen_write(fname, "w");
                if (lf)
                    std::fprintf(
                        lf,
                        "n,qLast,v,sigma,rho,aWtd,rWtd,dq1,dq2,dq3,dq4,dq5,dq6,qOld,q,sa1,sa2,fc,y1,yMid,a1,aMid,r1,rMid,aMidConv,dqdh,h1,h2,n1,n2,yn1,yn2\n");
            }
            return true;
        }();
        (void)trace_initialized;
        // Only the selected conduit's worker may inspect/mutate the stream.
        if (static_cast<long>(uj) == lf_target && lf) {
            ++lf_count;
            // SWMM_TRACE_LSTEP=N: capture while computing routing step >= N
            // (the RSTEP serial increments at the END of each step, so during
            // step N the serial still reads N-1). Otherwise use the
            // invocation-count window (SWMM_TRACE_SKIP).
            const bool in_window =
                lf_step > 0 ? (openswmm::g_trace_rstep_sn + 1 >= lf_step) : (lf_count > lf_skip);
            if (in_window && lf_rows < 128) {
                ++lf_rows;
                std::fprintf(
                    lf,
                    "%d,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%d,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%d,%d,%a,%a\n",
                    lf_count, qLast, v, sig, rho, aWtd, rWtd, dq1, dq2, dq3, dq4, dq5, dq6, qOld, q,
                    surf_area1_[uj], surf_area2_[uj], static_cast<int>(links.flow_class[uj]),
                    depth1_[uj], depth_mid_[uj], area1_[uj], area_mid_[uj], hrad1_[uj],
                    hrad_mid_[uj], aMidConv, dqdh_[uj], h1_[uj], h2_[uj], links.node1[uj],
                    links.node2[uj], ctx.nodes.depth[static_cast<std::size_t>(links.node1[uj])],
                    ctx.nodes.depth[static_cast<std::size_t>(links.node2[uj])]);
                if (lf_rows >= 128) {
                    std::fclose(lf);
                    lf = nullptr;
                }
            }
        }
    }
}

// ============================================================================
// processForceMainLink -- per-element kernel for FORCE_MAIN_HW/FORCE_MAIN_DW
// ============================================================================

void DWSolver::processForceMainLink(SimulationContext& ctx, double dt, int step, std::size_t uj,
                                    MomentumCategory cat) {
    auto& links = ctx.links;
    const auto& CD = ctx.link_subtypes.conduits; // Phase 6 Stage B: per-step evap/seep
    const double dt_g = dt_gravity_;
    const bool is_dw = (cat == MomentumCategory::FORCE_MAIN_DW);

    // Phase A extension: read invariants from the conduit-dense tile.
    auto uci = static_cast<std::size_t>(tile_uj_to_ci_[uj]);
    double barrels_d = tile_barrels_d_[uci];
    double aMid = area_mid_[uj];
    double rMid = hrad_mid_[uj];
    double qLast = q1_[uj]; // legacy Conduit.q1 (per barrel)

    // Conveyance areas — Preissmann slot excluded (issue #144). A force main
    // is full for the whole simulation, so under SLOT the slot is always
    // active here; this is the systematically affected case.
    const double aFull = tile_a_full_[uci];
    const double a1Conv = conveyArea(area1_[uj], aFull);
    const double a2Conv = conveyArea(area2_[uj], aFull);
    const double aMidConv = conveyArea(aMid, aFull);

    // Force main is always full (that's the classification condition)
    bool isFull = true;

    // Velocity (clamped)
    double v = qLast / aMidConv;
    double absv = std::fabs(v);
    if (absv > MAX_VELOCITY) {
        v = (v > 0.0) ? MAX_VELOCITY : -MAX_VELOCITY;
        absv = MAX_VELOCITY;
    }
    velocity_[uj] = v;

    // Force main when full: fr=0, sig=0 (no inertial terms)
    froude_[uj] = 0.0;
    sigma_[uj] = 0.0;

    // Head values
    double h1 = h1_[uj];
    double h2 = h2_[uj];

    // No upstream weighting when full (rho=1). The a1Conv +/- form is kept
    // rather than collapsing to aMidConv: the two differ in the last ULP.
    double aWtd = a1Conv + (aMidConv - a1Conv); // = aMidConv
    double rWtd = std::max(rMid, FUDGE);
    (void)rWtd; // reserved for future friction variants

    // Force main friction — legacy dwflow.c:236-237 via forcmain.c
    // getFricSlope, using the PRECOMPUTED sBot rough factor
    // (link.c:1127-1131: gravity and the artificial-lengthening
    // compensation lf^0.54 are baked in; PostParseResolver stores it in
    // xsect_s_bot). The kernel previously recomputed a textbook Sf from
    // the raw coefficient (velocity exponent 1/0.54 vs legacy's literal
    // 1.852, R exponent 0.63/0.54 vs 1.1667, no lengthFactor) — a
    // systematic ~1e-4 relative friction bias that flips knife-edge
    // surcharge onsets (PS4D on 800-node-sewer at t = 4.55 h).
    const double sbot = tile_fm_sbot_[uci];
    double dq1;
    // PARITY dwflow.c:237: dq1 = dt * forcemain_getFricSlope(...) — the
    // slope expression is evaluated FIRST and multiplied by dt LAST.
    // Regrouping (dt*sbot)*... rounds differently by 1 ULP, and dq1 feeds
    // the link dqdh scattered into the node sumdqdh surcharge denominator,
    // where a single ULP flips the PS4D knife-edge onset (800-node-sewer).
    if (is_dw) {
        // forcmain.c:108-112: re = 4·R·|v|/VISCOS; f from Colebrook;
        // Sf-term = f · sBot · |v| / R  (sBot = 1/(8·lengthFactor)).
        const double re = 4.0 * rMid * absv / forcemain::VISCOS;
        const double f = forcemain::getFricFactor(tile_fm_rbot_[uci], rMid, re);
        dq1 = dt * (f * sbot * absv / rMid);
    } else {
        // forcmain.c:105-106: Sf-term = sBot · |v|^0.852 / R^1.1667.
        dq1 = dt * (sbot * std::pow(absv, 0.852) / std::pow(rMid, 1.1667));
    }

    // Head gradient — PARITY dwflow.c:242: divide by length directly, like
    // the Manning kernel; x*inv_len rounds differently by 1 ULP, and on a
    // pressurized force main that ULP reaches dqdh and the node sumdqdh
    // surcharge denominator (PS4D on 800-node-sewer).
    const double fm_length = tile_length_[uci];
    double dq2 = dt_g * aWtd * (h2 - h1) / fm_length;

    // sig=0: no unsteady/convective terms (dq3=dq4=0)

    // Local losses
    double dq5 = 0.0;
    if (has_losses_[uj]) {
        double absq = std::fabs(qLast);
        double losses = 0.0;
        // #144: local losses are velocity heads — conveyance areas.
        if (a1Conv > FUDGE)
            losses += tile_loss_inlet_[uci] * (absq / a1Conv);
        if (a2Conv > FUDGE)
            losses += tile_loss_outlet_[uci] * (absq / a2Conv);
        if (aMidConv > FUDGE)
            losses += tile_loss_avg_[uci] * (absq / aMidConv);
        dq5 = losses / 2.0 / fm_length * dt; // PARITY dwflow.c:229
    }

    // Evaporation/seepage. Length divisor uses RAW length (matching legacy
    // `dwflow.c:233`: `dq6 = ... / link_getLength(j)`, where
    // `link_getLength` returns `Conduit[k].length` (raw, not modLength).
    double dq6 = 0.0;
    {
        double conduit_length = tile_links_length_[uci];
        const auto ucr6 = static_cast<std::size_t>(tile_crow_[uci]);
        double loss_rate = CD.evap_loss_rate[ucr6] + CD.seep_loss_rate[ucr6];
        if (loss_rate > 0.0 && conduit_length > 0.0)
            dq6 = loss_rate * 2.5 * dt * v / conduit_length;
    }

    // Flow update
    double qOld = links.old_flow[uj] / barrels_d;
    double denom = 1.0 + dq1 + dq5;

    // Unsteady friction (issue #156 Phase 3), force-main arm: full pipe, so
    // the end areas are equal and the convective |∂V/∂x| term vanishes within
    // the link — only the local-acceleration fold applies (vOld from the
    // constant full-flow area). Same dead-band as the Manning arm; the
    // default path evaluates the original expression verbatim.
    bool uf_applied = false;
    if (unsteady_friction != 0 && uf_k3 > 0.0) {
        constexpr double kUfVelFloor = 0.01; // ft/s, mirrors FvKernels
        const double vOld = (aWtd > FUDGE) ? qOld / aWtd : 0.0;
        if (std::fabs(vOld) >= kUfVelFloor || std::fabs(v) >= kUfVelFloor) {
            denom += uf_k3;
            uf_applied = true;
        }
    }
    // k3·aWtd·vOld with vOld = qOld/aWtd collapses to k3·qOld exactly.
    double q = uf_applied ? (qOld - dq2 + dq6 + uf_k3 * qOld) / denom : (qOld - dq2 + dq6) / denom;
    // PARITY dwflow.c:240 (same grouping as the Manning kernel):
    // ((1/denom)*GRAVITY)*dt, divide by length — NOT dt_g / inv_len.
    dqdh_[uj] = 1.0 / denom * GRAVITY * dt * aWtd / fm_length * barrels_d;

    // The same A3 term trace as the Manning kernel (SWMM_TRACE_LINK), so a
    // traced force main is not silent.
    traceLinkTerms(ctx, uj, qLast, v, 0.0, 1.0, aWtd, rWtd, dq1, dq2, 0.0, 0.0, dq5, dq6, qOld, q,
                   aMidConv);

    // Shared post-processing
    applyFlowLimits(ctx, dt, step, uj, q, qLast, barrels_d, isFull);
}

// ============================================================================
// updateNodeFlows -- serial all-links scatter (matching legacy)
// Only used on the no-callback path (tests / standalone execute); the
// production path uses gatherConduitNodeFlows + the callback's own scatter.
// ============================================================================

void DWSolver::updateNodeFlows(SimulationContext& ctx) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;

    for (int j = 0; j < n_links_; ++j) {
        auto uj = static_cast<std::size_t>(j);

        const double accepted = boundSurfaceOutfallFlow(ctx, j, new_flow_[uj]);
        if (accepted != new_flow_[uj]) {
            new_flow_[uj] = accepted;
            dqdh_[uj] = ctx.links.dqdh[uj] = 0;
        }
        // Apply computed flow
        links.flow[uj] = new_flow_[uj];

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        auto un1 = static_cast<std::size_t>(n1);
        auto un2 = static_cast<std::size_t>(n2);

        double q = new_flow_[uj];

        // Update total inflow & outflow at upstream/downstream nodes
        // (matching legacy dynwave.c::updateNodeFlows)
        if (q >= 0.0) {
            nodes.outflow[un1] += q;
            nodes.inflow[un2] += q;
        } else {
            nodes.inflow[un1] -= q;
            nodes.outflow[un2] -= q;
        }

        // Accumulate dQ/dH for node depth solver
        xnode_.sumdqdh[un1] += dqdh_[uj];
        xnode_.sumdqdh[un2] += dqdh_[uj];

        // Under EXPLICIT SLOT / DYNAMIC_SLOT / TPA surcharge, track dt-scaled conduit
        // dqdh separately from dt-independent regulator / pump / culvert dqdh.
        if (tracksPressureStep()) {
            const double abs_dqdh = std::fabs(dqdh_[uj]);
            const int ci_dq = tile_uj_to_ci_[uj];
            if (ci_dq >= 0 && ctx.link_subtypes.conduits.inlet_control[static_cast<std::size_t>(
                                  tile_crow_[static_cast<std::size_t>(ci_dq)])] == 0) {
                xnode_.sumdqdh_cond[un1] += abs_dqdh;
                xnode_.sumdqdh_cond[un2] += abs_dqdh;
            } else {
                const int pr_t4 = ctx.link_subtypes.pump_row(j);
                const bool is_type4_pump =
                    (links.type[uj] == LinkType::PUMP && pr_t4 >= 0 &&
                     ctx.link_subtypes.pumps.curve_type[static_cast<std::size_t>(pr_t4)] == 4);
                xnode_.sumdqdh_reg[un1] += abs_dqdh;
                if (!is_type4_pump)
                    xnode_.sumdqdh_reg[un2] += abs_dqdh;
            }
        }

        // Legacy updateNodeFlows (dynwave.c:562-563) adds conduit
        // surfArea1/2 to BOTH end nodes unconditionally. The STORAGE
        // carve-out only applies to non-conduit links — legacy's
        // findNonConduitSurfArea (dynwave.c:507-510) zeroes surfArea1/2
        // for orifices/weirs at STORAGE ends, and in the refactored
        // engine that skip is already enforced by StructureSolver's
        // scatter (HydStructures.cpp). For conduits (this path),
        // matching legacy means no STORAGE skip.
        double sa1 = surf_area1_[uj];
        double sa2 = surf_area2_[uj];

        // Add conduit evap/seepage loss to node outflows (matching legacy lines 542-558)
        if (links.type[uj] == LinkType::CONDUIT) {
            const auto uci_l = static_cast<std::size_t>(tile_uj_to_ci_[uj]);
            const auto ucr_l = static_cast<std::size_t>(tile_crow_[uci_l]);
            double conduit_loss = (ctx.link_subtypes.conduits.evap_loss_rate[ucr_l] +
                                   ctx.link_subtypes.conduits.seep_loss_rate[ucr_l]) *
                                  tile_barrels_d_[uci_l];
            // G-X4: a net-GAINING conduit arrives here as a negative loss.
            // It is an INFLOW to the end nodes — booked on `inflow`, not as
            // a negative `outflow`, because the depth solver takes
            // inflow − outflow (identical either way) while flooding and the
            // node statistics read the two separately, and aquifer water
            // entering a pipe is an inflow in both.
            if (conduit_loss < 0.0) {
                double gain = -conduit_loss;
                if (nodes.type[un1] != NodeType::OUTFALL && nodes.type[un2] != NodeType::OUTFALL)
                    gain /= 2.0;
                if (nodes.type[un1] != NodeType::OUTFALL)
                    nodes.inflow[un1] += gain;
                if (nodes.type[un2] != NodeType::OUTFALL)
                    nodes.inflow[un2] += gain;
            } else if (conduit_loss > 0.0) {
                // Split loss between nodes unless one is an outfall
                if (nodes.type[un1] != NodeType::OUTFALL && nodes.type[un2] != NodeType::OUTFALL)
                    conduit_loss /= 2.0;
                if (nodes.type[un1] != NodeType::OUTFALL)
                    nodes.outflow[un1] += conduit_loss;
                if (nodes.type[un2] != NodeType::OUTFALL)
                    nodes.outflow[un2] += conduit_loss;
            }
        }

        // Accumulate link surface area contributions to nodes
        // (matching legacy dynwave.c updateNodeFlows: surfArea * barrels).
        // Virtual junctions accumulate their natural half-link areas too —
        // the area is the continuity linearization, not bookkept storage
        // (their committed volume is identically zero); what they skip is
        // the artificial MIN_SURFAREA floor in setNodeDepth.
        const int ci_b = tile_uj_to_ci_[uj];
        int barrels =
            (ci_b >= 0) ? static_cast<int>(tile_barrels_d_[static_cast<std::size_t>(ci_b)]) : 1;
        double b = static_cast<double>(barrels);
        xnode_.new_surf_area[un1] += sa1 * b;
        xnode_.new_surf_area[un2] += sa2 * b;
    }
}

// ============================================================================
// gatherConduitNodeFlows -- parallel node-centric conduit scatter
//
// Replaces the serial conduits-only updateNodeFlows pass with a team
// `omp for` over NODES: each node accumulates its incident conduits'
// contributions in ascending link-index order (see buildConduitNodeCSR for
// the bit-exactness proof). Each node is owned by exactly one thread, and
// the per-entry operation order below — (1) flow, (2) dQ/dH, (3) evap/seep
// loss, (4) surface area — is the per-node projection of the serial
// per-link scatter's accumulator updates.
//
// links.flow commit is fused into momentumKernels (own-element write); this
// gather reads new_flow_ directly.
// ============================================================================

void DWSolver::gatherConduitNodeFlows(SimulationContext& ctx) {
    auto& nodes = ctx.nodes;
    const auto& CD = ctx.link_subtypes.conduits;
    const bool track_slot = tracksPressureStep();
    const bool do_losses = gather_losses_; // set once per step in execute()

#pragma omp for schedule(static)
    for (int n = 0; n < n_nodes_; ++n) {
        const auto un = static_cast<std::size_t>(n);
        const int b0 = csr_row_[un];
        const int b1 = csr_row_[un + 1];
        if (b0 == b1)
            continue; // no incident conduits — untouched, like serial

        const bool self_outfall = (node_tile_[un].is_outfall != 0);
        double inflow = nodes.inflow[un];
        double outflow = nodes.outflow[un];
        double sumdqdh = xnode_.sumdqdh[un];
        double sumdqdh_cond = track_slot ? xnode_.sumdqdh_cond[un] : 0.0;
        double sumdqdh_reg = track_slot ? xnode_.sumdqdh_reg[un] : 0.0;
        double surf = xnode_.new_surf_area[un];

        for (int k = b0; k < b1; ++k) {
            const auto uk = static_cast<std::size_t>(k);
            const auto uj = static_cast<std::size_t>(csr_link_[uk]);
            const bool at_n2 = (csr_is_n2_[uk] != 0);
            // The link's conduit row and barrel count, copied beside the entry
            // at init (tile_crow_ / tile_barrels_d_ of its tile slot).
            const auto ucr_g = static_cast<std::size_t>(csr_crow_[uk]);
            const double barrels_d = csr_barrels_d_[uk];

            // (1) Total inflow & outflow contribution (legacy sign rule).
            const double q = new_flow_[uj];
            if (q >= 0.0) {
                if (at_n2)
                    inflow += q;
                else
                    outflow += q;
            } else {
                if (at_n2)
                    outflow -= q;
                else
                    inflow -= q;
            }

            // (2) dQ/dH — conduits add to both end nodes unconditionally.
            // Under EXPLICIT SLOT / DYNAMIC_SLOT / TPA surcharge, track dt-scaled conduit dqdh
            // separately from dt-independent inlet-controlled culvert dqdh.
            const double dqdh_val = dqdh_[uj];
            sumdqdh += dqdh_val;
            if (track_slot) {
                const double abs_dqdh = std::fabs(dqdh_val);
                if (CD.inlet_control[ucr_g] == 0)
                    sumdqdh_cond += abs_dqdh;
                else
                    sumdqdh_reg += abs_dqdh;
            }

            // (3) Conduit evap/seep loss to node outflow (legacy dynwave.c
            // 542-558): halved when neither end is an outfall; outfall ends
            // receive no share. Recomputing the halved value per node is
            // bit-identical to the serial once-per-link computation.
            // Skipped for the step when every stored rate is zero (do_losses):
            // the loss is then zero and neither branch below would run.
            if (do_losses) {
                double conduit_loss =
                    (CD.evap_loss_rate[ucr_g] + CD.seep_loss_rate[ucr_g]) * barrels_d;
                if (conduit_loss < 0.0) { // G-X4: gaining
                    double gain = -conduit_loss;
                    if (!self_outfall && !csr_other_outfall_[uk])
                        gain /= 2.0;
                    if (!self_outfall)
                        inflow += gain;
                } else if (conduit_loss > 0.0) {
                    if (!self_outfall && !csr_other_outfall_[uk])
                        conduit_loss /= 2.0;
                    if (!self_outfall)
                        outflow += conduit_loss;
                }
            }

            // (4) Surface-area contribution (surfArea * barrels), keeping
            // the serial path's int-cast round-trip of the barrel count.
            const int barrels = static_cast<int>(barrels_d);
            surf += (at_n2 ? surf_area2_[uj] : surf_area1_[uj]) * static_cast<double>(barrels);
        }

        nodes.inflow[un] = inflow;
        nodes.outflow[un] = outflow;
        xnode_.sumdqdh[un] = sumdqdh;
        if (track_slot) {
            xnode_.sumdqdh_cond[un] = sumdqdh_cond;
            xnode_.sumdqdh_reg[un] = sumdqdh_reg;
        }
        xnode_.new_surf_area[un] = surf;
    }
}

// Limit losses after all conduit and structure flows have been gathered.
// The FUDGE depth is a numerical wetting floor, not water that may be removed
// again every step. Budget all incident losses together, and use the more
// restrictive end's factor so neither end is charged unavailable water.
void DWSolver::limitConduitLosses(SimulationContext& ctx, double dt) {
    auto& nodes = ctx.nodes;
    auto& CD = ctx.link_subtypes.conduits;
    auto adjustable = [&](int j, int r) {
        // A host-prescribed exchange is authoritative (applySeepageForcing).
        const auto& modes = ctx.forcing.link_seepage_mode;
        return (static_cast<std::size_t>(j) >= modes.size() ||
                (modes[j] != ForcingMode::OVERRIDE && modes[j] != ForcingMode::ADD)) &&
               CD.evap_loss_rate[r] + CD.seep_loss_rate[r] > 0.0;
    };
    std::fill(xnode_.conduit_loss.begin(), xnode_.conduit_loss.end(), 0.0);
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const int j = tile_uj_[ci], r = tile_crow_[ci];
        if (!adjustable(j, r))
            continue;
        const int n1 = tile_n1_[ci], n2 = tile_n2_[ci];
        const double rate = (CD.evap_loss_rate[r] + CD.seep_loss_rate[r]) * tile_barrels_d_[ci];
        const double share = (!node_tile_[n1].is_outfall && !node_tile_[n2].is_outfall) ? 0.5 : 1.0;
        if (!node_tile_[n1].is_outfall)
            xnode_.conduit_loss[n1] += share * rate;
        if (!node_tile_[n2].is_outfall)
            xnode_.conduit_loss[n2] += share * rate;
    }
    for (int i = 0; i < n_nodes_; ++i) {
        xnode_.loss_factor[i] = 1.0;
        const double rate = xnode_.conduit_loss[i];
        if (rate <= 0.0 || node_tile_[i].is_outfall)
            continue;
        const double area = nodes.storage_area[i] > 0.0
                                ? xnode_.new_surf_area[i]
                                : std::max(xnode_.new_surf_area[i], min_surf_area_);
        double storage_rate = std::max(0.0, nodes.old_depth[i] - FUDGE) * area / dt;
        if (nodes.storage_area[i] > 0.0) {
            double volume = nodes.old_volume[i];
            for (int k = csr_row_[i]; k < csr_row_[i + 1]; ++k) {
                const int link = csr_link_[k];
                if (ctx.links.type[link] != LinkType::CONDUIT ||
                    ctx.links.xsect_shape[link] == XsectShape::DUMMY)
                    continue;
                volume -= chamberPipeVolumeChange(ctx, i, link, area1_[link], area2_[link],
                                                  aa_y_prev_.data());
            }
            storage_rate = volume / dt;
        }
        const double net = nodes.inflow[i] - nodes.outflow[i] + rate;
        const double available =
            std::min(net + storage_rate, net + nodes.old_net_inflow[i] + 2.0 * storage_rate);
        xnode_.loss_factor[i] = std::min(1.0, std::max(0.0, available / rate));
    }
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const int j = tile_uj_[ci], r = tile_crow_[ci];
        if (!adjustable(j, r))
            continue;
        const int n1 = tile_n1_[ci], n2 = tile_n2_[ci];
        const double factor = std::min(xnode_.loss_factor[n1], xnode_.loss_factor[n2]);
        if (factor >= 1.0)
            continue;
        const double rate = CD.evap_loss_rate[r] + CD.seep_loss_rate[r];
        // Preserve a signed aquifer gain while reducing only losing terms.
        const double positive = CD.evap_loss_rate[r] + std::max(0.0, CD.seep_loss_rate[r]);
        const double scale =
            CD.seep_loss_rate[r] >= 0.0 ? factor : (positive - rate * (1.0 - factor)) / positive;
        CD.evap_loss_rate[r] *= scale;
        if (CD.seep_loss_rate[r] > 0.0)
            CD.seep_loss_rate[r] *= scale;
        const double reduction = (rate * tile_barrels_d_[ci]) * (1.0 - factor);
        const double share = (!node_tile_[n1].is_outfall && !node_tile_[n2].is_outfall) ? 0.5 : 1.0;
        if (!node_tile_[n1].is_outfall)
            nodes.outflow[n1] -= share * reduction;
        if (!node_tile_[n2].is_outfall)
            nodes.outflow[n2] -= share * reduction;
    }
}
// ============================================================================
// computeAASkipFlags -- identify nodes where Anderson acceleration is invalid
// ============================================================================
//
// AA assumes the fixed-point operator G is the same at iterations k-1 and k.
// These situations violate that assumption and must mark the affected nodes:
//   EXTRAN surcharge: discontinuous dQ/dH at crown → skip surcharged nodes
//   DYNAMIC_SLOT:     per-iterate geometry rewrite → skip nodes with active DPS
//   SLOT:             C⁰ kink near y/yFull ≈ 0.985 → skip nodes near cutoff
//   Weir / orifice:   flow equation switches at structure crown
//   Pump:             on/off is discrete, always non-smooth at end nodes
//
// Flags are scatter-computed: walk conduits / non-conduits once, set skip
// on end-nodes. A residual-magnitude gate in updateNodeDepths provides an
// additional per-iteration safety net for edge cases not enumerated here.

void DWSolver::computeAASkipFlags(const SimulationContext& ctx) {
    if (!anderson_accel)
        return;

    const auto& links = ctx.links;
    std::fill(aa_skip_.begin(), aa_skip_.end(), uint8_t(0));

    // EXTRAN surcharged-node skip: required ONLY under the EXPLICIT two-branch
    // continuity formulation, where setNodeDepth switches to the dQ/dH surcharge
    // branch at the crown — a branch-discontinuous operator that violates AA's
    // smooth-G assumption. Under SEMI_IMPLICIT the unified Crank-Nicolson update
    // (dy = dV / (A + 0.5*dt*sumdqdh)) is C1-smooth through the free-surface ⟷
    // surcharge transition, so plain surcharged junctions are AA-eligible. The
    // genuinely-discrete cases (pumps, weir/orifice at crown, active DPS slot,
    // static-slot kink) are non-smooth in the link-level sumdqdh inputs — not in
    // the node-continuity branch — so the dedicated walks below still skip them
    // in BOTH continuity modes.
    //
    // is_surcharged still holds the PREVIOUS evaluation's branch here (set
    // inside setNodeDepth from its input depth); updateNodeDepthsTeam skips the
    // node as well when the current evaluation takes the surcharge branch.
    if ((surcharge_method == SurchargeMethod::EXTRAN || surcharge_method == SurchargeMethod::TPA) &&
        node_continuity == NodeContinuity::EXPLICIT) {
        for (int i = 0; i < n_nodes_; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (xnode_.is_surcharged[ui])
                aa_skip_[ui] = 1;
        }
    }

    // TPA (issue #156, plan §B3): skip AA at both end nodes of any conduit
    // whose latch CHANGED this step — a discrete operator switch, the same
    // reasoning as the static-slot kink walk. Steady latched or steady free
    // conduits remain AA-eligible.
    if (surcharge_method == SurchargeMethod::TPA) {
        for (int ci = 0; ci < n_conduits_; ++ci) {
            const auto uci = static_cast<std::size_t>(ci);
            if (!tpa_latch_changed_[uci])
                continue;
            const auto uj = static_cast<std::size_t>(conduit_idx_[uci]);
            const int n1 = links.node1[uj];
            const int n2 = links.node2[uj];
            if (n1 >= 0)
                aa_skip_[static_cast<std::size_t>(n1)] = 1;
            if (n2 >= 0)
                aa_skip_[static_cast<std::size_t>(n2)] = 1;
        }
    }

    // DYNAMIC_SLOT: skip AA for nodes incident to a conduit with active slot area (the current
    // iterate's; it equals the committed area until the step's first geometry pass)
    if (surcharge_method == SurchargeMethod::DYNAMIC_SLOT) {
        for (int ci = 0; ci < n_conduits_; ++ci) {
            auto uci = static_cast<std::size_t>(ci);
            if (dps_As_iter_[uci] > 0.0) {
                int j = conduit_idx_[uci];
                auto uj = static_cast<std::size_t>(j);
                aa_skip_[static_cast<std::size_t>(links.node1[uj])] = 1;
                aa_skip_[static_cast<std::size_t>(links.node2[uj])] = 1;
            }
        }
    }

    // SLOT: skip AA for nodes incident to a conduit near the slot cutoff
    if (surcharge_method == SurchargeMethod::SLOT) {
        for (int ci = 0; ci < n_conduits_; ++ci) {
            auto uci = static_cast<std::size_t>(ci);
            int j = conduit_idx_[uci];
            auto uj = static_cast<std::size_t>(j);
            if (is_open_[uj])
                continue; // open shapes have no slot
            double yf = links.xsect_y_full[uj];
            if (yf <= 0.0)
                continue;
            double ratio = depth_mid_[uj] / yf;
            if (ratio >= 0.98 && ratio <= 1.02) {
                aa_skip_[static_cast<std::size_t>(links.node1[uj])] = 1;
                aa_skip_[static_cast<std::size_t>(links.node2[uj])] = 1;
            }
        }
    }

    // Weir / orifice: both types switch flow equations discontinuously at
    // their crown elevation (weir → orifice; orifice f<1 → f=1). That kink
    // breaks AA's smooth-G assumption, and the kink happens mid-network —
    // AA overshoots on the first post-surcharge iter and won't recover.
    // Mark both end-nodes when the upstream-side HGL is at or above the
    // structure crown.
    //
    // Legacy doesn't run AA at all, so there's no parallel in legacy code;
    // this is a pure refactored-engine stability guard.
    //
    // This walks all links (not just non-conduits) — cheap (~1.3 k links)
    // and keeps DWSolver independent of StructureSolver's SoA groups.
    const auto& nodes = ctx.nodes;
    for (int j = 0; j < n_links_; ++j) {
        auto uj = static_cast<std::size_t>(j);
        auto lt = links.type[uj];
        if (lt != LinkType::WEIR && lt != LinkType::ORIFICE)
            continue;

        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0)
            continue;
        auto un1 = static_cast<std::size_t>(n1);
        auto un2 = static_cast<std::size_t>(n2);

        double y_full = links.xsect_y_full[uj];
        double setting = links.setting[uj];
        if (y_full <= 0.0 || setting <= 0.0)
            continue;

        // Crown elevation — matches the flow code in HydStructures.cpp:
        //   Weir   : hcrown = invert(n1) + crest_height + y_full
        //            (setting raises the effective crest; the crown stays
        //             at design height because crown = crest + s·yf and
        //             crest = crest_height + (1-s)·yf.)
        //   Orifice: hcrown = invert(n1) + offset1 + y_full · setting
        //            (setting is the OPENING fraction; sill height is
        //             fixed at offset1.)
        double hcrown;
        if (lt == LinkType::WEIR) {
            const int wr = ctx.link_subtypes.weir_row(j);
            const double crest =
                (wr >= 0) ? ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)]
                          : 0.0;
            hcrown = nodes.invert_elev[un1] + crest + y_full;
        } else {
            hcrown = nodes.invert_elev[un1] + links.offset1[uj] + y_full * setting;
        }

        double hgl1 = nodes.depth[un1] + nodes.invert_elev[un1];
        double hgl2 = nodes.depth[un2] + nodes.invert_elev[un2];
        double hgl_up = std::max(hgl1, hgl2);

        if (hgl_up >= hcrown) {
            aa_skip_[un1] = 1;
            aa_skip_[un2] = 1;
        }
    }

    // Pumps: on/off state is discrete (setting jumps 0↔1), so the fixed-point
    // operator at both end nodes has no smooth representation. Skip both ends
    // of every pump unconditionally — pumps are a small fraction of links and
    // legacy has no parallel (no AA), so this is a pure stability guard.
    for (int j = 0; j < n_links_; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (links.type[uj] != LinkType::PUMP)
            continue;
        int n1 = links.node1[uj];
        int n2 = links.node2[uj];
        if (n1 >= 0)
            aa_skip_[static_cast<std::size_t>(n1)] = 1;
        if (n2 >= 0)
            aa_skip_[static_cast<std::size_t>(n2)] = 1;
    }
}

// ============================================================================
// Slot-sealed junctions (SURCHARGE_METHOD SLOT, DYNAMIC_SLOT)
// ============================================================================

// A plain junction above its crown for the whole step stores only the slot's plan area As, which
// the conduits book (setNodeDepth). Storage, chamber, virtual, inlet and capture nodes, a ponded
// node, a junction with an orifice, weir or outlet attached and an LID's node keep their own update.
bool DWSolver::slotSealed(const SimulationContext& ctx, std::size_t ui) const noexcept {
    const NodeTile& t = node_tile_[ui];
    const uint8_t ncls = node_flags_[ui];
    const auto& nodes = ctx.nodes;
    const bool is_ponded =
        (ncls & kNodeMayPond) && t.ponded_area > 0.0 && nodes.depth[ui] > t.full_depth;
    return (surcharge_method == SurchargeMethod::SLOT ||
            surcharge_method == SurchargeMethod::DYNAMIC_SLOT) &&
           t.is_storage == 0 && t.is_virtual == 0 && (ncls & kNodeNoArea) &&
           !(ncls & (kNodeChamber | kNodeCapture | kNodeInlet)) &&
           nodes.type[ui] == NodeType::JUNCTION && !is_ponded && t.y_crown > 0.0 &&
           nodes.old_depth[ui] > t.y_crown && nodes.depth[ui] > t.y_crown &&
           !(ui < regulator_node_.size() && regulator_node_[ui] != 0) &&
           !(any_lid_active_ && lidnode::active(ctx, static_cast<int>(ui)));
}

// A sealed junction below its flood cap: a flooded one sits at the cap and spills its excess, so its
// head is fixed, not free.
bool DWSolver::slotNewtonNode(const SimulationContext& ctx, std::size_t ui) const noexcept {
    return slotSealed(ctx, ui) && ctx.nodes.depth[ui] < floodLimitDepth(ctx, ui);
}

// Each slot-sealed junction takes a Newton step on R_i(y) = As_i (y_i - y_old,i) - dV_i(y), but
// alone it treats its neighbours' heads as fixed. Where two sealed junctions share a conduit, the
// head each moves to changes the other's inflow, and solving them one at a time converges at
// sqrt(1/2) per trial or slower along a chain: the #387 decks ran out of trials (extran3-rtc: 48 %
// of steps unconverged). Solve the adjoining ones together instead, the same Newton step with the
// conduits' coupling kept:
//   (As_i + dt/2 sum_k dq_k/dh) dy_i - dt/2 sum_(sealed j) dq_ij/dh dy_j = R_i,
// a symmetric positive definite system (As > 0, dq/dh >= 0) solved by Jacobi-preconditioned
// conjugate gradients. A sealed junction with no sealed neighbour keeps its own step unchanged,
// and so does a flooded one: it sits at its cap and spills its excess, so its head is fixed, and
// counting it free left its neighbours' mass balances unmet (extran3-rtc continuity -0.56 % to
// -1.71 %). The fixed point is the one-at-a-time step's: R_i = 0 at every free node.
void DWSolver::solveSlotSealedHeads(const SimulationContext& ctx, double dt) {
    const auto un = static_cast<std::size_t>(n_nodes_);
    if (slot_solved_.size() != un) {
        slot_solved_.assign(un, 0);
        slot_dy_.assign(un, 0.0);
        slot_diag_.assign(un, 0.0);
        slot_res_.assign(un, 0.0);
        slot_dir_.assign(un, 0.0);
        slot_ap_.assign(un, 0.0);
    }
    for (const int i : slot_nodes_)
        slot_solved_[static_cast<std::size_t>(i)] = 0;
    slot_nodes_.clear();
    slot_edges_.clear();

    // Candidates (flag 1): sealed, free and with a positive Newton denominator.
    const auto& nodes = ctx.nodes;
    for (int i = 0; i < n_nodes_; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (!slotNewtonNode(ctx, ui))
            continue;
        const double as = std::max(xnode_.new_surf_area[ui], 0.0);
        const double jac = as + slotSlope(ui) + 0.5 * dt * xnode_.sumdqdh[ui];
        if (!(as > 0.0 && jac > 0.0))
            continue;
        const double dQ = nodes.inflow[ui] - nodes.outflow[ui];
        const double dV = 0.5 * (nodes.old_net_inflow[ui] + dQ) * dt;
        slot_solved_[ui] = 1;
        slot_nodes_.push_back(i);
        slot_diag_[ui] = jac;
        slot_res_[ui] = dV - as * (nodes.depth[ui] - nodes.old_depth[ui]);
    }
    if (slot_nodes_.empty())
        return;

    // Conduits joining two candidates; their ends are solved together (flag 2).
    for (std::size_t c = 0; c < tile_n1_.size(); ++c) {
        const int n1 = tile_n1_[c], n2 = tile_n2_[c];
        if (n1 < 0 || n2 < 0 || n1 == n2)
            continue;
        const auto u1 = static_cast<std::size_t>(n1), u2 = static_cast<std::size_t>(n2);
        if (slot_solved_[u1] && slot_solved_[u2]) {
            slot_edges_.push_back(static_cast<int>(c));
            slot_solved_[u1] = slot_solved_[u2] = 2;
        }
    }
    std::size_t kept = 0;
    for (const int i : slot_nodes_) {
        const auto ui = static_cast<std::size_t>(i);
        if (slot_solved_[ui] == 2)
            slot_nodes_[kept++] = i;
        else
            slot_solved_[ui] = 0;
    }
    slot_nodes_.resize(kept);
    if (slot_nodes_.empty())
        return;

    double rz = 0.0;
    for (const int i : slot_nodes_) {
        const auto ui = static_cast<std::size_t>(i);
        slot_dy_[ui] = 0.0;
        slot_dir_[ui] = slot_res_[ui] / slot_diag_[ui];
        rz += slot_res_[ui] * slot_dir_[ui];
    }
    // Stop once no node's preconditioned residual (a head change, ft) exceeds 1 % of HEAD_TOL.
    const double tol = 0.01 * head_tol;
    const int max_iter = static_cast<int>(std::min<std::size_t>(slot_nodes_.size(), 500));
    for (int it = 0; it < max_iter && rz > 0.0; ++it) {
        for (const int i : slot_nodes_)
            slot_ap_[static_cast<std::size_t>(i)] =
                slot_diag_[static_cast<std::size_t>(i)] * slot_dir_[static_cast<std::size_t>(i)];
        for (const int c : slot_edges_) {
            const auto uc = static_cast<std::size_t>(c);
            const auto u1 = static_cast<std::size_t>(tile_n1_[uc]);
            const auto u2 = static_cast<std::size_t>(tile_n2_[uc]);
            const double g = 0.5 * dt * dqdh_[static_cast<std::size_t>(tile_uj_[uc])];
            slot_ap_[u1] -= g * slot_dir_[u2];
            slot_ap_[u2] -= g * slot_dir_[u1];
        }
        double pap = 0.0;
        for (const int i : slot_nodes_)
            pap += slot_dir_[static_cast<std::size_t>(i)] * slot_ap_[static_cast<std::size_t>(i)];
        if (!(pap > 0.0))
            break;
        const double alpha = rz / pap;
        double rz_new = 0.0, worst = 0.0;
        for (const int i : slot_nodes_) {
            const auto ui = static_cast<std::size_t>(i);
            slot_dy_[ui] += alpha * slot_dir_[ui];
            slot_res_[ui] -= alpha * slot_ap_[ui];
            const double z = slot_res_[ui] / slot_diag_[ui];
            rz_new += slot_res_[ui] * z;
            worst = std::max(worst, std::fabs(z));
        }
        if (worst <= tol)
            break;
        const double beta = rz_new / rz;
        rz = rz_new;
        for (const int i : slot_nodes_) {
            const auto ui = static_cast<std::size_t>(i);
            slot_dir_[ui] = slot_res_[ui] / slot_diag_[ui] + beta * slot_dir_[ui];
        }
    }
}

// ============================================================================
// updateNodeDepthsTeam -- per-node, Picard convergence check (team-callable)
// ============================================================================

void DWSolver::updateNodeDepthsTeam(SimulationContext& ctx, double dt, int step,
                                    int& unconv_shared) {
    auto& nodes = ctx.nodes;
    const bool use_anderson = anderson_accel;
    // EXTRAN and TPA take the dq/dh surcharge branch under EXPLICIT.
    const bool extran_explicit =
        (surcharge_method == SurchargeMethod::EXTRAN || surcharge_method == SurchargeMethod::TPA) &&
        node_continuity == NodeContinuity::EXPLICIT;
    int local_unconv = 0; // per-thread partial of the unconverged-node count

// Phase 1: Compute G(y) for each node via setNodeDepth.
// Each thread handles a subset of nodes; per-node data (xnode_, nodes.depth,
// etc.) is written only by the owning thread (no cross-node dependencies).
// Parallel by analogy with legacy findNodeDepths (src/legacy/engine/dynwave.c:580),
// but as an ORPHANED `omp for` binding to the persistent team opened in
// execute(). `nowait` — each thread proceeds to its atomic tally combine
// below; the explicit barrier after it orders the shared count for all.
#pragma omp for schedule(static) nowait
    for (int i = 0; i < n_nodes_; ++i) {
        auto ui = static_cast<std::size_t>(i);

        // Skip outfalls (fixed boundary)
        // PARITY: leave the outfall's `converged` flag FALSE, matching legacy
        // (dynwave.c initRoutingStep sets converged=FALSE and findNodeDepths
        // skips outfalls, never setting it TRUE). Marking it converged=1 here
        // made findBypassedLinks() bypass every outfall-connected conduit once
        // its other end converged, FREEZING that conduit's geometry / node
        // surface-area for the rest of the Picard iteration — whereas legacy
        // keeps recomputing it (outfall end never "converges"). That stale
        // surface area was the first per-iteration divergence from legacy on
        // every free-outfall model (e.g. extran1 node 10309). The overall
        // convergence tally below already skips outfalls, so converged=0 here
        // does not block step convergence; the per-node stat counts the outfall
        // as non-converged exactly as legacy's updateConvergenceStats does.
        if (node_tile_[ui].is_outfall) {
            xnode_.converged[ui] = 0;
            continue;
        }

        double y_last = nodes.depth[ui];
        setNodeDepth(ctx, i, dt, step);
        double g_k = nodes.depth[ui]; // G(y_k) — the Picard update

        // --- Anderson acceleration (two-point mixing, one stored iterate) ---
        // On step 0: just record state for next iteration.
        // On step 1+: use previous iterate to compute optimal blend.
        // Skip AA when the fixed-point operator G is non-smooth at this node
        // (see computeAASkipFlags for the enumerated conditions) or when the
        // residual is too large to trust the linear-convergence assumption
        // AA is built on.
        //
        // Two exclusions can only be decided now, from this evaluation:
        //  - aa_skip_ was formed before this pass from the surcharge flag of
        //    the PREVIOUS evaluation (setNodeDepth sets it from its input
        //    depth). The blend mixes that evaluation with this one, so under
        //    EXTRAN + EXPLICIT it is valid only if neither took the dQ/dH
        //    surcharge branch.
        //  - Overflow and ponded volume are booked only at or above the flood
        //    limit. A blend landing below it books neither, and the water the
        //    plain update sent to flooding is lost, so a plain update at the
        //    limit is kept.
        const bool surcharge_branch_now = extran_explicit && xnode_.is_surcharged[ui] != 0;
        if (use_anderson && step >= 1 && !aa_skip_[ui] && !surcharge_branch_now &&
            g_k < floodLimitDepth(ctx, ui) && (node_flags_[ui] & kNodeNoArea) &&
            !(any_lid_active_ && lidnode::active(ctx, i))) {
            double r_k = g_k - y_last; // residual at current iterate

            // Residual-magnitude safety gate. When |r_k| is many tolerances
            // large, we are far from the linear regime where AA is provably
            // accelerating; the blended iterate can overshoot badly. 20×
            // head_tol is an empirical threshold — loose enough to leave
            // room for normal early-iteration residuals while catching the
            // pathological cases.
            if (std::fabs(r_k) <= 20.0 * head_tol) {
                double r_km1 = aa_r_prev_[ui]; // residual from previous iterate
                double dr = r_k - r_km1;
                double dr2 = dr * dr;

                if (dr2 > 1e-30) { // avoid division by zero
                    // Two-point Anderson / Aitken coefficient. alpha =
                    // r_k*dr/dr^2 = r_k/(r_k - r_km1) is the weight on the
                    // PREVIOUS mapped value: the textbook secant update is
                    //   y = g_k - alpha*(g_k - g_prev)
                    //     = (1 - alpha)*g_k + alpha*g_prev,
                    // which zeroes the linear-model blended residual
                    // (1-alpha)*r_k + alpha*r_km1. The [0,1] clamp keeps the
                    // update interpolation-only (no extrapolation), so with
                    // same-sign shrinking residuals (alpha < 0 unclamped) the
                    // blend degenerates to the NEW Picard iterate g_k — never
                    // to the older one.
                    double alpha = std::max(0.0, std::min(1.0, r_k * dr / dr2));

                    // Anderson mixed update (alpha weights g_prev; the
                    // complementary weight goes to the current g_k)
                    double y_anderson = (1.0 - alpha) * g_k + alpha * aa_g_prev_[ui];

                    // Physical bounds safeguard: depth must be >= 0
                    // Fall back to standard Picard if Anderson produces
                    // unphysical result. (With alpha clamped to [0,1],
                    // y_anderson is a convex blend of two committed, already-
                    // bounded depths, so this check is a belt-and-braces
                    // guard rather than an active constraint.)
                    if (y_anderson >= 0.0) {
                        // Commit the ACCEPTED depth through the same canonical
                        // state-commit routine used for the raw Picard result,
                        // so volume, overflow and dYdT (CFL) describe the
                        // mixed depth rather than the unmixed candidate g_k.
                        // This matters when the accepted mix is the FINAL
                        // Picard iteration: that state feeds flooding totals,
                        // mass balance, storage losses and the next adaptive
                        // timestep. dV is recomputed from the same inputs and
                        // arithmetic order as setNodeDepth() (inflow/outflow
                        // are unchanged since that call, same iteration).
                        const double dQ = nodes.inflow[ui] - nodes.outflow[ui];
                        const double dV = 0.5 * (nodes.old_net_inflow[ui] + dQ) * dt;
                        commitNodeDepthState(ctx, i, y_anderson, dV, dt);
                    }
                    // else: keep g_k (standard Picard result from setNodeDepth)
                }
            }
        }

        // Record state for next Anderson iteration
        if (use_anderson || (node_flags_[ui] & kNodeChamber)) {
            aa_y_prev_[ui] = y_last;
            aa_g_prev_[ui] = g_k;
            aa_r_prev_[ui] = g_k - y_last;
        }

        // Convergence check. The tally counts non-outfall unconverged nodes
        // only (outfalls take the `continue` above), matching the former
        // sequential pass / legacy findNodeDepths' final scan. Integer count:
        // the cross-thread combine below is order-free, hence bit-exact.
        //
        // Require BOTH the raw Picard residual |G(y_k) - y_k| AND the accepted
        // (possibly Anderson-mixed) movement |depth - y_k| to be within
        // tolerance. Testing accepted movement alone let an Anderson mix that
        // lands back near y_last mark a node converged while the operator
        // residual was still large — e.g. when alpha clamps to 1 the mix
        // returns g_prev, and if the previous iteration did not itself mix then
        // y_last == g_prev, so the movement is exactly zero regardless of how
        // far G(y_last) actually is. That false convergence is not local: the
        // flag feeds findBypassedLinks() (which freezes both endpoint links)
        // and the loop-exit test t_converged = (unconv_shared == 0), so a
        // network that all false-converges exits the Picard loop with an
        // unconverged hydraulic state.
        //
        // With Anderson off / fallback nodes.depth[ui] == g_k, so
        // accepted_movement == raw_residual and this collapses bit-exactly to
        // the previous single-test behavior. Only an accepted mix is affected:
        // small mixed movement can no longer hide a large raw residual, and a
        // large accepted jump can no longer be declared converged on the
        // strength of a small raw residual alone.
        const double raw_residual = std::fabs(g_k - y_last);
        const double accepted_movement = std::fabs(nodes.depth[ui] - y_last);
        // A loose geometric head tolerance must not discard a chamber's
        // per-step physical inventory before the volume solve has converged.
        const double tolerance =
            (node_flags_[ui] & kNodeChamber) ? std::min(head_tol, 1.e-7) : head_tol;
        const uint8_t conv_flag =
            (raw_residual <= tolerance && accepted_movement <= tolerance) ? 1 : 0;
        xnode_.converged[ui] = conv_flag;
        if (!conv_flag)
            ++local_unconv;
    }

    // Combine per-thread partials into the shared tally. The caller zeroed
    // unconv_shared behind the previous single's implicit barrier; after the
    // explicit barrier below every thread reads the final combined value.
    if (local_unconv != 0) {
#pragma omp atomic
        unconv_shared += local_unconv;
    }
#pragma omp barrier
}

// ============================================================================
// setNodeDepth -- single node depth update (EXTRAN surcharge algorithm)
// ============================================================================

void DWSolver::setNodeDepth(SimulationContext& ctx, int node_idx, double dt, int step) {
    auto& nodes = ctx.nodes;
    auto ui = static_cast<std::size_t>(node_idx);

    // Step-invariant node fields come from the node-dense tile (one cache
    // line) instead of seven scattered SoA arrays — see NodeTile. The tile
    // also pre-evaluates yCrown with the identical subtraction this function
    // previously performed per call.
    const NodeTile& t = node_tile_[ui];
    const uint8_t ncls = node_flags_[ui]; // step-constant classes, see node_flags_
    const bool is_storage = (t.is_storage != 0);

    // --- Initialize ---
    double y_old = nodes.old_depth[ui];
    double y_last = nodes.depth[ui];
    double full_depth = t.full_depth;
    double yCrown = t.y_crown;

    // Legacy dynwave.c:649: canPond = (AllowPonding && pondedArea > 0).
    // The global ALLOW_PONDING option must gate ponding; otherwise a node
    // with a non-zero ponded_area (set out of habit by modellers) will pond
    // against the user's intent and accumulate water above full_depth that
    // legacy would have discarded via the "add to losses" branch.
    //
    // 2D-coupled junctions are an exception: their ponded_area is the auto-
    // assigned 2D-cell footprint, and they must pond above the crown so the
    // 1D HGL tracks the overlying 2D surface — regardless of ALLOW_PONDING.
    bool can_pond = (ncls & kNodeMayPond) && (t.ponded_area > 0.0);
    bool is_ponded = (can_pond && y_last > full_depth);
    const bool is_capture = (ncls & kNodeCapture) != 0;

    nodes.overflow[ui] = 0.0;
    double surf_area = xnode_.new_surf_area[ui];
    // Use the user-configured MIN_SURFAREA (resolved in init()) rather than
    // the compiled-in constants::MIN_SURFAREA — matches legacy
    // dynwave.c:658 `surfArea = MAX(surfArea, MinSurfArea)` where
    // MinSurfArea is the runtime value from the INP [OPTIONS] block.
    //
    // Virtual junctions skip the floor: their surface area is exactly the
    // natural half-link free-surface area of the fused reach (the artificial
    // MIN_SURFAREA storage smearing is the thing the feature removes; the
    // natural area is the correct continuity linearization and their
    // committed volume stays identically zero).
    // TPA (issue #156): a junction above its crown is a sealed manhole with no storage of its
    // own. Under SEMI_IMPLICIT it keeps only the conduits' slot surface (the denominator stays
    // bounded through Σdq/dh as the area vanishes); under EXPLICIT the dq/dh surcharge branch
    // below takes over, as for EXTRAN.
    const bool tpa_sealed = surcharge_method == SurchargeMethod::TPA && !is_ponded &&
                            !t.open_crown && yCrown > 0.0 && y_last > yCrown;
    if (t.is_virtual == 0 && (ncls & kNodeNoArea) &&
        !(tpa_sealed && node_continuity == NodeContinuity::SEMI_IMPLICIT))
        surf_area = std::max(surf_area, min_surf_area_);
    else if (t.is_virtual != 0 && nodes.lat_flow[ui] != 0.0 && ui < vj_wet_floor_.size())
        surf_area = std::max(surf_area, vj_wet_floor_[ui]);

    // --- Net flow volume change (trapezoidal averaging with previous step) ---
    double dQ = nodes.inflow[ui] - nodes.outflow[ui];
    double dV = 0.5 * (nodes.old_net_inflow[ui] + dQ) * dt;
    if (ncls & kNodeChamber) {
        // Midpoint conduit flows exclude pipe inventory. Solve the physical
        // chamber + half-pipe volume residual exactly; the top-width tangent
        // (including the EXTRAN crown cutoff) is only a Jacobian, not storage.
        double target = nodes.old_volume[ui] + dV;
        for (int k = csr_row_[ui]; k < csr_row_[ui + 1]; ++k) {
            const int link = csr_link_[k];
            if (ctx.links.type[link] != LinkType::CONDUIT ||
                ctx.links.xsect_shape[link] == XsectShape::DUMMY)
                continue;
            target -= chamberPipeVolumeChange(ctx, node_idx, link, area1_[link], area2_[link],
                                              aa_y_prev_.data());
            if (surcharge_method == SurchargeMethod::EXTRAN &&
                !is_open_[static_cast<std::size_t>(link)]) {
                const bool upstream = ctx.links.node1[link] == node_idx;
                const double end_depth = upstream ? depth1_[link] : depth2_[link];
                if (end_depth >= ctx.links.xsect_y_full[link]) {
                    const int row = ctx.link_subtypes.conduit_row(link);
                    surf_area -= (upstream ? surf_area1_[link] : surf_area2_[link]) *
                                 ctx.link_subtypes.conduits.barrels[row];
                }
            }
        }
        surf_area = std::max(0.0, surf_area);
        const double capacity = nodes.full_volume[ui];
        double current = node::getVolume(nodes, node_idx, y_last);
        if (can_pond && y_last > full_depth)
            current += (y_last - full_depth) * t.ponded_area;
        const double denom = surf_area + 0.5 * dt * xnode_.sumdqdh[ui];
        double depth;
        if (denom <= 0.0) {
            depth = std::max(0.0, target) / nodes.storage_area[ui];
            if (can_pond && target > capacity)
                depth = full_depth + (target - capacity) / t.ponded_area;
            else if (!can_pond && target > capacity && !is_capture)
                depth = full_depth + t.sur_depth;
        } else {
            depth = y_last + (target - current) / denom;
            if (surf_area > 2.0 * nodes.storage_area[ui]) {
                auto pipePartVolume = [&](double y) {
                    double volume = 0.0;
                    for (int k = csr_row_[ui]; k < csr_row_[ui + 1]; ++k) {
                        const int link = csr_link_[k];
                        if (ctx.links.type[link] != LinkType::CONDUIT ||
                            ctx.links.xsect_shape[link] == XsectShape::DUMMY)
                            continue;
                        const double offset = ctx.links.node1[link] == node_idx
                                                  ? ctx.links.offset1[link]
                                                  : ctx.links.offset2[link];
                        const int row = ctx.link_subtypes.conduit_row(link);
                        const auto& cd = ctx.link_subtypes.conduits;
                        const double length =
                            cd.true_length[row] > 0.0 ? cd.true_length[row] : cd.length[row];
                        volume +=
                            .5 * length * cd.barrels[row] * chamberEndArea(ctx, link, y - offset);
                    }
                    return volume;
                };
                const double base = pipePartVolume(y_last), jac = .5 * dt * xnode_.sumdqdh[ui];
                double low = 0.0, high = full_depth + t.sur_depth;
                if (can_pond)
                    high = std::max(full_depth,
                                    y_last +
                                        std::abs(target - current) /
                                            std::min(nodes.storage_area[ui], t.ponded_area) +
                                        1.0);
                else if (is_capture)
                    high = std::max(
                        high, y_last + std::abs(target - current) / nodes.storage_area[ui] + 1.0);
                depth = std::clamp(depth, low, high);
                for (int trial = 0; trial < 40; ++trial) {
                    double volume = node::getVolume(nodes, node_idx, depth);
                    if (can_pond && depth > full_depth)
                        volume += (depth - full_depth) * t.ponded_area;
                    const double residual =
                        volume + pipePartVolume(depth) - base + jac * (depth - y_last) - target;
                    if (std::abs(residual) <= 1.e-10 * std::max(1.0, std::abs(target)))
                        break;
                    if (residual > 0)
                        high = depth;
                    else
                        low = depth;
                    depth = .5 * (low + high);
                }
                if (!can_pond && !is_capture && depth > full_depth + t.sur_depth - 1.e-8)
                    depth = full_depth + t.sur_depth;
            }
        }
        depth = std::max(0.0, depth);
        const double max_depth = is_capture ? std::numeric_limits<double>::infinity()
                                            : full_depth + (can_pond ? 0.0 : t.sur_depth);
        if (!can_pond && depth >= max_depth) {
            depth = max_depth;
            nodes.overflow[ui] = std::max(0.0, target - capacity) / dt;
        }
        nodes.volume[ui] = node::getVolume(nodes, node_idx, depth);
        if (can_pond && depth > full_depth) {
            nodes.volume[ui] += (depth - full_depth) * t.ponded_area;
            nodes.overflow[ui] =
                std::max(0.0, nodes.volume[ui] - std::max(nodes.old_volume[ui], capacity)) / dt;
        }
        nodes.depth[ui] = depth;
        nodes.head[ui] = t.invert_elev + depth;
        xnode_.is_surcharged[ui] = !can_pond && !is_capture && depth > full_depth ? 1 : 0;
        xnode_.old_surf_area[ui] = surf_area;
        xnode_.dYdT[ui] = std::abs(depth - y_old) / dt;
        return;
    }
    if (any_lid_active_ && lidnode::active(ctx, node_idx)) {
        // The moisture split, link port transfers and routing ledger all book
        // this step's accepted flux once. Solve continuity in volume directly:
        // a tangent-area depth update can lose water when it crosses layers.
        double volume = nodes.old_volume[ui] + dQ * dt;
        // Conduit momentum reports midpoint flow. Each incident end owns
        // half the change of conduit storage (the ordinary depth update
        // accounts for this via its half-link surface area). Charge that
        // same volume explicitly when using the LID volume equation.
        for (int k = csr_row_[ui]; k < csr_row_[ui + 1]; ++k) {
            const int link = csr_link_[k];
            const int other =
                ctx.links.node1[link] == node_idx ? ctx.links.node2[link] : ctx.links.node1[link];
            const double share = ctx.nodes.type[other] == NodeType::OUTFALL ? 1.0 : 0.5;
            volume -= share * (ctx.links.volume[link] - ctx.links.old_volume[link]);
        }
        if (volume < 0.0 && !lidnode::richardsMode(ctx, node_idx)) {
            auto& state =
                ctx.node_subtypes.storages.lid_state[ctx.node_subtypes.storage_row(node_idx)];
            for (std::size_t k = 0; k < state.cells.size() && volume < 0.0; ++k) {
                const auto& cell = state.cells[k];
                const double take =
                    std::min(-volume, std::max(0.0, (cell.theta - cell.wilting_point) *
                                                            cell.geometric_volume +
                                                        state.port_delta[k]));
                state.port_delta[k] -= take;
                volume += take;
            }
        }
        // Issue #295: a backwater from an outfall fills the conduit, this node owns the whole
        // storage change (share 1), and its port may hold nothing to pay it with. That water
        // came through the conduit from the outfall, so the part the node cannot pay is booked
        // by the routing ledger as external inflow from the outfall (the backflow account)
        // instead of being created by the clamp below. A fill toward a junction keeps the clamp.
        xnode_.unpaid_fill[ui] = 0.0;
        if (volume < 0.0) {
            double from_outfall = 0.0;
            for (int k = csr_row_[ui]; k < csr_row_[ui + 1]; ++k) {
                const int link = csr_link_[k];
                const bool at_node1 = ctx.links.node1[link] == node_idx;
                const int other = at_node1 ? ctx.links.node2[link] : ctx.links.node1[link];
                if (ctx.nodes.type[other] != NodeType::OUTFALL)
                    continue;
                const double dv = ctx.links.volume[link] - ctx.links.old_volume[link];
                const double q = ctx.links.flow[link];
                if (dv > 0.0 && (at_node1 ? q < 0.0 : q > 0.0))
                    from_outfall += dv;
            }
            xnode_.unpaid_fill[ui] = std::min(-volume, from_outfall);
        }
        volume = std::max(0.0, volume);
        nodes.overflow[ui] = 0.0;
        const bool pond = ctx.options.allow_ponding && nodes.ponded_area[ui] > 0.0;
        const double capacity = nodes.full_volume[ui];
        if (!pond && volume > capacity) {
            nodes.overflow[ui] = (volume - capacity) / dt;
            volume = capacity;
        }
        double depth = node::getDepth(nodes, node_idx, std::min(volume, capacity), &ctx.tables,
                                      unit_sys_, &ctx.node_subtypes);
        if (pond && volume > capacity)
            depth = nodes.full_depth[ui] + (volume - capacity) / nodes.ponded_area[ui];
        nodes.volume[ui] = volume;
        nodes.depth[ui] = depth;
        nodes.head[ui] = nodes.invert_elev[ui] + depth;
        xnode_.dYdT[ui] = std::abs(depth - nodes.old_depth[ui]) / dt;
        return;
    }

    // --- Determine if node is surcharged ---
    //
    // The flag is used by AA skip logic, statistics, and (for EXTRAN and TPA)
    // the explicit continuity branch's dQ/dH path.  EXTRAN and DYNAMIC_SLOT
    // share the same geometric definition (depth above crown), but only
    // EXTRAN actually switches to the dQ/dH formulation — DYNAMIC_SLOT
    // handles the surcharge transition through the slot-augmented surface
    // area patched by applyDPSGeometry, so it takes the standard
    // dy = dV / A_surf path with hs implicit in y.
    bool is_surcharged = false;
    if (surcharge_method == SurchargeMethod::EXTRAN ||
        surcharge_method == SurchargeMethod::DYNAMIC_SLOT ||
        surcharge_method == SurchargeMethod::TPA) {
        if (is_ponded) {
            is_surcharged = false;
        } else if (is_capture) {
            // PARITY dynwave.c setNodeDepth (#32): a street inlet's capture
            // node does not surcharge.
            is_surcharged = false;
        } else if (is_storage) {
            is_surcharged = (t.sur_depth > 0.0 && y_last > full_depth);
        } else {
            // Issue #272: a junction an open channel joins does not surcharge: above the channel's
            // crown its water spreads, it is not under pressure (commitNodeDepthState books it).
            // PARITY dynwave.c setNodeDepth.
            is_surcharged = (yCrown > 0.0 && y_last > yCrown && !t.open_crown);
        }
    }
    xnode_.is_surcharged[ui] = is_surcharged ? 1 : 0;

    // ---- Virtual junction: unfloored, sealed node update ----
    // (plans/VIRTUAL_JUNCTION_IMPLEMENTATION_PLAN.md §3.1.) The head update
    // follows the standard free-surface/surcharge formulations with the
    // natural (unfloored) half-link surface area. When that area vanishes
    // (dry pair, or fully surcharged with slot geometry) the update falls
    // back to the zero-storage Newton step dy = dQ/Σdqdh — the engine
    // accumulates sumdqdh POSITIVE with dQ_net/dH = −sumdqdh, the same sign
    // convention the EXTRAN surcharge branch divides by. Flooding cannot
    // occur (commitNodeDepthState seals the node: volume ≡ 0, overflow ≡ 0,
    // no cap at full depth).
    // Under SEMI_IMPLICIT the two regimes below collapse into one denominator,
    // exactly as they do for real nodes: a virtual junction carries no storage,
    // so its natural area can be arbitrarily small (a dry pass-through node
    // between two conduits has almost none) and the explicit dV/A step then
    // divides a finite volume change by ~0. On a 5028-VJ transmission main a
    // full-pipe neighbour drove dV = -4.1e6 ft^3 into a node holding
    // A = 2.4 ft^2, reaching head 1.9e14 by the fourth routing step. Folding
    // the head-response Jacobian into the denominator keeps it bounded as
    // A -> 0, where it degrades to the zero-storage Newton step dy = dQ/Σdqdh
    // — the relation this node type actually obeys. sumdqdh is accumulated
    // non-negative (g*dt*A/L/denom per link), so the sum is positive whenever
    // the node has either storage or a live flow path.
    // A lateral inflow at the node (allowed since
    // plans/VJ_LATERAL_INFLOW_PLAN_2026-09-04.md) needs one more guard: at a
    // dry pair the natural area is ~FUDGE·L and sumdqdh is 0, so the explicit
    // dV/A step would divide an imposed volume by nothing and the dry-pair
    // hold below would swallow it — booked as system inflow, never routed.
    // While lat_flow is nonzero the area is floored at vj_wet_floor_ (applied
    // above): the pair's own natural area at a seed depth of
    // kVjWetSeedFrac·y_full, continuous with the natural area (max of the
    // two) and inert once the pair is wetter than the seed depth. Unfed
    // virtual junctions and every real node keep their exact arithmetic.
    if (t.is_virtual != 0) {
        const double sum = xnode_.sumdqdh[ui];
        const double denom_semi = surf_area + 0.5 * dt * sum;
        const bool semi_implicit =
            (node_continuity == NodeContinuity::SEMI_IMPLICIT) && denom_semi > FUDGE;
        double y_vj;
        if (semi_implicit) {
            // Unified path — free-surface and surcharged alike, matching the
            // real-node SEMI_IMPLICIT branch (which likewise ignores the
            // is_surcharged dQ/dH split and the crown clamp), with the head
            // response applied to the change from y_last (see that branch).
            // Issue #268: and with its capacitance faded above the crown under EXTRAN and TPA,
            // as that branch fades a surcharged real junction's (ab848c45). A virtual junction
            // books no volume, so the area it keeps when sealed moved water that no ledger held
            // (+0.64 % on a surcharged chain under a high outfall).
            double a_vj = surf_area;
            double phi = 1.0; // 1: trapezoidal (free surface); 0: instantaneous (sealed)
            if (is_surcharged &&
                (surcharge_method == SurchargeMethod::EXTRAN ||
                 surcharge_method == SurchargeMethod::TPA) &&
                yCrown > 0.0 && sum > 0.0) {
                phi = std::exp(-15.0 * (y_last - yCrown) / yCrown);
                a_vj = surf_area * phi;
            }
            const double dv_eff = phi * dV + (1.0 - phi) * dQ * dt;
            const double denom_vj = a_vj + (0.5 * phi + (1.0 - phi)) * dt * sum;
            y_vj = y_last + (a_vj * (y_old - y_last) + dv_eff) / denom_vj;
            xnode_.old_surf_area[ui] = surf_area;
            if (step > 0)
                y_vj = (1.0 - omega) * y_last + omega * y_vj;
        } else if (surf_area > FUDGE && !is_surcharged) {
            // EXPLICIT free surface: historical dV/A path on the natural area,
            // with the usual under-relaxation. Decks that do not ask for
            // semi-implicit node continuity stay bit-identical.
            y_vj = y_old + dV / surf_area;
            xnode_.old_surf_area[ui] = surf_area;
            if (step > 0)
                y_vj = (1.0 - omega) * y_last + omega * y_vj;
        } else if (sum > FUDGE) {
            // Surcharged or area-less: zero-storage Newton on the flow
            // balance, with the EXTRAN-style crown-proximity blending so the
            // transition into/out of surcharge stays smooth.
            double denomv = sum;
            if (yCrown > 0.0 && y_last < 1.25 * yCrown) {
                const double f = (y_last - yCrown) / yCrown;
                denomv += (xnode_.old_surf_area[ui] / dt - sum) * std::exp(-15.0 * f);
            }
            y_vj = (denomv != 0.0) ? (y_last + dQ / denomv) : y_last;
            // Keep the surcharged iterate at or above the crown, mirroring
            // the EXTRAN branch (the free-surface path recovers below it).
            if (is_surcharged && y_vj < yCrown)
                y_vj = yCrown - FUDGE;
        } else {
            y_vj = y_last; // dry pair — hold
        }
        commitNodeDepthState(ctx, node_idx, y_vj, dV, dt);
        return;
    }

    // Only EXTRAN takes the dQ/dH surcharge branch in the explicit solver.
    // DYNAMIC_SLOT uses the slot's effective top width T_s (fed into
    // surf_area1/2 by applyDPSGeometry) so the standard dV/A path produces
    // physically sensible head evolution with `head = invert + y =
    // invert + y_full + hs` falling out naturally when y > y_full.
    // TPA (issue #156): a junction above its crown is a sealed manhole with no storage of its
    // own, so it takes the same zero-storage dQ/dH update as EXTRAN; the conduits' slot
    // compliance w is booked in their volumes, not at the node.
    const bool use_surcharge_dqdh = is_surcharged && (surcharge_method == SurchargeMethod::EXTRAN ||
                                                      surcharge_method == SurchargeMethod::TPA);

    // Under a slot (SLOT or DYNAMIC_SLOT) a plain junction that stays above its crown for the
    // whole step is a sealed manhole: the only storage it has is the slot's plan area As, which
    // the conduits already book in their volumes. Moving its head over the MIN_SURFAREA floor
    // instead filled a standpipe the ledger never counted: force mains lost 46 to 63 % of their
    // inflow (finding S6-10 of R. Dickinson's Lean 4 assessment of 6.0.0-alpha.4,
    // github.com/SWMMBobSWMM6/Swmm6-lean, SlotFloor.lean slot_floor_unbooked; the step below is
    // his candidate). Such a junction takes a Newton step on
    // As·(y − y_old) = dV(y) in both node updates below. Storage, chamber, virtual, inlet,
    // capture and ponded nodes keep their own rules, and so does a junction with an orifice,
    // weir or outlet attached, whose regulator flow swings with the head and has only As to
    // damp it.
    const bool slot_sealed = slotSealed(ctx, ui);

    // COUPLING_EQUALIZE sizes its cap with a coupled node's head response to a held inflow
    // (NodeData::equalize_area): the area and the Σdq/dh weight the update below divides by, with
    // the sealed-junction fade of its SEMI_IMPLICIT branch, which the EXPLICIT surcharge branch
    // reaches by its own blend. Only the links count, as in the stiff-node step of the EXPLICIT
    // branch: the exchange is the inflow being sized. Below its rim a junction is the links'
    // ends and MIN_SURFAREA, and the links carry away most of what it receives; a storage node
    // (or a junction with a physical chamber) has its own surface besides, which surf_area holds
    // for it. Until 2027-01-01 a storage node published no response at all, so at or above its
    // rim, where the router's own-area term stops, the cap fell back to MIN_SURFAREA and
    // Δh·A/Δt set its spill (issue #491: the Rubinato S3/S4 shaft rows at a 0.5 s step).
    if (ui < ctx.coupled_node.size() && ctx.coupled_node[ui]) {
        const double k_links = std::max(0.0, xnode_.sumdqdh[ui] - xnode_.coupling_dqdh[ui]);
        double area = surf_area;
        double theta = 0.5;
        if (slot_sealed && xnode_.new_surf_area[ui] > 0.0) {
            area = xnode_.new_surf_area[ui];
        } else if (use_surcharge_dqdh && yCrown > 0.0 && k_links > 0.0) {
            const double phi = std::min(1.0, std::exp(-15.0 * (y_last - yCrown) / yCrown));
            area = surf_area * phi;
            theta = 0.5 * phi + (1.0 - phi);
        }
        nodes.equalize_area[ui] = area;
        nodes.equalize_rate[ui] = theta * k_links;
    }

    double y_new;

    if (node_continuity == NodeContinuity::SEMI_IMPLICIT) {
        // =================================================================
        // Semi-implicit unified formulation (Crank-Nicolson, theta = 0.5)
        // =================================================================
        // Linearise the node continuity equation with head-dependent flows:
        //
        //   A * dH/dt = Q_net(H)
        //
        // Trapezoidal (Crank-Nicolson) time integration gives:
        //
        //   A * dH = 0.5 * [Q_net_old + Q_net_new] * dt
        //
        // The link flows of this iteration, and so Q_net, were computed at
        // the latest iterate y_last. Linearising Q_net_new about it:
        //
        //   Q_net_new ≈ Q_net(y_last) + (dQ_net/dH) * (y_new - y_last)
        //
        // where sumdqdh is accumulated POSITIVE from the link dqdh values
        // (higher head ⟶ more net outflow through connected links), so
        // dQ_net/dH = -sumdqdh — the same sign convention the EXTRAN
        // surcharge branch divides by.  With dV the trapezoidal volume
        // 0.5 * [Q_net_old + Q_net(y_last)] * dt, substituting gives
        //
        //   A * (y_new - y_old) = dV - 0.5 * dt * sumdqdh * (y_new - y_last)
        //
        //   y_new = y_last + [A * (y_old - y_last) + dV] / (A + dt * sumdqdh / 2)
        //
        // The head response multiplies the change from y_last, NOT from
        // y_old: Q_net(y_last) already holds the response to y_last - y_old,
        // and y_old + dV / (A + dt * sumdqdh / 2) counted it twice, which
        // converged to A_eff = A + dt * sumdqdh / 2 instead of A. At
        // convergence (y_new = y_last) this form satisfies A * dH = dV
        // exactly, the equation the EXPLICIT free-surface branch solves; the
        // sumdqdh term only shortens the path there.
        //
        // The equation unifies the free-surface and surcharged regimes:
        // when surfArea dominates the denominator ≈ A (classic dV/A path);
        // when the node surcharges and A shrinks, the sumdqdh term takes
        // over, producing a smooth transition without a branch.
        // =================================================================

        // A surcharged EXTRAN junction is a sealed manhole: Eq. 3-45 keeps the crown-cutoff
        // half-pipe widths in surf_area, which the explicit scheme drops for its dQ/dH surcharge
        // branch. Here that area acted as storage — a pressurized force main filled some
        // 2,800 ft² of phantom manhole area per 50 ft of head instead of delivering over its
        // high point, and the ledger only closed by booking the water as held. Fade the
        // capacitance out above the crown the way the explicit branch fades its surface area
        // in, exp(-15·(y − y_crown)/y_crown); the Σdq/dh term then carries the update and the
        // formulation degrades to the zero-storage Newton step it was designed to reach.
        // With no capacitance the trapezoidal balance 0.5·(Q_old + Q_new) = 0 would demand
        // Q_new = −Q_old, not Q_new = 0, and a freshly surcharged junction hunts (Bellinge:
        // 17 iterations a step for 2.6). The balance blends to the instantaneous one, and its
        // Jacobian from dt·Σdq/dh/2 to dt·Σdq/dh, with the same fade.
        // Only where the conduits answer the head (Σdq/dh > 0): with no flow-head relation the
        // zero-storage update has no equation, and the junction keeps its surface area.
        double a_node = surf_area;
        double phi = 1.0; // 1: trapezoidal (free surface); 0: instantaneous (sealed)
        if (is_surcharged &&
            (surcharge_method == SurchargeMethod::EXTRAN ||
             surcharge_method == SurchargeMethod::TPA) &&
            yCrown > 0.0 && xnode_.sumdqdh[ui] > 0.0) {
            phi = std::exp(-15.0 * (y_last - yCrown) / yCrown);
            a_node = surf_area * phi;
        }
        double dv_eff = phi * dV + (1.0 - phi) * dQ * dt;
        double denom = a_node + (0.5 * phi + (1.0 - phi)) * dt * xnode_.sumdqdh[ui];
        if (ncls & kNodeNoArea)
            denom = std::max(denom, min_surf_area_);
        // A slot-sealed junction's capacitance is As, not the MIN_SURFAREA floor: the same
        // Newton step the explicit update takes (slot_sealed above).
        if (slot_sealed) {
            const double as = std::max(xnode_.new_surf_area[ui], 0.0);
            if (as > 0.0 && as + 0.5 * dt * xnode_.sumdqdh[ui] > 0.0) {
                a_node = as;
                dv_eff = dV;
                denom = as + slotSlope(ui) + 0.5 * dt * xnode_.sumdqdh[ui];
            }
        }

        y_new = y_last + (a_node * (y_old - y_last) + dv_eff) / denom;

        // Save non-ponded surface area (used by flooding logic and CFL)
        if (!is_ponded) {
            xnode_.old_surf_area[ui] = surf_area;
        }

        // Apply under-relaxation to new depth estimate
        if (step > 0) {
            y_new = (1.0 - omega) * y_last + omega * y_new;
        }

        // Don't allow a ponded node to drop much below full depth
        if (is_ponded && y_new < full_depth) {
            y_new = full_depth - FUDGE;
        }

        // A pondable node that reaches its rim within the step was extrapolated over the area it
        // had below the rim (the links' ends, MIN_SURFAREA, a TPA slot), not over its pond, so
        // the head can land meters above the rim while the commit books only this step's net
        // inflow as pond volume. Left there, the links and a 2D coupling spill drain a head the
        // ledger never filled and the pond's volume floor makes the water (Bellinge x30 storm,
        // trunk manhole G71F110: 3.2 m below its rim to 2.6 m above in one 10 s step, then
        // 4.5 m3/s to the mesh for six minutes from an empty node). Legacy's surcharge branch
        // caps a newly ponded node at its rim (dynwave.c setNodeDepth, kept below); the unified
        // update does the same, and the next iteration ponds the node over its real area
        // (initNodeStates runs per iteration).
        if (can_pond && !is_ponded && y_new > full_depth) {
            y_new = full_depth + FUDGE;
        }
    } else {
        // =================================================================
        // Explicit (legacy) two-branch formulation
        // =================================================================

        // --- Non-surcharged path: depth change based on surface area ---
        // Also used if storage node is surcharged but has no connecting links,
        // and for DYNAMIC_SLOT in all cases (the slot's contribution to
        // surf_area handles the surcharge regime smoothly, no dQ/dH branch).
        if (!use_surcharge_dqdh || (is_storage && xnode_.sumdqdh[ui] == 0.0)) {

            double dy = dV / surf_area;
            y_new = y_old + dy;

            // A slot-sealed junction (see slot_sealed above): Newton step on
            // R(y) = As·(y − y_old) − dV(y), dR/dy = As + 0.5·dt·Σdq/dh. Its fixed point books
            // exactly the water that moved the node (Lean: slotNewton_fixed_iff), and the dq/dh
            // term keeps it bounded as As vanishes, the job the floor did. Like EXTRAN's
            // surcharge branch, the step is taken from y_last and not under-relaxed: relaxing it
            // halved each correction and left the #245 three-pipe deck 1.11 % unconverged (0.16 %
            // stock) and its surcharged-orifice deck at 1.67 % continuity error (0.066 % stock).
            bool newton_step = false;
            if (slot_sealed) {
                const double as = std::max(xnode_.new_surf_area[ui], 0.0);
                const double jac = as + slotSlope(ui) + 0.5 * dt * xnode_.sumdqdh[ui];
                // A junction with no slot at all (only orifices, weirs, pumps or open
                // channels) stores nothing above the crown, and taking its head to
                // equilibrium lets it hand back water it never held: keep the stock rule.
                if (as > 0.0 && jac > 0.0) {
                    newton_step = true;
                    // Adjoining sealed junctions took the step together
                    // (solveSlotSealedHeads, #387).
                    y_new = y_last + (ui < slot_solved_.size() && slot_solved_[ui] == 2
                                          ? slot_dy_[ui]
                                          : (dV - as * (y_last - y_old)) / jac);
                    // Below the crown the junction is no longer sealed: stop there, as
                    // EXTRAN's surcharge branch does, and let the next iteration's
                    // free-surface update take the node down.
                    if (y_new < yCrown)
                        y_new = yCrown - FUDGE;
                }
            }

            // A 2D-coupled junction can be a stiff node: its area is the links' ends and
            // MIN_SURFAREA below the rim and the mesh footprint it was given above it, and the
            // links' response ½·dt·Σdq/dh can exceed either (Rubinato's 0.045 m2 shaft cell behind
            // a 0.2 m stub: 19 times). The dV/A step from y_old then lands meters above the rim,
            // the rim cap below, the ponded floor and the surcharge branch throw the node across
            // its rim on every iteration, and a step that ends on a floored iterate commits the
            // stub flow of a head 0.7 m above the depth it books: S3 started dry below its stage
            // created 0.35 m3 (-15.7 %), and with the stage below the crown the node swung between
            // empty and its rim every step and lost 11 % (issue #328). Where the links' response
            // exceeds the area, take the Newton step on A·(y − y_old) = dV(y) with
            // dR/dy = A + ½·dt·Σdq/dh (the SEMI_IMPLICIT form, derived in the branch above),
            // unrelaxed like the slot-sealed step: the response in the denominator keeps it bounded
            // whatever the area, and its fixed point is the same. Only the links count: the 2D
            // exchange flow is a source held through the step, so its head sensitivity in sumdqdh
            // damps the Picard churn but answers no head change here, and a Newton step that
            // carried it converged at ratio G/(A + G) and stopped at the head tolerance a
            // millimeter short of the ledger's depth on every draining step (0.85 m after a
            // 40-minute drain of a ponded junction, whose exchange then drained water the ledger
            // never held). Where the area holds the links' response, legacy's step stays: its first
            // iterate already sits on the ledger's depth. An uncoupled node keeps legacy's step
            // (bit parity); a coupled storage node follows its two-area curve below; the surcharge
            // branch already divides by Σdq/dh.
            if (!is_storage && !newton_step && (ncls & kNodePondOpen)) {
                const double response = 0.5 * dt * (xnode_.sumdqdh[ui] - xnode_.coupling_dqdh[ui]);
                if (response > surf_area) {
                    newton_step = true;
                    y_new = y_last + (surf_area * (y_old - y_last) + dV) / (surf_area + response);
                }
            }

            // Save non-ponded surface area for use in surcharge algorithm
            if (!is_ponded) {
                xnode_.old_surf_area[ui] = surf_area;
            }

            // Apply under-relaxation to new depth estimate
            if (step > 0 && !newton_step) {
                y_new = (1.0 - omega) * y_last + omega * y_new;
            }

            // Don't allow a ponded node to drop much below full depth
            if (is_ponded && y_new < full_depth) {
                y_new = full_depth - FUDGE;
            }

            // A 2D-coupled node that reaches its rim within the step (from below the crown under
            // EXTRAN or TPA, from anywhere under DYNAMIC_SLOT, a storage node, which never
            // surcharges) was extrapolated over its below-rim area (the links' ends, MIN_SURFAREA,
            // a TPA slot, the chamber), not over its mesh footprint: the head lands meters above
            // the rim while the commit books only this step's net inflow as pond volume, and the
            // coupling exchange then spills a head the ledger never filled (the SEMI_IMPLICIT
            // branch above tells the Bellinge story). An uncoupled node keeps legacy's uncapped
            // crossing (dynwave.c setNodeDepth, bit parity).
            //
            // A coupled storage node books its shaft below the rim (its curve) and its pond above
            // it (old volume + dV), so its depth follows one two-area curve from y_old, in place
            // of the clamps above: below the rim the area of the last non-ponded iteration, above
            // it the pond plus the links' share of the node's surface area, on a non-ponded
            // iteration as on a ponded one. A step that starts at or below the rim fills the
            // shaft, then spreads the rest over the pond; one that starts above drains the pond,
            // then the shaft. Capped at the rim on the way up, the next iteration counted the node
            // as ponded and spread the whole step's inflow over the pond from below the rim (a
            // 0.045 m2 shaft draining a flooded floodplain, Rubinato S2_5, flipped across its rim
            // every step). Clamped at the rim +- FUDGE on a step that started above it, the node
            // booked pond water its depth did not show, and the next step that ended below the rim
            // booked the shaft from its depth and dropped it (issue #254: S4_1 at the default head
            // tolerance, its shaft held 28 mm above the rim, lost 22 % of its inflow). Counting
            // only the bare pond on a non-ponded iteration overshot the first iteration of every
            // crossing and the shaft swung across its rim (S4_1 -74 %). Giving it the depth its
            // ledger describes without the links' areas (rim + (V_old + dV - V_full) / pond) was
            // tried and rejected: the shaft's start-up inflow put the head meters up and the
            // iteration swung between empty and high. Bellinge 12 h EXPLICIT: TPA -1.83 %,
            // EXTRAN -1.33 %, inside the -1.71 to -2.01 % and -1.29 to -1.35 % the last digit of
            // its head tolerance moves the clamps' results.
            //
            // A coupled junction books nothing below its rim, so it is capped there like the
            // surcharge branch below; the next iteration ponds it over the footprint. Its ledger
            // depth (rim + dV / footprint) was tried and rejected: a deep manhole fills its shaft
            // below the rim with most of that dV, so the head overstated the pond (Bellinge
            // EXPLICIT TPA -15.1 % against -1.96 % with the cap).
            if (is_storage && can_pond && (ncls & kNodePondOpen)) {
                const double last_open = xnode_.old_surf_area[ui];
                const double a_below = is_ponded && last_open > 0.0 ? last_open : surf_area;
                const double a_above =
                    is_ponded
                        ? surf_area
                        : t.ponded_area +
                              std::max(0.0, surf_area - node::getSurfArea(nodes, node_idx, y_last,
                                                                          &ctx.tables, unit_sys_,
                                                                          &ctx.node_subtypes));
                double target;
                if (y_old <= full_depth) {
                    const double fill = (full_depth - y_old) * a_below;
                    target = dV > fill ? full_depth + (dV - fill) / a_above : y_old + dV / a_below;
                } else {
                    const double pond = (y_old - full_depth) * a_above;
                    target =
                        dV >= -pond ? y_old + dV / a_above : full_depth + (dV + pond) / a_below;
                }
                y_new = step > 0 ? (1.0 - omega) * y_last + omega * target : target;
            } else if (can_pond && !is_ponded && y_new > full_depth && (ncls & kNodePondOpen)) {
                y_new = full_depth + FUDGE;
            }
        }
        // --- Surcharged path: depth change based on dQ/dH (matching legacy) ---
        else {
            // Apply correction factor for upstream terminal nodes
            double corr = 1.0;
            if (t.degree < 0)
                corr = 0.6;

            // Allow surface area from last non-surcharged condition to influence
            // dqdh if depth is close to crown depth (smooth transition)
            double denom = xnode_.sumdqdh[ui];
            if (y_last < 1.25 * yCrown && yCrown > 0.0) {
                double f = (y_last - yCrown) / yCrown;
                denom += (xnode_.old_surf_area[ui] / dt - xnode_.sumdqdh[ui]) * std::exp(-15.0 * f);
            }

            // Compute new estimate of node depth
            double dy = 0.0;
            if (denom != 0.0) {
                dy = corr * dQ / denom;
            }
            y_new = y_last + dy;

            // Don't drop below crown
            if (y_new < yCrown)
                y_new = yCrown - FUDGE;

            // Don't allow a newly ponded node to rise much above full depth
            if (can_pond && y_new > full_depth) {
                y_new = full_depth + FUDGE;
            }
        }
    }

    // A3 parity term tracing for one node (SWMM_TRACE_NODE=<index>, first 64
    // invocations; format-matched to the legacy trace in dynwave.c).
    {
        static FILE* nf = nullptr;
        static long nf_target = -2;
        static long nf_skip = 0;
        static int nf_count = 0;
        if (nf_target == -2) {
            const char* p = std::getenv("SWMM_TRACE_NODE");
            const char* tr = openswmm::io::trace_env("SWMM_TRACE_RSTEP");
            const char* sk = std::getenv("SWMM_TRACE_SKIP");
            nf_target = -1;
            if (sk && *sk)
                nf_skip = std::atol(sk);
            if (p && *p && tr && *tr) {
                char fname[512];
                nf_target = std::atol(p);
                std::snprintf(fname, sizeof(fname), "%s.node%ld", tr, nf_target);
                nf = openswmm::io::fopen_write(fname, "w");
                if (nf)
                    std::fprintf(nf, "n,yOld,yLast,dQ,dV,surfArea,sumdqdh,surch,yNew\n");
            }
        }
        if (nf && node_idx == nf_target) {
            ++nf_count;
            if (nf_count > nf_skip && nf_count <= nf_skip + 128) {
                std::fprintf(nf, "%d,%a,%a,%a,%a,%a,%a,%d,%a\n", nf_count, y_old, y_last, dQ, dV,
                             surf_area, xnode_.sumdqdh[ui], is_surcharged ? 1 : 0, y_new);
                if (nf_count >= nf_skip + 128) {
                    std::fclose(nf);
                    nf = nullptr;
                }
            }
        }
    }

    // --- Commit the accepted candidate through the canonical routine ---
    // (bounds, flooding/ponding caps, overflow, volume, dYdT, depth/head).
    xnode_.depth_area[ui] = surf_area;
    commitNodeDepthState(ctx, node_idx, y_new, dV, dt);
}

// ============================================================================
// floodLimitDepth -- depth at which a node starts to flood
// ============================================================================
//
// A committed depth above this books overflow (or, where ponding is allowed,
// ponded volume) instead of storage. A sealed virtual junction never floods.

double DWSolver::floodLimitDepth(const SimulationContext& ctx, std::size_t ui) const {
    const NodeTile& t = node_tile_[ui];
    const uint8_t ncls = node_flags_[ui]; // step-constant classes, see node_flags_
    const bool is_inlet_node = (ncls & kNodeInlet) != 0;
    if (t.is_virtual != 0 && !is_inlet_node)
        return std::numeric_limits<double>::infinity();
    // PARITY dynwave.c setNodeDepth (#32): a street inlet's capture node never
    // floods; its water returns to the street through the inlet.
    if (ncls & kNodeCapture)
        return std::numeric_limits<double>::infinity();

    const bool can_pond = (ncls & kNodeMayPond) && (t.ponded_area > 0.0);

    // Plan D-E2: an inlet junction's flood threshold is the [INLET_JUNCTIONS]
    // MaxDepth token when one was supplied (carried on NodeData::rim_depth),
    // else the derived street y_full. Never below the derived depth, so a
    // rendering-only rim cannot make the node flood early.
    double y_max = t.full_depth;
    if (is_inlet_node && ctx.nodes.rim_depth[ui] > 0.0)
        y_max = std::max(y_max, ctx.nodes.rim_depth[ui]);
    if (!can_pond)
        y_max += t.sur_depth;
    return y_max;
}

// ============================================================================
// commitNodeDepthState -- canonical commit of an accepted node depth
// ============================================================================
//
// The ONLY place an accepted depth candidate becomes committed node state:
// the physical lower bound, the flooding/ponding upper cap, overflow, volume,
// dYdT (used by the CFL adaptive-timestep logic) and the depth/head pair are
// all derived here from the SAME candidate.
//
// Callers: setNodeDepth() for the ordinary Picard result, and the accepted-
// Anderson branch in updateNodeDepthsTeam(). Before this helper existed, the
// Anderson branch overwrote only depth and head, so an accepted mix on the
// FINAL Picard iteration left volume, overflow and dYdT describing the
// unmixed candidate — feeding inconsistent state into flooding totals, mass
// balance, next-step storage losses and the next adaptive routing step.
//
// With Anderson OFF (the default) the single call from setNodeDepth()
// performs the identical arithmetic the previously-inlined block did, in the
// same order — bit-exact with the prior behavior.

void DWSolver::commitNodeDepthState(SimulationContext& ctx, int node_idx, double y_new, double dV,
                                    double dt) {
    auto& nodes = ctx.nodes;
    auto ui = static_cast<std::size_t>(node_idx);
    const NodeTile& t = node_tile_[ui];
    const uint8_t ncls = node_flags_[ui]; // step-constant classes, see node_flags_
    if (!tpa_budget_dV_.empty())
        tpa_budget_dV_[ui] = dV;

    // --- Depth cannot be negative ---
    y_new = std::max(y_new, 0.0);

    // --- Inlet junction: virtual, but NOT sealed ---
    // An inlet junction sits on a street surface, so water above the section
    // leaves the corridor: it must flood (or pond) like an ordinary junction
    // rather than surcharge without bound. It keeps every other virtual-
    // junction property — the unfloored natural surface area and the
    // zero-storage head update in setNodeDepth still apply.
    // See plans/INLET_JUNCTION_IMPLEMENTATION_PLAN_2026-09-05.md §2.2.7.
    const bool is_inlet_node = (ncls & kNodeInlet) != 0;

    // --- Virtual junction: zero storage, no flooding by construction ---
    // The head may rise above the pipe crown without cap (surcharge is
    // expressed through the connecting conduits' slot/EXTRAN treatment,
    // like a sealed manhole); volume and overflow are identically zero.
    if (t.is_virtual != 0 && !is_inlet_node) {
        nodes.overflow[ui] = 0.0;
        nodes.volume[ui] = 0.0;
        if (dt > 0.0)
            xnode_.dYdT[ui] = std::fabs(y_new - nodes.old_depth[ui]) / dt;
        nodes.depth[ui] = y_new;
        nodes.head[ui] = t.invert_elev + y_new;
        return;
    }

    // --- Ponding eligibility (same rule as setNodeDepth's entry logic) ---
    const bool can_pond = (ncls & kNodeMayPond) && (t.ponded_area > 0.0);

    // --- Determine max non-flooded depth ---
    const double y_max = floodLimitDepth(ctx, ui);

    // --- Flooding logic (matching legacy getFloodedDepth) ---
    // Reset first so a re-commit (accepted Anderson mix after the raw Picard
    // commit) cannot inherit stale overflow from the earlier candidate.
    //
    // Volume is booked in the LEGACY convention (NodeTile::rpt_full_volume,
    // legacy Node.fullVolume): a junction's full volume is 0 unless it is a
    // Type-1 pump wet well, so a ponded junction carries only the water above
    // its rim — legacy max(oldVolume + dV, fullVolume) with fullVolume = 0 —
    // and a plain junction none. Booking MIN_SURFAREA*fullDepth here (the FV
    // mesh convention in full_volume) put every ponded junction's reported
    // volume, the routing mass balance's flooding gate and the control-rule /
    // quality node volume off by that amount (sampleram JCT-38: +50.26 ft3,
    // 4 ft * 12.566 ft2, from the first ponded step on).
    // SEMI_IMPLICIT stores water above the crown of a surcharged junction (Eq. 3-45 keeps the
    // conduits' crown-cutoff surface area there), which neither the junction (whose volume is
    // booked as zero, legacy) nor the full conduits hold. The junction books it in held_volume,
    // beside a volume kept exactly in the legacy convention (so no hydraulic reader sees it): while
    // surcharged below the rim, the step's storage the legacy volume does not take; at the rim,
    // what it held. Plain junctions only (no storage, chamber, wet well, LID or inlet node). The
    // explicit surcharge branch drives the net flow to zero instead.
    // Under a slot the conduits' volumes already book the slot water a surcharged junction's net
    // inflow fills; holding it at the node as well counted it twice (swmm6-lean S6-10).
    const bool holds_surcharge = node_continuity == NodeContinuity::SEMI_IMPLICIT &&
                                 ((surcharge_method != SurchargeMethod::SLOT &&
                                   surcharge_method != SurchargeMethod::DYNAMIC_SLOT) ||
                                  !(xnode_.new_surf_area[ui] > 0.0)) &&
                                 !t.is_storage && t.rpt_full_volume == 0.0 && t.y_crown > 0.0 &&
                                 (ncls & kNodeNoArea) && !is_inlet_node &&
                                 !(any_lid_active_ && lidnode::active(ctx, node_idx));
    nodes.overflow[ui] = 0.0;
    if (y_new > y_max) {
        if (!can_pond) {
            // Non-ponded flooding: cap at max, excess is overflow
            nodes.overflow[ui] = dV / dt;
            nodes.volume[ui] = t.rpt_full_volume;
            y_new = y_max;
        } else {
            // Ponded: volume can exceed full volume
            nodes.volume[ui] = std::max(nodes.old_volume[ui] + dV, t.rpt_full_volume);
            nodes.overflow[ui] =
                (nodes.volume[ui] - std::max(nodes.old_volume[ui], t.rpt_full_volume)) / dt;
        }
        if (nodes.overflow[ui] < FUDGE)
            nodes.overflow[ui] = 0.0;
    } else if (t.is_storage) {
        nodes.volume[ui] =
            node::getVolume(nodes, node_idx, y_new, &ctx.tables, unit_sys_, &ctx.node_subtypes);
    } else {
        // Legacy node_getVolume default branch: fullVolume * (depth / fullDepth)
        nodes.volume[ui] = (t.full_depth > 0.0) ? t.rpt_full_volume * (y_new / t.full_depth) : 0.0;
    }
    // Issue #272: a junction an open channel joins holds the water its depth update spread above
    // the channel's crown, over the same surface area; a flooded step's overflow is what that
    // volume did not take. PARITY dynwave.c setNodeDepth. SEMI_IMPLICIT books it in held_volume.
    if (t.open_crown && !holds_surcharge && t.y_crown > 0.0 &&
        !(can_pond && y_new > t.full_depth)) {
        const double above_old = std::max(0.0, nodes.old_depth[ui] - t.y_crown);
        const double above_new = std::max(0.0, y_new - t.y_crown);
        double v_new = 0.0;
        if (above_new > 0.0)
            v_new = std::max(0.0, nodes.old_volume[ui] +
                                      (above_new - above_old) * xnode_.depth_area[ui]);
        if (nodes.overflow[ui] > 0.0)
            nodes.overflow[ui] =
                std::max(0.0, nodes.overflow[ui] - (v_new - nodes.old_volume[ui]) / dt);
        nodes.volume[ui] = v_new;
    }
    // PARITY dynwave.c setNodeDepth (#32): a street inlet's capture node rises
    // above its rim without flooding, and the junction's volume curve stops at
    // the rim, so the water its depth update stored there (MIN_SURFAREA per
    // foot) is booked as volume. Unbooked, a capture node 8.6 ft over its rim
    // left 2.8 % of a run's inflow out of the routing balance. SEMI_IMPLICIT
    // books it in held_volume instead.
    if (y_new > t.full_depth && !t.is_storage && !holds_surcharge && (ncls & kNodeCapture) &&
        nodes.type[ui] == NodeType::JUNCTION)
        nodes.volume[ui] += (y_new - t.full_depth) * min_surf_area_;
    double held = 0.0;
    if (holds_surcharge && y_new > t.y_crown) {
        if (y_new >= y_max) {
            held = nodes.old_held_volume[ui]; // what it held when it reached the rim
        } else {
            // The step's net inflow less what the legacy volume took (a draining pond's water
            // is that volume's); on the step entering surcharge, its share above the crown.
            const double y_old = nodes.old_depth[ui];
            held = nodes.old_held_volume[ui] + nodes.old_volume[ui] + dV - nodes.volume[ui];
            if (!(y_old > t.y_crown))
                held = y_new > y_old ? held * (y_new - t.y_crown) / (y_new - y_old) : 0.0;
            held = std::max(held, 0.0);
        }
    }
    nodes.held_volume[ui] = held;

    // An inlet junction floods (above) but is still a zero-storage node: the
    // half-link surface area it carries is the continuity linearization of the
    // adjacent conduits, not storage of its own, and node::getVolume would
    // book the artificial MIN_SURFAREA junction volume the feature exists to
    // remove (VJ plan D3; inlet plan §2.2.7 "no MIN_SURFAREA floor").
    if (is_inlet_node)
        nodes.volume[ui] = 0.0;

    // --- Compute change in depth w.r.t. time (for CFL) ---
    if (dt > 0.0) {
        xnode_.dYdT[ui] = std::fabs(y_new - nodes.old_depth[ui]) / dt;
    }

    // --- Save new depth ---
    nodes.depth[ui] = y_new;
    nodes.head[ui] = t.invert_elev + y_new;
}

// ============================================================================
// getRoutingStep -- CFL-based adaptive timestep
// ============================================================================

double DWSolver::getRoutingStep(SimulationContext& ctx, double fixed_step, double courant_factor) {
    if (courant_factor <= 0.0)
        return fixed_step;
    // Legacy dynwave_getRoutingStep: fixed steps below MINTIMESTEP bypass the
    // variable-step machinery entirely.
    if (fixed_step < MIN_TIMESTEP)
        return fixed_step;

    // Effective minimum step — MINIMUM_STEP rounded up to a whole millisecond
    // (#283), then clamped as legacy dynwave_validate does: min(MinRouteStep,
    // RouteStep), then >= MINTIMESTEP, so the floor can never exceed the
    // user's fixed routing step.
    const double min_route_step =
        hydraulics::TimestepController::effective_minimum_step(ctx.options, fixed_step);

    // On first call (no flows yet), use minimum step (matching legacy line 201-204:
    // "if (VariableStep == 0.0) VariableStep = MinRouteStep").
    // Kept on purpose (issue #250): a network that starts surcharged at
    // zero-storage junctions (EXTRAN, TPA) spikes its head update at a 0.5 s
    // first step and the run carries a continuity error of several percent;
    // the manual tells users to set MINIMUM_STEP to a few seconds there.
    if (variable_step_ <= 0.0) {
        variable_step_ = min_route_step;
        return variable_step_;
    }

    double dt_min = fixed_step;
    int min_link = -1; // index of CFL-critical link
    int min_node = -1; // index of CFL-critical node

    // Link-based CFL (matching legacy getLinkStep with CourantFactor per-link)
    for (int j = 0; j < n_links_; ++j) {
        double t = getLinkStep(ctx, j);
        if (t <= 0.0 || t > 1.0e9)
            continue;
        // Apply Courant factor per-link (matching legacy dynwave.c line 856)
        t *= courant_factor;
        if (t < dt_min) {
            dt_min = t;
            min_link = j;
            min_node = -1;
        }
    }

    // Node-based CFL (matching legacy getNodeStep)
    for (int i = 0; i < n_nodes_; ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (ctx.nodes.type[ui] == NodeType::OUTFALL)
            continue;
        if (ctx.nodes.depth[ui] <= FUDGE)
            continue;

        // Skip nodes near or above crown elevation
        double yCrown = ctx.nodes.crown_elev[ui] - ctx.nodes.invert_elev[ui];
        if (ctx.nodes.depth[ui] + FUDGE >= yCrown)
            continue;

        double max_depth = yCrown * 0.25;
        if (max_depth < FUDGE)
            continue;

        double dYdT = xnode_.dYdT[ui];
        if (dYdT < FUDGE)
            continue;

        double t = max_depth / dYdT;
        if (t > 0.0 && t < dt_min) {
            dt_min = t;
            min_node = i;
            min_link = -1;
        }
    }

    // Virtual-junction pair check (plan §3.3): the fused-reach convective
    // coupling respects a local Courant condition Λ/(|v|+c) with the gravity
    // wave speed from the junction depth. In practice the per-link CFL checks
    // above dominate; this is a safety net for very short pair legs.
    for (const VJuncPair& p : vjunc_) {
        if (!p.through || p.lambda <= 0.0)
            continue;
        const auto uu = static_cast<std::size_t>(p.up_link);
        const double aj = area2_[uu];
        const double wj = width2_[uu];
        if (aj <= FUDGE || wj <= FUDGE)
            continue;
        const auto ucu = static_cast<std::size_t>(tile_uj_to_ci_[uu]);
        const double qU = ctx.links.flow[uu] / tile_barrels_d_[ucu];
        const double vmag = std::fabs(qU) / aj;
        const double c = std::sqrt(constants::GRAVITY * (aj / wj));
        if (vmag + c <= FUDGE)
            continue;
        double t = p.lambda / (vmag + c) * courant_factor;
        if (t > 0.0 && t < dt_min) {
            dt_min = t;
            min_node = p.node;
            min_link = -1;
        }
    }

    // Under EXPLICIT SLOT / DYNAMIC_SLOT / TPA surcharge, apply heuristic local stability
    // limit at nodes at/above crown (skipped under SEMI_IMPLICIT and on storageArea > 0)
    bool pressure_crit = false;
    if (tracksPressureStep()) {
        int press_node = min_node;
        const double t_press = getPressureStep(ctx, dt_min, courant_factor, press_node);
        if (t_press < dt_min) {
            dt_min = t_press;
            min_node = press_node;
            min_link = -1;
            pressure_crit = true;
        }
    }

    // Update critical element counters (matching legacy stats_updateCriticalTimeCount /
    // stats_updatePressureTimeCount)
    if (pressure_crit && min_node >= 0) {
        const auto un = static_cast<std::size_t>(min_node);
        if (un < ctx.nodes.stat_time_pressure_critical.size())
            ctx.nodes.stat_time_pressure_critical[un] += 1.0;
    } else if (min_node >= 0) {
        ctx.nodes.stat_time_courant_critical[static_cast<std::size_t>(min_node)] += 1.0;
    } else if (min_link >= 0) {
        ctx.links.stat_time_courant_critical[static_cast<std::size_t>(min_link)] += 1.0;
    }

    // Apply user's minimum step (MINIMUM_STEP clamped to the fixed routing
    // step per legacy dynwave_validate — see min_route_step above)
    const double min_step = min_route_step;
    const bool floored = dt_min < min_step;
    dt_min = std::max(dt_min, min_step);
    // Round down to whole milliseconds for deterministic behavior. The slack
    // keeps a step that already is a whole millisecond (a 1.001 s minimum)
    // from dropping to the millisecond below when 1000 * dt lands an ulp
    // under the integer (#283).
    dt_min = std::floor(1000.0 * dt_min + 1e-9) / 1000.0;

    // Temporary diagnostic (2026-07-29 Task 2, step-shrink investigation):
    // OPENSWMM_DT_TRACE=1 prints the governing constraint each routing step.
    static const bool dt_trace = [] {
        const char* s = std::getenv("OPENSWMM_DT_TRACE");
        return s && *s && *s != '0';
    }();
    if (dt_trace) {
        const char* gov = "fixed";
        const char* nm = "-";
        if (floored) {
            gov = "floor";
        } else if (pressure_crit && min_node >= 0) {
            gov = "pressure";
            nm = ctx.node_names.name_of(min_node).c_str();
        } else if (min_link >= 0) {
            gov = "link";
            nm = ctx.link_names.name_of(min_link).c_str();
        } else if (min_node >= 0) {
            gov = "node";
            nm = ctx.node_names.name_of(min_node).c_str();
        }
        std::fprintf(stderr, "[DT] t=%.3f dt=%.3f gov=%s name=%s\n", ctx.elapsed_ms / 1000.0,
                     dt_min, gov, nm);
    }
    return dt_min;
}

double DWSolver::getLinkStep(const SimulationContext& ctx, int link_idx) const {
    auto uj = static_cast<std::size_t>(link_idx);
    if (ctx.links.type[uj] != LinkType::CONDUIT)
        return 1.0e10;
    const auto& CD = ctx.link_subtypes.conduits;
    const auto ucr = static_cast<std::size_t>(ctx.link_subtypes.conduit_row(link_idx));

    // Match legacy getLinkStep (dynwave.c lines 846-856):
    // q = |newFlow| / barrels (per-barrel flow)
    int barrels = std::max(CD.barrels[ucr], 1);
    double q = std::fabs(ctx.links.flow[uj]) / static_cast<double>(barrels);
    if (q <= FUDGE)
        return 1.0e10;

    // Legacy: Conduit[k].a1 (midpoint area from solver, per barrel)
    double a = area_mid_[uj];
    if (a <= FUDGE)
        return 1.0e10;

    // legacy dynwave.c:900 scales by modLength / link_getLength(i) — the
    // denominator is the ROUTING length.
    double L = CD.true_length[ucr];
    if (L <= 0.0)
        L = CD.length[ucr];
    double modL = CD.mod_length[ucr];
    const double Lscale = (L > 0.0 && modL > 0.0) ? (modL / L) : 1.0;

    // ---- DPS-surcharged path: CFL against pressure celerity c_p = c_pT / P ----
    // The Froude-based factor below uses the gravity-wave celerity sqrt(g·D),
    // which underestimates the dominant signal speed once a pipe pressurizes.
    // Use c_p directly so the variable timestep tracks the actual pressure-wave
    // speed.  t = L / (|v| + c_p), then scale by modL/L for short/culvert links.
    if (surcharge_method == SurchargeMethod::DYNAMIC_SLOT && link_idx >= 0 &&
        static_cast<std::size_t>(link_idx) < tile_uj_to_ci_.size()) {
        int ci = tile_uj_to_ci_[uj];
        if (ci >= 0) {
            auto uci = static_cast<std::size_t>(ci);
            if (dps_.surcharged[uci] && L > 0.0) {
                // #144: conveyance area — the DPS slot stores, it does not
                // convey, so it must not dilute the advective signal speed.
                double v = q / conveyArea(a, ctx.links.xsect_a_full[uj]);
                double P = std::max(dps_.P[uci], 1.0);
                double c_p = dps_config_.c_pT / P; // pressure celerity
                double denom = std::fabs(v) + c_p;
                if (denom > 0.0)
                    return (L * Lscale) / denom;
            }
        }
    }

    double fr = froude_[uj];
    if (fr <= 0.01)
        return 1.0e10;

    // Legacy: t = newVolume / barrels / q
    double vol = ctx.links.volume[uj] / static_cast<double>(barrels);
    double t = vol / q;

    // PARITY: legacy getLinkStep's exact association (dynwave.c:897-901):
    //     t = t * Conduit[k].modLength / link_getLength(i);
    //     t = t * Link[i].froude / (1.0 + Link[i].froude) * CourantFactor;
    // i.e. (t*modL)/L and (t*Fr)/(1+Fr). Pre-forming modL/L or Fr/(1+Fr)
    // rounds differently — even (t*L)/L is not always t — and the step is
    // floored to whole milliseconds, so a few-ULP difference straddling a
    // millisecond boundary moves the step grid by 1 ms (user5-slot).
    if (L > 0.0 && modL > 0.0)
        t = t * modL / L;
    t = t * fr / (1.0 + fr); // Froude-based CFL factor
    return t;                // CourantFactor applied per-link in getRoutingStep
}

double DWSolver::getPressureStep(const SimulationContext& ctx, double t_min, double courant_factor,
                                 int& min_node) const {
    double t_node = t_min;
    if (last_step_ <= 0.0 || courant_factor <= 0.0)
        return t_node;
    constexpr double kBudgetCoeff = 5.0; // 0.5 * mu_target (mu_target = 10.0 < 12 < 18)

    for (int i = 0; i < n_nodes_; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.nodes.type[ui] == NodeType::OUTFALL || ctx.nodes.storage_area[ui] > 0.0)
            continue;
        const double y_crown = ctx.nodes.crown_elev[ui] - ctx.nodes.invert_elev[ui];
        if (y_crown <= FUDGE)
            continue;
        bool tpa_latched_node = false;
        if (surcharge_method == SurchargeMethod::TPA && !tpa_latch_.empty()) {
            for (int k = csr_row_[ui]; k < csr_row_[ui + 1]; ++k) {
                const int ci = tile_uj_to_ci_[static_cast<std::size_t>(csr_link_[k])];
                if (ci >= 0 && tpa_latch_[static_cast<std::size_t>(ci)] != 0) {
                    tpa_latched_node = true;
                    break;
                }
            }
        }
        if (ctx.nodes.depth[ui] + FUDGE < y_crown && !tpa_latched_node)
            continue;

        const double d_cond = xnode_.sumdqdh_cond[ui];
        const double d_reg = xnode_.sumdqdh_reg[ui];
        const double d_total = d_cond + d_reg;
        if (d_total <= 0.0)
            continue;

        const double area = std::max(xnode_.new_surf_area[ui], min_surf_area_);
        const double budget = kBudgetCoeff * area;

        double t;
        if (budget <= last_step_ * d_total) {
            // Shrinking or holding step: monotone bound valid for all friction
            t = budget / d_total;
        } else {
            // Growing step: solve (d_cond / last_step_) * t^2 + d_reg * t = budget
            const double a = d_cond / last_step_;
            const double disc = d_reg * d_reg + 4.0 * a * budget;
            t = 2.0 * budget / (d_reg + std::sqrt(disc));
        }

        if (t < t_node) {
            t_node = t;
            min_node = i;
        }
    }
    return t_node;
}

void DWSolver::rebuildPressureStepState(SimulationContext& ctx, double last_step) noexcept {
    last_step_ = (last_step > 0.0) ? last_step : 0.0;
    std::fill(xnode_.sumdqdh_cond.begin(), xnode_.sumdqdh_cond.end(), 0.0);
    std::fill(xnode_.sumdqdh_reg.begin(), xnode_.sumdqdh_reg.end(), 0.0);
    const auto un = static_cast<std::size_t>(n_nodes_);
    if (!tracksPressureStep() || xnode_.sumdqdh_cond.size() < un || xnode_.sumdqdh_reg.size() < un)
        return;

    std::vector<double> signed_1d_dqdh(un, 0.0);
    const auto& links = ctx.links;
    const auto& CD = ctx.link_subtypes.conduits;
    // Pass 1: conduits in ascending link order (identical per-node order to gatherConduitNodeFlows
    // CSR accumulation).
    for (int j = 0; j < n_links_; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const int ci = (uj < tile_uj_to_ci_.size()) ? tile_uj_to_ci_[uj] : -1;
        if (ci < 0)
            continue;
        const int n1 = links.node1[uj];
        const int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0)
            continue;
        const auto un1 = static_cast<std::size_t>(n1);
        const auto un2 = static_cast<std::size_t>(n2);
        const auto uci = static_cast<std::size_t>(ci);
        const auto ucr = static_cast<std::size_t>(tile_crow_[uci]);
        const double dqdh_val = dqdh_[uj];
        const double abs_dqdh = std::fabs(dqdh_val);
        signed_1d_dqdh[un1] += dqdh_val;
        signed_1d_dqdh[un2] += dqdh_val;
        if (CD.inlet_control[ucr] == 0) {
            xnode_.sumdqdh_cond[un1] += abs_dqdh;
            xnode_.sumdqdh_cond[un2] += abs_dqdh;
        } else {
            xnode_.sumdqdh_reg[un1] += abs_dqdh;
            xnode_.sumdqdh_reg[un2] += abs_dqdh;
        }
    }
    // Pass 2: non-conduit links (orifices, weirs, outlets, pumps) in ascending link order,
    // matching SWMMEngine::stepRouting()'s post-conduit scatter.
    for (int j = 0; j < n_links_; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const int ci = (uj < tile_uj_to_ci_.size()) ? tile_uj_to_ci_[uj] : -1;
        if (ci >= 0)
            continue;
        const int n1 = links.node1[uj];
        const int n2 = links.node2[uj];
        if (n1 < 0 || n2 < 0)
            continue;
        const auto un1 = static_cast<std::size_t>(n1);
        const auto un2 = static_cast<std::size_t>(n2);
        const double dqdh_val = links.dqdh[uj];
        const double abs_dqdh = std::fabs(dqdh_val);
        const int pr_t4 = ctx.link_subtypes.pump_row(j);
        const bool is_type4_pump =
            (links.type[uj] == LinkType::PUMP && pr_t4 >= 0 &&
             ctx.link_subtypes.pumps.curve_type[static_cast<std::size_t>(pr_t4)] == 4);
        signed_1d_dqdh[un1] += dqdh_val;
        xnode_.sumdqdh_reg[un1] += abs_dqdh;
        if (!is_type4_pump) {
            signed_1d_dqdh[un2] += dqdh_val;
            xnode_.sumdqdh_reg[un2] += abs_dqdh;
        }
    }
    // Recover any positive 2D or split coupling conductance carried in archived xnode_.sumdqdh.
    if (xnode_.sumdqdh.size() >= un) {
        for (std::size_t i = 0; i < un; ++i) {
            const double extra = xnode_.sumdqdh[i] - signed_1d_dqdh[i];
            const double tol = std::max(1.0e-12, 1.0e-11 * std::fabs(xnode_.sumdqdh[i]));
            if (extra > tol)
                xnode_.sumdqdh_reg[i] += extra;
        }
    }
    if (inlet_conductance_fn_) {
        try {
            inlet_conductance_fn_(ctx, [this](int node, double g) {
                if (node >= 0 && static_cast<std::size_t>(node) < xnode_.sumdqdh_reg.size())
                    xnode_.sumdqdh_reg[static_cast<std::size_t>(node)] += g;
            });
        } catch (...) {
            // noexcept contract: inlet conductance callback must not throw across restore
        }
    }
}

void DWSolver::accumulateLinkStepStats(SimulationContext& ctx, double dt, double fixed_step,
                                       double courant_factor) const {
    if (dt <= 0.0)
        return;
    const double cf = (courant_factor > 0.0) ? courant_factor : 1.0;
    auto& L = ctx.links;
    for (int j = 0; j < n_links_; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (L.type[uj] != LinkType::CONDUIT)
            continue;

        const auto n1 = static_cast<std::size_t>(L.node1[uj]);
        const auto n2 = static_cast<std::size_t>(L.node2[uj]);
        const bool c1 = node_tile_[n1].is_outfall || xnode_.converged[n1];
        const bool c2 = node_tile_[n2].is_outfall || xnode_.converged[n2];
        ++L.stat_conv_total[uj];
        if (c1 && c2)
            ++L.stat_conv_steps[uj];

        // No flow (getLinkStep's 1e10 sentinel): no CFL limit to sample.
        const double t = getLinkStep(ctx, j);
        if (t <= 0.0 || t > 1.0e9)
            continue;
        L.add_lstep_sample(j, std::min(t * cf, fixed_step), dt, fixed_step);
    }
}

} // namespace dynwave
} // namespace openswmm
