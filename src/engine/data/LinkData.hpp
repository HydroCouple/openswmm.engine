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
 * @file      LinkData.hpp
 * @brief     Structure-of-Arrays (SoA) storage for all link types.
 *
 * @details Replaces the global `Link[]` array and `TLink`/`TConduit`/`TPump`/
 *          `TWeir`/`TOrifice`/`TOutlet` structs from src/solver/objects.h.
 *
 * Link types:
 * - CONDUIT   — open/closed channel or pipe
 * - PUMP      — pump (fixed or variable speed)
 * - ORIFICE   — inline or side orifice
 * - WEIR      — transverse, side-flow, V-notch, or trapezoidal weir
 * - OUTLET    — flap gate or rating-curve outlet
 *
 * @see Legacy reference: src/solver/objects.h — TLink, TConduit, TPump, TWeir, TOrifice
 * @see Legacy reference: src/solver/globals.h — Link[], Nlinks[]
 * @ingroup engine_data
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_LINK_DATA_HPP
#define OPENSWMM_ENGINE_LINK_DATA_HPP

#include "SoaRow.hpp"

#include <vector>
#include <cstdint>
#include <string>
#include <algorithm>

namespace openswmm {

// ============================================================================
// Link type enumerations
// ============================================================================

/**
 * @brief Link type codes.
 * @see Legacy: LinkType in src/solver/enums.h
 */
enum class LinkType : int8_t { CONDUIT = 0, PUMP = 1, ORIFICE = 2, WEIR = 3, OUTLET = 4 };

/**
 * @brief Conduit cross-section shape code.
 * @see Legacy: XsectType in src/solver/enums.h
 */
enum class XsectShape : int16_t {
    CIRCULAR = 0,
    FILLED_CIRCULAR = 1,
    RECT_CLOSED = 2,
    RECT_OPEN = 3,
    TRAPEZOIDAL = 4,
    TRIANGULAR = 5,
    PARABOLIC = 6,
    POWER = 7,
    MODBASKETHANDLE = 8,
    EGGSHAPED = 9,
    HORSESHOE = 10,
    GOTHIC = 11,
    CATENARY = 12,
    SEMIELLIPTICAL = 13,
    BASKETHANDLE = 14,
    SEMICIRCULAR = 15,
    RECT_TRIANG = 16,   ///< Rectangular-triangular bottom
    RECT_ROUND = 17,    ///< Rectangular-round bottom
    HORIZ_ELLIPSE = 18, ///< Horizontal elliptical pipe
    VERT_ELLIPSE = 19,  ///< Vertical elliptical pipe
    ARCH = 20,          ///< Arch pipe
    IRREGULAR = 21,     ///< User-supplied shape curve
    CUSTOM = 22,        ///< Shape from CURVE_SHAPE table
    FORCE_MAIN = 23,    ///< Circular force main (Hazen-Williams or D-W)
    STREET_XSECT = 24,  ///< Street cross-section
    DUMMY = 25,         ///< Dummy (no geometry)
    POLYGON = 26        ///< Arc/line boundary from a [CURVES] XPOLYGON entry
};

/**
 * @brief Link flow state.
 * @see Legacy: FlowClass in src/solver/enums.h
 */
enum class FlowClass : int8_t {
    DRY = 0,
    UP_DRY = 1,
    DN_DRY = 2,
    SUBCRITICAL = 3,
    SUPERCRITICAL = 4,
    UP_CRITICAL = 5,
    DN_CRITICAL = 6
};

// ============================================================================
// LinkData — SoA layout
// ============================================================================

/**
 * @brief Structure-of-Arrays storage for all links.
 *
 * @details All arrays indexed by link index [0, count).
 *          Use SimulationContext::link_names to translate name → index.
 *
 * @ingroup engine_data
 */
struct LinkData {

    // -----------------------------------------------------------------------
    // Static connectivity — set at parse time
    // -----------------------------------------------------------------------

    /** @brief Link type. */
    std::vector<LinkType> type;

    /**
     * @brief Upstream node index.
     * @see Legacy: Link[i].node1
     */
    std::vector<int> node1;

    /**
     * @brief Downstream node index.
     * @see Legacy: Link[i].node2
     */
    std::vector<int> node2;

    /**
     * @brief Link offset at upstream node (project length units above invert).
     * @see Legacy: Link[i].offset1
     */
    std::vector<double> offset1;

    /**
     * @brief Link offset at downstream node.
     * @see Legacy: Link[i].offset2
     */
    std::vector<double> offset2;

    /**
     * @brief Initial flow rate (project flow units).
     * @see Legacy: Link[i].q0
     */
    std::vector<double> q0;

    /**
     * @brief Maximum allowable flow rate (project flow units, 0 = unlimited).
     * @see Legacy: Link[i].qLimit
     */
    std::vector<double> q_limit;

    // -----------------------------------------------------------------------
    // Conduit-specific properties (valid when type[i] == CONDUIT)
    // -----------------------------------------------------------------------

    /** @brief Cross-section shape. */
    std::vector<XsectShape> xsect_shape;

    /** @brief Full depth of cross-section (project length units). */
    std::vector<double> xsect_y_full;

    /** @brief Full-flow area of cross-section (sq project length units). */
    std::vector<double> xsect_a_full;

    /** @brief Full hydraulic width of cross-section. */
    std::vector<double> xsect_w_max;

    /**
     * @brief Raw [XSECTIONS] geometry parameters as supplied (display units),
     *        retained purely for lossless serialization.
     * @details The computational fields above (@ref xsect_y_full, @ref
     *          xsect_w_max, @ref xsect_a_full, @ref xsect_y_bot, @ref
     *          xsect_r_bot) are overwritten with derived geometry during
     *          initialization (e.g. for a trapezoid @ref xsect_w_max becomes
     *          the TOP width, discarding the input bottom width and side
     *          slopes), so they cannot reproduce the original Geom1–Geom4.
     *          These mirror the four columns exactly so swmm_model_write and
     *          swmm_link_get_xsect can round-trip them.  @c xsect_geom1 == 0
     *          marks "not populated" (e.g. objects built by readers that do
     *          not set these), in which case writers fall back to the derived
     *          fields.  Set by swmm_link_set_xsect and the [XSECTIONS] parser.
     */
    std::vector<double> xsect_geom1;
    std::vector<double> xsect_geom2;
    std::vector<double> xsect_geom3;
    std::vector<double> xsect_geom4;

    /**
     * @brief Shape curve index (for IRREGULAR / CUSTOM shapes).
     * @details -1 for standard shapes.
     */
    std::vector<int> xsect_curve;

    /**
     * @brief Index into SimulationContext::cheb_sections, or -1.
     * @details Set for every POLYGON link (always) and, under `[OPTIONS]
     *          XSECT_GEOMETRY EXACT`, for CIRCULAR and FORCE_MAIN conduits,
     *          which are rebuilt as a true circle — see PostParseResolver's
     *          boundary-reconstruction pass. A link with `xsect_cheb_idx >= 0` evaluates entirely
     *          through the Chebyshev path (XSectParams::cheb), bypassing the
     *          legacy per-shape table/formula dispatch regardless of
     *          @ref xsect_shape. Deliberately independent of @ref
     *          xsect_curve, which stays reserved for the transect-table
     *          index used by IRREGULAR/CUSTOM/STREET_XSECT.
     */
    std::vector<int> xsect_cheb_idx;

    // Phase 6: conduit-config fields (roughness, length, slope, mod_length,
    // barrels, beta, rough_factor, q_full, q_max) moved to ConduitData in
    // LinkSubtypes.hpp — the relational link side-tables are the single store.

    /**
     * @brief Full-pipe hydraulic radius.
     * @see Legacy: Link[j].xsect.rFull
     */
    std::vector<double> xsect_r_full;

    /**
     * @brief Full-pipe section factor.
     * @see Legacy: Link[j].xsect.sFull
     */
    std::vector<double> xsect_s_full;

    /**
     * @brief Maximum section factor (at depth of max conveyance).
     * @see Legacy: Link[j].xsect.sMax
     */
    std::vector<double> xsect_s_max;

    /**
     * @brief Bottom depth for FILLED_CIRCULAR, RECT_TRIANG, RECT_ROUND shapes.
     * @see Legacy: Link[j].xsect.yBot
     */
    std::vector<double> xsect_y_bot;

    /**
     * @brief Bottom area for FILLED_CIRCULAR, RECT_TRIANG shapes.
     * @see Legacy: Link[j].xsect.aBot
     */
    std::vector<double> xsect_a_bot;

    /**
     * @brief Multi-purpose shape param: side slope (RECT_TRIANG), C-factor (FORCE_MAIN),
     *        number of open sides (RECT_OPEN), etc.
     * @see Legacy: Link[j].xsect.sBot
     */
    std::vector<double> xsect_s_bot;

    /**
     * @brief Multi-purpose shape param: wall length (RECT_TRIANG), wetted perimeter (FILLED_CIRCULAR).
     * @see Legacy: Link[j].xsect.rBot
     */
    std::vector<double> xsect_r_bot;

    /**
     * @brief Depth at maximum width.
     * @see Legacy: Link[j].xsect.ywMax
     */
    std::vector<double> xsect_yw_max;

    /**
     * @brief Cached batch (XSectBatch) shape code, translated from XsectShape at init.
     * @details Avoids per-timestep translateShape() switch dispatch.
     *          Set once by Routing::init() or PostParseResolver.
     */
    std::vector<int> xsect_batch_shape;

    /**
     * @brief Current link setting (0-1 for pumps/orifices/weirs, 1.0 default for conduits).
     * @see Legacy: Link[j].setting
     */
    std::vector<double> setting;

    /**
     * @brief Target setting from control rules.
     * @see Legacy: Link[j].targetSetting
     */
    std::vector<double> target_setting;

    /**
     * @brief Absolute date (decimal days) when target_setting last crossed
     *        an open<->closed boundary. Consulted by the control engine for
     *        LINK_TIMEOPEN / LINK_TIMECLOSED premises. Updated by the
     *        routing layer (SWMMEngine::stepRouting) only on open<->closed
     *        transitions, matching legacy routing.c:295-299.
     * @see Legacy: Link[j].timeLastSet
     */
    std::vector<double> time_last_set;

    /**
     * @brief Flow direction: +1 = node1→node2, -1 = reversed.
     * @see Legacy: Link[j].direction
     */
    std::vector<int> direction;

    // -----------------------------------------------------------------------
    // Pump-specific properties (valid when type[i] == PUMP)
    // -----------------------------------------------------------------------

    // Phase 6: pump-config fields (pump_curve, pump_init_state, pump_startup,
    // pump_shutoff, pump_curve_type) moved to PumpData in LinkSubtypes.hpp.
    // pump_curve_name stays on base (shared with outlet/conduit-IRREGULAR).

    /** @brief Pump curve name (for deferred resolution). */
    std::vector<std::string> pump_curve_name;

    // -----------------------------------------------------------------------
    // Conduit loss coefficients
    // -----------------------------------------------------------------------

    // Phase 6: conduit loss/seep/culvert + per-step state (loss_inlet,
    // loss_outlet, loss_avg, seep_rate, evap_loss_rate, seep_loss_rate,
    // culvert_code, normal_flow_limited, inlet_control) moved to ConduitData.
    // has_flap_gate and dqdh stay on base (shared / multi-owner).

    /** @brief Flap gate on this conduit (uint8_t: 0=no, 1=yes). @see Legacy: Link[j].hasFlapGate */
    std::vector<uint8_t> has_flap_gate;

    /**
     * @brief Derivative dQ/dH for inlet-controlled culvert flow.
     * @see Legacy: Link[j].dqdh
     */
    std::vector<double> dqdh;

    // -----------------------------------------------------------------------
    // Weir / Orifice / Outlet — shared geometric properties
    // -----------------------------------------------------------------------

    // Phase 6: weir/orifice/outlet config (crest_height, cd, param1, param2,
    // orate) moved to OrificeData/WeirData/OutletData in LinkSubtypes.hpp.

    // -----------------------------------------------------------------------
    // State variables — updated each timestep
    // -----------------------------------------------------------------------

    /**
     * @brief Current flow rate (project flow units, +ve = node1→node2).
     * @see Legacy: Link[i].newFlow
     */
    std::vector<double> flow;

    /// Kinematic-wave accepted upstream flow, all barrels (cfs). Published
    /// by each hydraulic solve before transport; not persisted in hotstarts.
    std::vector<double> kw_inflow;

    /**
     * @brief Current water depth at midpoint (project length units).
     * @see Legacy: Link[i].newDepth
     */
    std::vector<double> depth;

    /**
     * @brief Current full-flow volume (project volume units).
     * @see Legacy: Link[i].newVolume
     */
    std::vector<double> volume;

    /**
     * @brief Portion of `volume` held in the Preissmann slot (ft³).
     * @details FV routing only — `Σ max(0, cell_a − a_crown)·dx` per conduit
     *          (Router::publishFv). Always a subset of `volume`; stays 0.0
     *          under the dynamic-wave router and below the pipe crown. No
     *          legacy counterpart: legacy never separates slot storage.
     */
    std::vector<double> slot_volume;

    // Slot-storage share statistics (FV slot program R0). All stay 0.0
    // under the dynamic-wave router. The share of a link at an instant is
    // slot_volume/volume; the run-level share is the ratio of the two
    // time integrals below, never an average of instantaneous ratios.

    /** @brief ∫ slot_volume dt over the run (ft³·s). */
    std::vector<double> stat_slot_vol_dt;
    /** @brief ∫ volume dt over the run (ft³·s) — the share denominator. */
    std::vector<double> stat_vol_dt;
    /** @brief Peak instantaneous slot share (slot_volume/volume, 0..1). */
    std::vector<double> stat_peak_slot_share;
    /** @brief Time (s) the instantaneous slot share exceeded 1 %. */
    std::vector<double> stat_time_slot_above;

    /**
     * @brief Current froude number (absolute).
     * @see Legacy: Link[i].froude
     */
    std::vector<double> froude;

    /** @brief Current flow class (DRY, SUBCRITICAL, etc.). */
    std::vector<FlowClass> flow_class;

    /** @brief True if the link is closed by a control rule (uint8_t: 0=no, 1=yes). */
    std::vector<uint8_t> is_closed;

    // Phase 6: full_state (per-step up/down full bitmask) moved to ConduitData.

    // -----------------------------------------------------------------------
    // Previous-step state
    // -----------------------------------------------------------------------

    /** @brief Flow at the previous timestep. */
    std::vector<double> old_flow;

    /** @brief Depth at the previous timestep. */
    std::vector<double> old_depth;

    /** @brief Volume at the previous timestep. */
    std::vector<double> old_volume;

    // -----------------------------------------------------------------------
    // Per-link quality state — flat 2D: [link * n_pollutants + pollutant]
    // -----------------------------------------------------------------------

    /**
     * @brief Current quality concentration in each link.
     * @details Size = n_links * n_pollutants.
     * @see Legacy: Link[i].newQual[]
     */
    std::vector<double> conc;

    /** @brief Previous-step quality in each link. */
    std::vector<double> conc_old;

    /** @brief Number of pollutants in the quality arrays. */
    int conc_n_pollutants = 0;

    // -----------------------------------------------------------------------
    // Per-object INP comment
    // -----------------------------------------------------------------------

    /**
     * @brief Object comment from the INP file (';'-prefixed lines immediately
     *        above this link's data row), joined by literal "\\n".
     *        Empty string means no comment.
     */
    std::vector<std::string> comments;

    /**
     * @brief Per-object tag from the INP `[TAGS]` section.
     *
     * @details Free-form string label. Index-keyed so `swmm_link_rename`
     *          keeps the tag attached.
     */
    std::vector<std::string> tags;

    // -----------------------------------------------------------------------
    // Report flag — per-object output filter
    // -----------------------------------------------------------------------

    /** @brief Whether this link is included in report/output (0=no, 1=yes).
     *  @see Legacy: Link[j].rptFlag */
    std::vector<char> rpt_flag;

    // -----------------------------------------------------------------------
    // Cumulative statistics
    // -----------------------------------------------------------------------

    /**
     * @brief Total volume conveyed by this link (project volume units).
     * @see Legacy: LinkStats[i].volFlow
     */
    std::vector<double> stat_vol_flow;

    /**
     * @brief Maximum reported flow rate (project flow units).
     * @see Legacy: LinkStats[i].maxFlow
     */
    std::vector<double> stat_max_flow;

    /**
     * @brief Maximum reported flow velocity (project length/time units).
     * @see Legacy: LinkStats[i].maxVeloc
     */
    std::vector<double> stat_max_veloc;

    /**
     * @brief Maximum reported filling ratio (depth / full depth).
     * @see Legacy: LinkStats[i].maxFroude
     */
    std::vector<double> stat_max_filling;

    /**
     * @brief Total duration of surcharge (seconds).
     * @see Legacy: LinkStats[i].timeSurcharged
     */
    std::vector<double> stat_time_surcharged;

    /**
     * @brief Per-link flow classification step counts.
     * @details Flat 2D: [link * N_FLOW_CLASSES + class], where N_FLOW_CLASSES = 7.
     *          Indexed by FlowClass enum (DRY=0..DN_CRITICAL=6).
     * @see Legacy: LinkStats[i].timeInFlowClass[]
     */
    static constexpr int N_FLOW_CLASSES = 7;
    std::vector<double> stat_flow_class; ///< Seconds in each flow class (legacy timeInFlowClass)
    std::vector<double> stat_norm_ltd;   ///< Seconds normal-flow limited (legacy timeNormalFlow)
    std::vector<double> stat_inlet_ctrl; ///< Seconds under inlet control (legacy timeInletControl)

    /// Date/time when maximum flow occurred (OADate (days since 12/30/1899)).
    /// @see Legacy: LinkStats[i].maxFlowDate
    std::vector<double> stat_max_flow_date;

    /// Time of upstream surcharge (seconds).
    /// @see Legacy: LinkStats[i].timeFullUpstream
    std::vector<double> stat_time_full_upstream;

    /// Time of downstream surcharge (seconds).
    /// @see Legacy: LinkStats[i].timeFullDnstream
    std::vector<double> stat_time_full_dnstream;

    /// Time flowing at or above full normal flow (seconds).
    /// @see Legacy: LinkStats[i].timeFullFlow
    std::vector<double> stat_time_full_both;

    /// Time above full normal flow (seconds).
    /// @see Legacy: LinkStats[i].timeCapacityLimited
    std::vector<double> stat_time_capacity_limited;

    /**
     * @brief Cumulative pollutant loads transported through each link.
     * @details Flat 2D: [link * n_pollutants + p].
     *          Resized by resize_loads() after pollutant count is known.
     * @see Legacy: Link[i].totalLoad[p]
     */
    std::vector<double> stat_total_load;
    int stat_n_pollutants = 0;

    // -----------------------------------------------------------------------
    // Pump utilization statistics (valid when type[i] == PUMP)
    // -----------------------------------------------------------------------

    /** @brief Number of pump on→off + off→on transitions per pump. */
    std::vector<int> stat_pump_cycles;

    /** @brief Time pump was running (seconds). */
    std::vector<double> stat_pump_on_time;

    /** @brief Total volume pumped (ft³). */
    std::vector<double> stat_pump_volume;

    /**
     * @brief Total pump energy consumed (kWh).
     * @see Legacy PumpStats[].energy, computed as link_getPower(j) * dt / 3600
     *      where link_getPower = |dh| * |q| / 8.814 * KWperHP.
     */
    std::vector<double> stat_pump_energy;
    std::vector<double>
        stat_pump_sum_flow; ///< Sum of active-period flows for legacy arithmetic mean (CFS).
    std::vector<long> stat_pump_periods;          ///< Count of active routing periods.
    std::vector<double> stat_pump_off_curve_low;  ///< Active seconds below the pump curve range.
    std::vector<double> stat_pump_off_curve_high; ///< Active seconds above the pump curve range.

    /** @brief Previous pump state for cycle detection (true = on). */
    std::vector<bool> stat_pump_was_on;

    /**
     * @brief Count of flow direction reversals per link.
     * @details Incremented when the sign of (newFlow - oldFlow) reverses and
     *          the magnitude exceeds 0.001 (matching legacy
     *          LinkStats[i].flowTurns).
     * @see Legacy: stats_updateLinkStats()
     */
    std::vector<long> stat_flow_turns;

    /**
     * @brief Sign of previous flow change for flow-turn detection.
     * @details +1 or -1 indicating the sign of (newFlow - oldFlow) at the
     *          previous routing step (matching legacy LinkStats[i].flowTurnSign).
     * @see Legacy: stats_updateLinkStats()
     */
    std::vector<int> stat_flow_turn_sign;

    /**
     * @brief CFL time-step critical count per link.
     * @details Incremented when the link's CFL condition produces the smallest
     *          adaptive timestep (matching legacy LinkStats[i].timeCourantCritical).
     * @see Legacy: stats_updateCriticalTimeCount()
     */
    std::vector<double> stat_time_courant_critical;

    // -----------------------------------------------------------------------
    // Conduit time step summary ([REPORT] LINK_STEPS; accumulated only when
    // that option is on). Durations are simulated seconds; steps are seconds.
    // DW: the CFL step the conduit allows; FV: the local step it took.
    // -----------------------------------------------------------------------

    /** @brief Number of log2 step bins: (RS/2,RS], (RS/4,RS/2], ..., (0,RS/16]. */
    static constexpr int N_LSTEP_BINS = 5;

    std::vector<double> stat_lstep_min;      ///< Smallest local step (0 = no sample)
    std::vector<double> stat_lstep_max;      ///< Largest local step
    std::vector<double> stat_lstep_dt_time;  ///< Sum of step * duration
    std::vector<double> stat_lstep_time;     ///< Sum of duration
    std::vector<double> stat_lstep_bin_time; ///< Flat 2D [link * N_LSTEP_BINS + bin], duration
    std::vector<long> stat_conv_steps;       ///< DW steps with both end nodes converged
    std::vector<long> stat_conv_total;       ///< DW steps sampled for convergence

    /**
     * @brief Classify a local routing duration into five relative log2 bins.
     *
     * No validation; values above rs also enter bin zero, and nonpositive steps fall into the last bin
     * for positive rs.
     *
     * @param[in] dt Local step in seconds; expected finite positive.
     * @param[in] rs Reference routing step in seconds; expected finite positive.
     * @return Bin 0..N_LSTEP_BINS-1; ties at rs/2^k enter the smaller-step bin.
     */
    static int lstep_bin(double dt, double rs) noexcept {
        int b = 0;
        double edge = 0.5 * rs;
        while (b < N_LSTEP_BINS - 1 && dt <= edge) {
            ++b;
            edge *= 0.5;
        }
        return b;
    }

    /**
     * @brief Accumulate one link-local step sample weighted by simulated duration.
     *
     * Updates min/max, sum(dt*dur), sum(dur) and duration in one log2 bin. No bounds, finite-value or
     * report-option check.
     *
     * @param[in] j Existing link index with all local-step statistic arrays allocated/aligned.
     * @param[in] dt Local time-step duration in seconds; caller supplies finite positive input.
     * @param[in] dur Simulated time represented by this sample in seconds; caller supplies finite
     *     nonnegative input.
     * @param[in] rs Positive reference routing step in seconds for histogram binning.
     */
    void add_lstep_sample(int j, double dt, double dur, double rs) noexcept {
        const auto u = static_cast<std::size_t>(j);
        if (stat_lstep_time[u] <= 0.0 || dt < stat_lstep_min[u])
            stat_lstep_min[u] = dt;
        if (dt > stat_lstep_max[u])
            stat_lstep_max[u] = dt;
        stat_lstep_dt_time[u] += dt * dur;
        stat_lstep_time[u] += dur;
        stat_lstep_bin_time[u * N_LSTEP_BINS + static_cast<std::size_t>(lstep_bin(dt, rs))] += dur;
    }

    // -----------------------------------------------------------------------
    // Capacity management
    // -----------------------------------------------------------------------

    /**
     * @brief Count link rows from the type column.
     * @return type.size() converted to int; does not inspect names, subtype stores or parallel-column
     *     alignment.
     */
    int count() const noexcept { return static_cast<int>(type.size()); }

    /**
     * @brief Replace the base link store with a requested row count.
     *
     * Replaces base-link geometry/state/statistic columns with defaults: CONDUIT, CIRCULAR, unresolved
     * end nodes/curve, setting/target=1 and direction=1. pump_curve_name uses resize and preserves its
     * retained prefix; concentration and pollutant load matrices require separate sizing. Names,
     * subtype rows and spatial geometry are external. Independent assignments can fail without
     * rollback; borrowed elements may be invalidated.
     *
     * @param[in] n Nonnegative row count; unchecked conversion to size_t, with valid size products for
     *     flat statistics.
     */
    void resize(int n) {
        const auto un = static_cast<std::size_t>(n);

        type.assign(un, LinkType::CONDUIT);
        node1.assign(un, -1);
        node2.assign(un, -1);
        offset1.assign(un, 0.0);
        offset2.assign(un, 0.0);
        q0.assign(un, 0.0);
        q_limit.assign(un, 0.0);

        xsect_shape.assign(un, XsectShape::CIRCULAR);
        xsect_y_full.assign(un, 0.0);
        xsect_a_full.assign(un, 0.0);
        xsect_w_max.assign(un, 0.0);
        xsect_geom1.assign(un, 0.0);
        xsect_geom2.assign(un, 0.0);
        xsect_geom3.assign(un, 0.0);
        xsect_geom4.assign(un, 0.0);
        xsect_curve.assign(un, -1);
        xsect_cheb_idx.assign(un, -1);
        xsect_r_full.assign(un, 0.0);
        xsect_s_full.assign(un, 0.0);
        xsect_s_max.assign(un, 0.0);
        xsect_y_bot.assign(un, 0.0);
        xsect_a_bot.assign(un, 0.0);
        xsect_s_bot.assign(un, 0.0);
        xsect_r_bot.assign(un, 0.0);
        xsect_yw_max.assign(un, 0.0);
        xsect_batch_shape.assign(un, 0);
        setting.assign(un, 1.0);
        target_setting.assign(un, 1.0);
        time_last_set.assign(un, 0.0);
        direction.assign(un, 1);

        has_flap_gate.assign(un, 0);
        dqdh.assign(un, 0.0);
        pump_curve_name.resize(un);

        flow.assign(un, 0.0);
        kw_inflow.assign(un, 0.0);
        depth.assign(un, 0.0);
        volume.assign(un, 0.0);
        slot_volume.assign(un, 0.0);
        stat_slot_vol_dt.assign(un, 0.0);
        stat_vol_dt.assign(un, 0.0);
        stat_peak_slot_share.assign(un, 0.0);
        stat_time_slot_above.assign(un, 0.0);
        froude.assign(un, 0.0);
        flow_class.assign(un, FlowClass::DRY);
        is_closed.assign(un, 0);
        old_flow.assign(un, 0.0);
        old_depth.assign(un, 0.0);
        old_volume.assign(un, 0.0);

        comments.assign(un, std::string{});
        tags.assign(un, std::string{});

        rpt_flag.assign(un, 0);

        stat_vol_flow.assign(un, 0.0);
        stat_max_flow.assign(un, 0.0);
        stat_max_veloc.assign(un, 0.0);
        stat_max_filling.assign(un, 0.0);
        stat_time_surcharged.assign(un, 0.0);
        stat_flow_class.assign(un * N_FLOW_CLASSES, 0.0);
        stat_norm_ltd.assign(un, 0.0);
        stat_inlet_ctrl.assign(un, 0.0);
        stat_max_flow_date.assign(un, 0.0);
        stat_time_full_upstream.assign(un, 0.0);
        stat_time_full_dnstream.assign(un, 0.0);
        stat_time_full_both.assign(un, 0.0);
        stat_time_capacity_limited.assign(un, 0.0);
        stat_pump_cycles.assign(un, 0);
        stat_pump_on_time.assign(un, 0.0);
        stat_pump_volume.assign(un, 0.0);
        stat_pump_energy.assign(un, 0.0);
        stat_pump_off_curve_high.assign(un, 0.0);
        stat_pump_off_curve_low.assign(un, 0.0);
        stat_pump_periods.assign(un, 0.0);
        stat_pump_sum_flow.assign(un, 0.0);
        stat_pump_was_on.assign(un, false);
        stat_flow_turns.assign(un, 0L);
        stat_flow_turn_sign.assign(un, 0);
        stat_time_courant_critical.assign(un, 0.0);
        stat_lstep_min.assign(un, 0.0);
        stat_lstep_max.assign(un, 0.0);
        stat_lstep_dt_time.assign(un, 0.0);
        stat_lstep_time.assign(un, 0.0);
        stat_lstep_bin_time.assign(un * N_LSTEP_BINS, 0.0);
        stat_conv_steps.assign(un, 0L);
        stat_conv_total.assign(un, 0L);
    }

    /**
     * @brief Extend base link columns while preserving existing prefixes.
     *
     * New rows use the corresponding resize() defaults. Does not grow flattened pollutant matrices,
     * name indexes, subtype stores or spatial arrays; caller resizes those separately. Requires
     * initially aligned columns and valid size products; allocation failure can interrupt extension.
     *
     * @param[in] n Requested total count; <=count() is a no-op, including negatives.
     */
    void grow_to(int n) {
        if (n <= count())
            return;
        const auto un = static_cast<std::size_t>(n);
        auto g = [&](auto& vec, auto def) { vec.resize(un, def); };
        g(type, LinkType::CONDUIT);
        g(node1, -1);
        g(node2, -1);
        g(offset1, 0.0);
        g(offset2, 0.0);
        g(q0, 0.0);
        g(q_limit, 0.0);
        g(xsect_shape, XsectShape::CIRCULAR);
        g(xsect_y_full, 0.0);
        g(xsect_a_full, 0.0);
        g(xsect_w_max, 0.0);
        g(xsect_geom1, 0.0);
        g(xsect_geom2, 0.0);
        g(xsect_geom3, 0.0);
        g(xsect_geom4, 0.0);
        g(xsect_curve, -1);
        g(xsect_cheb_idx, -1);
        g(xsect_r_full, 0.0);
        g(xsect_s_full, 0.0);
        g(xsect_s_max, 0.0);
        g(xsect_y_bot, 0.0);
        g(xsect_a_bot, 0.0);
        g(xsect_s_bot, 0.0);
        g(xsect_r_bot, 0.0);
        g(xsect_yw_max, 0.0);
        g(xsect_batch_shape, 0);
        g(setting, 1.0);
        g(target_setting, 1.0);
        g(time_last_set, 0.0);
        g(direction, 1);
        g(has_flap_gate, uint8_t{0});
        g(dqdh, 0.0);
        pump_curve_name.resize(un);
        g(flow, 0.0);
        g(depth, 0.0);
        g(volume, 0.0);
        g(slot_volume, 0.0);
        g(kw_inflow, 0.0);
        g(stat_slot_vol_dt, 0.0);
        g(stat_vol_dt, 0.0);
        g(stat_peak_slot_share, 0.0);
        g(stat_time_slot_above, 0.0);
        g(froude, 0.0);
        g(flow_class, FlowClass::DRY);
        g(is_closed, uint8_t{0});
        g(old_flow, 0.0);
        g(old_depth, 0.0);
        g(old_volume, 0.0);
        comments.resize(un, std::string{});
        tags.resize(un, std::string{});

        g(rpt_flag, static_cast<char>(0));
        g(stat_vol_flow, 0.0);
        g(stat_max_flow, 0.0);
        g(stat_max_veloc, 0.0);
        g(stat_max_filling, 0.0);
        g(stat_time_surcharged, 0.0);
        g(stat_max_flow_date, 0.0);
        g(stat_time_full_upstream, 0.0);
        g(stat_time_full_dnstream, 0.0);
        g(stat_time_full_both, 0.0);
        g(stat_time_capacity_limited, 0.0);
        g(stat_pump_cycles, 0);
        g(stat_pump_on_time, 0.0);
        g(stat_pump_volume, 0.0);
        g(stat_pump_energy, 0.0);
        g(stat_pump_off_curve_high, 0.0);
        g(stat_pump_off_curve_low, 0.0);
        g(stat_pump_periods, 0.0);
        g(stat_pump_sum_flow, 0.0);
        g(stat_pump_was_on, false);
        g(stat_flow_turns, 0L);
        g(stat_flow_turn_sign, 0);
        g(stat_time_courant_critical, 0.0);
        g(stat_lstep_min, 0.0);
        g(stat_lstep_max, 0.0);
        g(stat_lstep_dt_time, 0.0);
        g(stat_lstep_time, 0.0);
        g(stat_conv_steps, 0L);
        g(stat_conv_total, 0L);
        stat_lstep_bin_time.resize(un * N_LSTEP_BINS, 0.0);
        g(stat_norm_ltd, 0.0);
        g(stat_inlet_ctrl, 0.0);
        // stat_flow_class is flat 2D [n * N_FLOW_CLASSES]
        stat_flow_class.resize(un * N_FLOW_CLASSES, 0.0);
        // Note: conc, conc_old handled by resize_quality()
        // Note: stat_total_load handled by resize_loads()
    }

    /**
     * @brief Reserve capacity for `n` links without changing count().
     *
     * @details Parsing grows these arrays one row at a time via grow_to(),
     *          so each of the ~65 parallel vectors reallocates and copies
     *          O(log n) times over a section — the dominant memory traffic in
     *          handler dispatch on a large model.
     *
     *          This reserves capacity only. It deliberately does NOT resize:
     *          count() is the vector size, and PostParseResolver compares it
     *          against the final name count and calls resize() when they
     *          differ — a call with destructive assign semantics. Growing the
     *          SIZE speculatively here would trip that path and wipe parsed
     *          data. Capacity is invisible to all of it.
     *
     *          Over-reserving is harmless, so callers pass the section's row
     *          count as an upper bound.

     * @param[in] n Nonnegative target capacity for the base columns; flat-array products must fit size_t.
     * @note Capacity requests can allocate/throw and invalidate element references. They do not grow sizes or synchronize external name/spatial/subtype data.
     */
    void reserve_to(int n) {
        if (n <= 0)
            return;
        const auto un = static_cast<std::size_t>(n);
        if (type.capacity() >= un)
            return;
        auto r = [&](auto& vec) { vec.reserve(un); };
        r(type);
        r(node1);
        r(node2);
        r(offset1);
        r(offset2);
        r(q0);
        r(q_limit);
        r(xsect_shape);
        r(xsect_y_full);
        r(xsect_a_full);
        r(xsect_w_max);
        r(xsect_geom1);
        r(xsect_geom2);
        r(xsect_geom3);
        r(xsect_geom4);
        r(xsect_curve);
        r(xsect_cheb_idx);
        r(xsect_r_full);
        r(xsect_s_full);
        r(xsect_s_max);
        r(xsect_y_bot);
        r(xsect_a_bot);
        r(xsect_s_bot);
        r(xsect_r_bot);
        r(xsect_yw_max);
        r(xsect_batch_shape);
        r(setting);
        r(target_setting);
        r(time_last_set);
        r(direction);
        r(has_flap_gate);
        r(dqdh);
        r(flow);
        r(kw_inflow);
        r(depth);
        r(volume);
        r(froude);
        r(flow_class);
        r(is_closed);
        r(old_flow);
        r(old_depth);
        r(old_volume);
        r(rpt_flag);
        r(stat_vol_flow);
        r(stat_max_flow);
        r(stat_max_veloc);
        r(stat_max_filling);
        r(stat_time_surcharged);
        r(stat_max_flow_date);
        r(stat_time_full_upstream);
        r(stat_time_full_dnstream);
        r(stat_time_full_both);
        r(stat_time_capacity_limited);
        r(stat_pump_cycles);
        r(stat_pump_on_time);
        r(stat_pump_volume);
        r(stat_pump_energy);
        r(stat_pump_off_curve_high);
        r(stat_pump_off_curve_low);
        r(stat_pump_periods);
        r(stat_pump_sum_flow);
        r(stat_pump_was_on);
        r(stat_flow_turns);
        r(stat_flow_turn_sign);
        r(stat_time_courant_critical);
        r(stat_norm_ltd);
        r(stat_inlet_ctrl);
        r(pump_curve_name);
        r(comments);
        r(tags);
        r(stat_flow_class);
        r(stat_lstep_min);
        r(stat_lstep_max);
        r(stat_lstep_dt_time);
        r(stat_lstep_time);
        r(stat_conv_steps);
        r(stat_conv_total);
        stat_lstep_bin_time.reserve(un * N_LSTEP_BINS);
    }

    /**
     * @brief Call @p f with a pointer to every per-link column member.
     *
     * The one list of columns that erase_at, take_row and put_row share (see SoaRow.hpp). The
     * chunked columns (conc, conc_old, stat_flow_class, stat_total_load, stat_lstep_bin_time) hold
     * several cells per link and are handled by take_row and put_row.
     */
    template <class F> static void for_each_column(F&& f) {
        f(&LinkData::type);
        f(&LinkData::node1);
        f(&LinkData::node2);
        f(&LinkData::offset1);
        f(&LinkData::offset2);
        f(&LinkData::q0);
        f(&LinkData::q_limit);
        f(&LinkData::xsect_shape);
        f(&LinkData::xsect_y_full);
        f(&LinkData::xsect_a_full);
        f(&LinkData::xsect_w_max);
        f(&LinkData::xsect_geom1);
        f(&LinkData::xsect_geom2);
        f(&LinkData::xsect_geom3);
        f(&LinkData::xsect_geom4);
        f(&LinkData::xsect_curve);
        f(&LinkData::xsect_cheb_idx);
        f(&LinkData::xsect_r_full);
        f(&LinkData::xsect_s_full);
        f(&LinkData::xsect_s_max);
        f(&LinkData::xsect_y_bot);
        f(&LinkData::xsect_a_bot);
        f(&LinkData::xsect_s_bot);
        f(&LinkData::xsect_r_bot);
        f(&LinkData::xsect_yw_max);
        f(&LinkData::xsect_batch_shape);
        f(&LinkData::setting);
        f(&LinkData::target_setting);
        f(&LinkData::time_last_set);
        f(&LinkData::direction);
        f(&LinkData::pump_curve_name);
        f(&LinkData::has_flap_gate);
        f(&LinkData::dqdh);
        f(&LinkData::flow);
        f(&LinkData::kw_inflow);
        f(&LinkData::depth);
        f(&LinkData::volume);
        f(&LinkData::slot_volume);
        f(&LinkData::stat_slot_vol_dt);
        f(&LinkData::stat_vol_dt);
        f(&LinkData::stat_peak_slot_share);
        f(&LinkData::stat_time_slot_above);
        f(&LinkData::froude);
        f(&LinkData::flow_class);
        f(&LinkData::is_closed);
        f(&LinkData::old_flow);
        f(&LinkData::old_depth);
        f(&LinkData::old_volume);
        f(&LinkData::comments);
        f(&LinkData::tags);
        f(&LinkData::rpt_flag);
        f(&LinkData::stat_vol_flow);
        f(&LinkData::stat_max_flow);
        f(&LinkData::stat_max_veloc);
        f(&LinkData::stat_max_filling);
        f(&LinkData::stat_time_surcharged);
        f(&LinkData::stat_norm_ltd);
        f(&LinkData::stat_inlet_ctrl);
        f(&LinkData::stat_max_flow_date);
        f(&LinkData::stat_time_full_upstream);
        f(&LinkData::stat_time_full_dnstream);
        f(&LinkData::stat_time_full_both);
        f(&LinkData::stat_time_capacity_limited);
        f(&LinkData::stat_pump_cycles);
        f(&LinkData::stat_pump_on_time);
        f(&LinkData::stat_pump_volume);
        f(&LinkData::stat_pump_energy);
        f(&LinkData::stat_pump_sum_flow);
        f(&LinkData::stat_pump_periods);
        f(&LinkData::stat_pump_off_curve_low);
        f(&LinkData::stat_pump_off_curve_high);
        f(&LinkData::stat_pump_was_on);
        f(&LinkData::stat_flow_turns);
        f(&LinkData::stat_flow_turn_sign);
        f(&LinkData::stat_time_courant_critical);
        f(&LinkData::stat_lstep_min);
        f(&LinkData::stat_lstep_max);
        f(&LinkData::stat_lstep_dt_time);
        f(&LinkData::stat_lstep_time);
        f(&LinkData::stat_conv_steps);
        f(&LinkData::stat_conv_total);
    }

    /**
     * @brief Erase one link row from every column (for_each_column) and every chunked column.
     * Caller separately repairs subtype rows, topology references, names and spatial geometry;
     * no engine lifecycle check occurs here. Following rows shift down and element references/iterators
     * are invalidated. Does not make inconsistent stores transactional.
     *
     * @param[in] idx Caller-validated existing row index; aligned dimensions and representable size
     *     products required.
     */
    void erase_at(int idx) { (void)take_row(idx); }

    /**
     * @brief Remove a link's cells from every column, chunks included, and return them as a
     *        one-link LinkData. put_row(idx, row) is the exact inverse while the pollutant strides
     *        are unchanged.
     * @param[in] idx Caller-validated existing link index.
     */
    LinkData take_row(int idx) {
        auto lstep = soa::take_chunk(stat_lstep_bin_time, idx, N_LSTEP_BINS);
        auto flow_class = soa::take_chunk(stat_flow_class, idx, N_FLOW_CLASSES);
        auto c = soa::take_chunk(conc, idx, conc_n_pollutants);
        auto c_old = soa::take_chunk(conc_old, idx, conc_n_pollutants);
        auto load = soa::take_chunk(stat_total_load, idx, stat_n_pollutants);
        LinkData row = soa::take_row(*this, idx);
        row.stat_lstep_bin_time = std::move(lstep);
        row.stat_flow_class = std::move(flow_class);
        row.conc = std::move(c);
        row.conc_old = std::move(c_old);
        row.stat_total_load = std::move(load);
        return row;
    }

    /**
     * @brief Insert a row taken by take_row back at idx; later links shift up by one.
     * @param[in] idx Index the row was taken from.
     * @param[in] row Value returned by take_row(idx), taken with the current pollutant strides.
     */
    void put_row(int idx, LinkData&& row) {
        soa::put_chunk(stat_lstep_bin_time, idx, N_LSTEP_BINS, row.stat_lstep_bin_time);
        soa::put_chunk(stat_flow_class, idx, N_FLOW_CLASSES, row.stat_flow_class);
        soa::put_chunk(conc, idx, conc_n_pollutants, row.conc);
        soa::put_chunk(conc_old, idx, conc_n_pollutants, row.conc_old);
        soa::put_chunk(stat_total_load, idx, stat_n_pollutants, row.stat_total_load);
        soa::put_row(*this, idx, std::move(row));
    }

    /**
     * @brief Set the pollutant load stride and zero positive-sized load storage.
     *
     * Always assigns stat_n_pollutants. Nonpositive counts preserve the existing stat_total_load vector
     * rather than clearing it. Does not resize concentration state or update names.
     *
     * @param[in] n_pollutants Pollutants per link; positive count sizes count()*n_pollutants, product
     *     must fit size_t.
     */
    void resize_loads(int n_pollutants) {
        stat_n_pollutants = n_pollutants;
        if (n_pollutants > 0) {
            auto total = static_cast<std::size_t>(count()) * static_cast<std::size_t>(n_pollutants);
            stat_total_load.assign(total, 0.0);
        }
    }

    /**
     * @brief Set the pollutant stride and replace positive-sized quality arrays.
     *
     * Always stores conc_n_pollutants; nonpositive counts leave existing vectors unchanged. Zeroes
     * current and old pollutant concentrations only. Allocation failure may leave partial assignments.
     * No pollutant registry update or initial-concentration seeding.
     *
     * @param[in] n_pollutants Pollutants per link; positive count requires count()*n_pollutants to fit
     *     size_t.
     */
    void resize_quality(int n_pollutants) {
        conc_n_pollutants = n_pollutants;
        if (n_pollutants > 0) {
            auto total = static_cast<std::size_t>(count()) * static_cast<std::size_t>(n_pollutants);
            conc.assign(total, 0.0);
            conc_old.assign(total, 0.0);
        }
    }

    /**
     * @brief Release excess vector capacity accumulated during parsing.
     */
    void shrink_to_fit() {
        type.shrink_to_fit();
        node1.shrink_to_fit();
        node2.shrink_to_fit();
        offset1.shrink_to_fit();
        offset2.shrink_to_fit();
        q0.shrink_to_fit();
        q_limit.shrink_to_fit();

        xsect_shape.shrink_to_fit();
        xsect_y_full.shrink_to_fit();
        xsect_a_full.shrink_to_fit();
        xsect_w_max.shrink_to_fit();
        xsect_curve.shrink_to_fit();
        xsect_cheb_idx.shrink_to_fit();
        xsect_r_full.shrink_to_fit();
        xsect_s_full.shrink_to_fit();
        xsect_s_max.shrink_to_fit();
        xsect_y_bot.shrink_to_fit();
        xsect_a_bot.shrink_to_fit();
        xsect_s_bot.shrink_to_fit();
        xsect_r_bot.shrink_to_fit();
        xsect_yw_max.shrink_to_fit();
        xsect_batch_shape.shrink_to_fit();
        setting.shrink_to_fit();
        target_setting.shrink_to_fit();
        direction.shrink_to_fit();

        has_flap_gate.shrink_to_fit();
        dqdh.shrink_to_fit();
        pump_curve_name.shrink_to_fit();

        flow.shrink_to_fit();
        kw_inflow.shrink_to_fit();
        depth.shrink_to_fit();
        volume.shrink_to_fit();
        froude.shrink_to_fit();
        flow_class.shrink_to_fit();
        is_closed.shrink_to_fit();
        old_flow.shrink_to_fit();
        old_depth.shrink_to_fit();
        old_volume.shrink_to_fit();
        conc.shrink_to_fit();
        conc_old.shrink_to_fit();

        comments.shrink_to_fit();
        tags.shrink_to_fit();

        rpt_flag.shrink_to_fit();

        stat_vol_flow.shrink_to_fit();
        stat_max_flow.shrink_to_fit();
        stat_max_veloc.shrink_to_fit();
        stat_max_filling.shrink_to_fit();
        stat_time_surcharged.shrink_to_fit();
        stat_flow_class.shrink_to_fit();
        stat_norm_ltd.shrink_to_fit();
        stat_inlet_ctrl.shrink_to_fit();
        stat_max_flow_date.shrink_to_fit();
        stat_time_full_upstream.shrink_to_fit();
        stat_time_full_dnstream.shrink_to_fit();
        stat_time_full_both.shrink_to_fit();
        stat_time_capacity_limited.shrink_to_fit();
        stat_pump_cycles.shrink_to_fit();
        stat_pump_on_time.shrink_to_fit();
        stat_pump_volume.shrink_to_fit();
        stat_pump_energy.shrink_to_fit();
        stat_pump_off_curve_high.shrink_to_fit();
        stat_pump_off_curve_low.shrink_to_fit();
        stat_pump_periods.shrink_to_fit();
        stat_pump_sum_flow.shrink_to_fit();
        stat_pump_was_on.shrink_to_fit();
        stat_total_load.shrink_to_fit();
    }

    /**
     * @brief Snapshot both hydraulic and quality link state.
     *
     * Calls save_hyd_state and save_qual_state; destination old arrays must already be allocated to
     * source lengths. Engine steady-step scheduling may require calling the halves separately.
     */
    void save_state() noexcept {
        save_hyd_state();
        save_qual_state();
    }

    /**
     * @brief Snapshot current link flow, depth and volume for a routed step.
     *
     * Copies to old_flow/old_depth/old_volume without allocation; all destination lengths must match.
     * Skip this call when steady routing is bypassed to preserve the old/new report pair.
     */
    void save_hyd_state() noexcept {
        std::copy(flow.begin(), flow.end(), old_flow.begin());
        std::copy(depth.begin(), depth.end(), old_depth.begin());
        std::copy(volume.begin(), volume.end(), old_volume.begin());
    }

    /// Legacy link_setOldQualState — every routing step.
    void save_qual_state() noexcept { std::copy(conc.begin(), conc.end(), conc_old.begin()); }

    /**
     * @brief Clear the link dynamic arrays visited here for a cold start.
     *
     * Zeroes flow/kinematic inflow/depth/volume/Froude, old flow/depth/volume and pollutant
     * concentrations; flow_class becomes DRY. Leaves settings, closure flags, slot state, static
     * geometry and accumulated statistics unchanged. Runtime initialization completes solver-specific
     * state.
     */
    void reset_state() noexcept {
        std::fill(flow.begin(), flow.end(), 0.0);
        std::fill(kw_inflow.begin(), kw_inflow.end(), 0.0);
        std::fill(depth.begin(), depth.end(), 0.0);
        std::fill(volume.begin(), volume.end(), 0.0);
        std::fill(froude.begin(), froude.end(), 0.0);
        std::fill(flow_class.begin(), flow_class.end(), FlowClass::DRY);
        std::fill(old_flow.begin(), old_flow.end(), 0.0);
        std::fill(old_depth.begin(), old_depth.end(), 0.0);
        std::fill(old_volume.begin(), old_volume.end(), 0.0);
        std::fill(conc.begin(), conc.end(), 0.0);
        std::fill(conc_old.begin(), conc_old.end(), 0.0);
    }
};

} /* namespace openswmm */

#endif /* OPENSWMM_ENGINE_LINK_DATA_HPP */
