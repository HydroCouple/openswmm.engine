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
 * @file      SubcatchData.hpp
 * @brief     Structure-of-Arrays (SoA) storage for subcatchments.
 *
 * @details Replaces the global `Subcatch[]` array and `TSubcatch` struct from
 *          src/solver/objects.h. Subcatchments produce runoff that drains into
 *          nodes or other subcatchments.
 *
 * @see Legacy reference: src/solver/objects.h  — TSubcatch
 * @see Legacy reference: src/solver/globals.h  — Subcatch[], Nsubcatch
 * @ingroup engine_data
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_SUBCATCH_DATA_HPP
#define OPENSWMM_ENGINE_SUBCATCH_DATA_HPP

#include <vector>
#include <string>
#include <cstdint>
#include <algorithm>
#include <limits>

#include "SoaRow.hpp"

namespace openswmm {

// ============================================================================
// SubcatchData — SoA layout
// ============================================================================

/**
 * @brief Structure-of-Arrays storage for all subcatchments.
 *
 * @details Pollutant-related arrays are stored separately in PollutantData,
 *          indexed as [subcatch_idx * n_pollutants + pollutant_idx].
 *
 * @ingroup engine_data
 */
struct SubcatchData {

    // -----------------------------------------------------------------------
    // Static properties — set at parse time
    // -----------------------------------------------------------------------

    /**
     * @brief Index of the drain-to node or subcatchment.
     * @details >= 0 means drains to a node; negative value used internally to
     *          encode a subcatchment drain-to relationship.
     * @see Legacy: Subcatch[i].outNode / Subcatch[i].outSubcatch
     */
    std::vector<int> outlet_node;

    /**
     * @brief Index of the subcatch that receives overflow (-1 if none).
     * @see Legacy: Subcatch[i].outSubcatch
     */
    std::vector<int> outlet_subcatch;

    /**
     * @brief Outlet name string for deferred resolution.
     * @details Stored during parsing so PostParseResolver can re-resolve
     *          outlet_node / outlet_subcatch when sections appear out of order.
     */
    std::vector<std::string> outlet_name;

    /**
     * @brief Snow pack name string for deferred resolution.
     * @details Stored during parsing (SUBCATCHMENTS column 8) so
     *          PostParseResolver can resolve `snowpack` once SNOWPACKS has
     *          been parsed, regardless of section order. Parse-time config —
     *          not part of the simulation state snapshot.
     */
    std::vector<std::string> snowpack_name;

    /**
     * @brief Rain gage name string for deferred resolution.
     * @details Stored during parsing (SUBCATCHMENTS column 1) so
     *          PostParseResolver can resolve/validate `gage` once RAINGAGES has
     *          been parsed, regardless of section order, and raise ERR_NAME for
     *          an undefined gage (legacy fatal). Parse-time config only.
     */
    std::vector<std::string> gage_name;

    /**
     * @brief Rain gage index for this subcatchment.
     * @see Legacy: Subcatch[i].gage
     */
    std::vector<int> gage;

    /**
     * @brief Subcatchment area (project area units).
     * @see Legacy: Subcatch[i].area
     */
    std::vector<double> area;

    /**
     * @brief Width of overland flow path (project length units).
     * @see Legacy: Subcatch[i].width
     */
    std::vector<double> width;

    /**
     * @brief Average slope of catchment (fraction).
     * @see Legacy: Subcatch[i].slope
     */
    std::vector<double> slope;

    /**
     * @brief Total curb length (project length units).
     * @see Legacy: Subcatch[i].curbLength
     */
    std::vector<double> curb_length;

    /**
     * @brief Subcatchment-level rainfall scale factor (default 1.0 = no scaling).
     *
     * @details Optional trailing token 9 of [SUBCATCHMENTS]. Multiplies the
     *          gage-derived rainfall for this subcatchment only, composing
     *          multiplicatively with the gage's own scale factor:
     *              rainfall = gage_rain * gage.scale_factor * rain_scale_factor
     *          API/forcing overrides are deliberately NOT scaled.
     * @see Legacy: Subcatch[i].rainScaleFactor
     */
    std::vector<double> rain_scale_factor;

    /**
     * @brief Subcatchment-level snowfall scale factor (default 1.0 = no scaling).
     *
     * @details Optional trailing token 10 of [SUBCATCHMENTS]. Composes with the
     *          gage snow catch factor (SCF):
     *              snowfall = gage_rain * gage.scale_factor * gage.snow_factor
     *                                   * snow_scale_factor
     *          Distinct from the gage SCF: SCF corrects a physical gage's
     *          snow-catch deficiency, this represents spatial variation
     *          (orographic gradient, canopy interception, drifting).
     * @see Legacy: Subcatch[i].snowScaleFactor
     */
    std::vector<double> snow_scale_factor;

    /**
     * @brief Fraction of area that is impervious (0–1).
     * @see Legacy: Subcatch[i].fracImperv
     */
    std::vector<double> frac_imperv;

    /**
     * @brief Fraction of impervious area with no depression storage (0–1).
     * @see Legacy: Subcatch[i].fracImperv2  (EPA calls it fracStoreImperv)
     */
    std::vector<double> frac_imperv_no_store;

    /**
     * @brief The AUTHORED [SUBAREAS] PctZero column, in percent.
     * @details Kept alongside the 0-1 fraction because legacy forms the
     *          impervious-without-storage subarea fraction as
     *          `fracImperv * x[4] / 100.0` (subcatch.c:268) — it multiplies
     *          by the PERCENT and divides after. `fracImperv * (x[4]/100)`
     *          is a different double for about a tenth of all percentages,
     *          and the difference lands straight in the subarea's area, so
     *          the runoff kernel needs the number legacy multiplied by.
     *          A model loaded from GeoPackage, which stores only the
     *          fraction, recovers it as `fraction * 100`.
     * @see Legacy: the x[4] of subcatch_readSubareaParams
     */
    std::vector<double> pct_zero;

    /**
     * @brief Manning's n for impervious area.
     * @see Legacy: Subcatch[i].subArea[IMPERV0].N
     */
    std::vector<double> n_imperv;

    /**
     * @brief Manning's n for pervious area.
     * @see Legacy: Subcatch[i].subArea[PERV].N
     */
    std::vector<double> n_perv;

    /**
     * @brief Depression storage depth for impervious area (project length units).
     * @see Legacy: Subcatch[i].subArea[IMPERV0].dStore
     */
    std::vector<double> ds_imperv;

    /**
     * @brief Depression storage depth for pervious area (project length units).
     * @see Legacy: Subcatch[i].subArea[PERV].dStore
     */
    std::vector<double> ds_perv;

    // -----------------------------------------------------------------------
    // Inter-subarea routing (from [SUBAREAS] section)
    // -----------------------------------------------------------------------

    /**
     * @brief Inter-subarea routing mode.
     * @details 0 = TO_OUTLET (all runoff goes to outlet),
     *          1 = TO_IMPERV (pervious → impervious),
     *          2 = TO_PERV   (impervious → pervious).
     * @see Legacy: Subcatch[i].subArea[k].routeTo
     */
    std::vector<int> subarea_routing;

    /**
     * @brief Fraction of runoff routed between subareas (0–1).
     * @details The remainder (1 - pct_routed) goes to the outlet.
     *          fOutlet = 1 - pct_routed for the routed subarea.
     * @see Legacy: Subcatch[i].subArea[k].fOutlet = 1 - pctRouted
     */
    std::vector<double> pct_routed;

    // -----------------------------------------------------------------------
    // Infiltration parameters (per subcatchment)
    // -----------------------------------------------------------------------

    /** @brief Infiltration model: 0=HORTON, 1=MOD_HORTON, 2=GREEN_AMPT, 3=MOD_GREEN_AMPT, 4=CURVE_NUMBER */
    std::vector<int> infil_model;

    /** @brief Infiltration param 1: f0 (Horton), suction (GA), CN (CN). */
    std::vector<double> infil_p1;
    /** @brief Infiltration param 2: fmin (Horton), conductivity (GA), unused (CN). */
    std::vector<double> infil_p2;
    /** @brief Infiltration param 3: decay (Horton), initial deficit (GA), drying time (CN). */
    std::vector<double> infil_p3;
    /** @brief Infiltration param 4: dry time (Horton), 0 (GA/CN). */
    std::vector<double> infil_p4;
    /** @brief Infiltration param 5: max infil (Horton), 0 (GA/CN). */
    std::vector<double> infil_p5;

    // -----------------------------------------------------------------------
    // State variables — updated each timestep
    // -----------------------------------------------------------------------

    /**
     * @brief Current total runoff flow rate (project flow units).
     * @see Legacy: Subcatch[i].newRunoff
     */
    std::vector<double> runoff;

    /**
     * @brief Current total rainfall depth rate (project length/time units).
     * @see Legacy: Subcatch[i].rainfall
     */
    std::vector<double> rainfall;

    /**
     * @brief Current evaporation loss rate (project length/time units).
     * @see Legacy: Subcatch[i].evapLoss
     */
    std::vector<double> evap_loss;

    /**
     * @brief Current infiltration loss rate (project length/time units).
     * @see Legacy: Subcatch[i].infilLoss
     */
    std::vector<double> infil_loss;

    /**
     * @brief Current total ponded depth over subcatchment (project length units).
     * @see Legacy: Subcatch[i].newSnowDepth (repurposed for liquid depth)
     */
    std::vector<double> ponded_depth;

    /**
     * @brief Ponded depth at the START of the runoff step (project length).
     * @details Legacy forms `Vinflow = vRunon + subcatch_getDepth(j) *
     *          nonLidArea` at the top of subcatch_getRunoff, BEFORE the
     *          subareas are stepped, and only later re-derives the ponded
     *          store from the new depth. findPondedLoads runs after the
     *          step, so it needs the opening depth kept aside.
     * @see Legacy: the Vinflow term in subcatch.c:694
     */
    std::vector<double> old_ponded_depth;

    /**
     * @brief This runoff step's PRE-LID outflow volume, ft³ (legacy vOut1).
     * @details `vOut1 = Voutflow + vLidRain + vLidRunon`, the denominator the
     *          washoff concentration is formed over. The surface-quality step
     *          runs before the LID units, so it is the only place this volume
     *          still exists; the mass bookings that need it happen after the
     *          units have run and `runoff` has become the POST-LID value.
     * @see Legacy: surfqual.c:308
     */
    std::vector<double> washoff_vout1;

    /**
     * @brief Groundwater outflow rate (project flow units).
     * @see Legacy: Subcatch[i].groundwater->newFlow
     */
    std::vector<double> gw_flow;

    /**
     * @brief Area-weighted snow pack SWE depth (ft), end of runoff step.
     * @see Legacy: Subcatch[i].newSnowDepth (subcatch.c:816, snow.c:202)
     */
    std::vector<double> snow_depth;

    /**
     * @brief Total LID drain outflow (cfs) over the current runoff step.
     * @see Legacy: LidGroups[i]->newDrainFlow (lid.c:1729)
     */
    std::vector<double> lid_drain_flow;

    // -----------------------------------------------------------------------
    // Previous-step state
    // -----------------------------------------------------------------------

    /** @brief Runoff at the previous timestep. */
    std::vector<double> old_runoff;

    /** @brief GW flow at the previous runoff evaluation (for interpolation). */
    std::vector<double> old_gw_flow;

    /** @brief Snow depth at the previous runoff evaluation (for interpolation). */
    std::vector<double> old_snow_depth;

    /** @brief LID drain outflow at the previous runoff evaluation (for interpolation). */
    std::vector<double> old_lid_drain_flow;

    // -----------------------------------------------------------------------
    // Runon coupling — subcatch-to-subcatch routing
    // -----------------------------------------------------------------------

    /** @brief Runoff inflow from upstream subcatchments (project flow units).
     *  @details Assembled by assembleRunon(); zero if no upstream subcatch. */
    std::vector<double> runon_inflow;

    /** @brief Previous-step runon inflow (for interpolation). */
    std::vector<double> old_runon_inflow;

    /** @brief Legacy Subcatch.runon: the run-on as a depth rate (ft/s).
     *  @details Accumulated per contributor in legacy subcatch_addRunonFlow's
     *           order and form — each flow divided by the non-LID area (or the
     *           full area when there is none) BEFORE the add — so the sum
     *           rounds as legacy's does. runon_inflow is the same water in CFS
     *           for the ledgers. */
    std::vector<double> runon_rate;

    /** @brief Gap #28: accumulated outfall-routed volume (ft³) between runoff steps.
     *  @details Matches legacy Outfall[i].vRouted. Drained to runon_inflow at
     *           each assembleRunon() call, then reset to 0. */
    std::vector<double> outfall_runon_vol;

    // -----------------------------------------------------------------------
    // Groundwater surface water head coupling
    // -----------------------------------------------------------------------

    /** @brief Surface water head at GW receiving node (project length units).
     *  @details Assembled from nodes.depth + nodes.invert_elev - aquifer bottom. */
    std::vector<double> gw_sw_head;

    /** @brief Available node flow for GW negative flow limit (cfs/ft2). */
    std::vector<double> gw_node_avail_flow;

    /**
     * @brief Gap #40: max infiltration volume (ft) upper GW zone can accept next step.
     * @details = (total_depth - lower_depth) * (porosity - theta) / frac_perv.
     *          Updated after each GW step; used by Runoff to cap infil rate (vol/dt).
     *          DBL_MAX (no constraint) when no GW is active.
     */
    std::vector<double> gw_max_infil_vol;

    // -----------------------------------------------------------------------
    // Quality washoff output
    // -----------------------------------------------------------------------

    /** @brief Washoff mass rate per (subcatch, pollutant) (mass/sec).
     *  @details Flat 2D: [subcatch * n_pollutants + pollutant]. */
    std::vector<double> washoff_load;

    // -----------------------------------------------------------------------
    // Per-subcatch quality state — flat 2D: [subcatch * n_pollutants + pollutant]
    // -----------------------------------------------------------------------

    /**
     * @brief Current quality concentration in subcatchment runoff.
     * @details Size = n_subcatches * n_pollutants.
     * @see Legacy: Subcatch[i].newQual[]
     */
    std::vector<double> conc;

    /** @brief Previous-step quality in subcatchment runoff. */
    std::vector<double> conc_old;

    /** @brief Ponded surface water quality mass per (subcatch, pollutant).
     *  @details Persists between wet/dry events. Updated each timestep as:
     *           wPonded = pondedQual + rain_deposition + runon_load
     *           cPonded = wPonded / V_inflow
     *           pondedQual_new = cPonded * ponded_depth * non_lid_area
     *  @see Legacy: Subcatch[i].pondedQual[] */
    std::vector<double> ponded_qual;

    /** @brief Incoming run-on pollutant mass RATE per (subcatch, pollutant),
     *         mg/sec.
     *  @details Legacy uses Subcatch.newQual[] as a temporary accumulator for
     *           this between subcatch_getRunon and surfqual_getWashoff:
     *           upstream subcatchments add oldRunoff * oldQual * LperFT3
     *           (subcatch.c:553) and findPondedLoads / findLidLoads consume
     *           it as wRunon = newQual * tStep (surfqual.c:443,561). v6 keeps
     *           the washoff concentration in `conc`, so the accumulator needs
     *           its own storage. Rebuilt by assembleRunon() every runoff
     *           substep, like runon_inflow. */
    std::vector<double> runon_qual_rate;
    /// [sc * np + p] pollutant load (concentration mass / s, removal already
    /// applied) a LID underdrain routed to this subcatchment delivered in the
    /// last runoff step; joins runon_qual_rate at the next assembleRunon, the
    /// drain water's own lag (legacy lid_addDrainRunon).
    std::vector<double> lid_drain_runon_qual;
    /// [sc * np + p] pollutant mass (concentration x ft3) the outfalls routed onto this
    /// subcatchment carried since the last runoff step: legacy Outfall[k].wRouted, summed over
    /// those outfalls. Joins runon_qual_rate with outfall_runon_vol at the next assembleRunon.
    std::vector<double> outfall_runon_qual;

    /**
     * @brief Area-averaged subarea runoff RATE, ft/sec — legacy's
     *        `subcatch_getRunoff` return value (`runoff / area`).
     * @details The quantity legacy hands findWashoffLoads and
     *          landuse_getWashoffQual. It is NOT `runoff` (cfs): it carries
     *          no fOutlet and no LID adjustment, and it never round-trips
     *          through a volume, so the two surface-quality paths (pollutant
     *          and reactions species) that both need it read one number
     *          rather than each re-deriving it a ULP apart.
     */
    std::vector<double> subarea_runoff_rate;

    /**
     * @brief The [LOADINGS] initial surface buildup, mass per unit AREA.
     * @details Size = n_subcatches * n_pollutants. This is NOT a
     *          concentration: legacy seeds each land use with
     *          `initBuildup[p] * fArea` in landuse_getInitBuildup
     *          (landuse.c:388-395), whatever DRY_DAYS is and whether or not
     *          the land use has a buildup function. It used to be parked in
     *          `conc`, which is the reported washoff concentration — so it
     *          was both unreachable by the initial-buildup seeding and able
     *          to leak into the first reported concentration.
     * @see Legacy: Subcatch[i].initBuildup[]
     */
    std::vector<double> init_loading;

    /** @brief Number of pollutants in the quality arrays. */
    int conc_n_pollutants = 0;

    // -----------------------------------------------------------------------
    // Per-object INP comment
    // -----------------------------------------------------------------------

    /**
     * @brief Object comment from the INP file (';'-prefixed lines immediately
     *        above this subcatchment's data row), joined by literal "\\n".
     *        Empty string means no comment.
     */
    std::vector<std::string> comments;

    /**
     * @brief Per-object tag from the INP `[TAGS]` section.
     *
     * @details Free-form string label. Index-keyed so `swmm_subcatch_rename`
     *          keeps the tag attached.
     */
    std::vector<std::string> tags;

    // -----------------------------------------------------------------------
    // Report flag — per-object output filter
    // -----------------------------------------------------------------------

    /** @brief Whether this subcatchment is included in report/output (0=no, 1=yes).
     *  @see Legacy: Subcatch[j].rptFlag */
    std::vector<char> rpt_flag;

    // -----------------------------------------------------------------------
    // Cumulative statistics
    // -----------------------------------------------------------------------

    /**
     * @brief Total precipitation volume (project volume units).
     * @see Legacy: SubcatchStats[i].precip
     */
    std::vector<double> stat_precip_vol;
    std::vector<double> stat_runon_vol;  ///< Cumulative received runon volume (ft3).
    std::vector<double> stat_gw_time;    ///< Elapsed groundwater time (seconds).
    std::vector<double> stat_evap_vol;   ///< Cumulative evaporation volume (ft3)
    std::vector<double> stat_infil_vol;  ///< Cumulative infiltration volume (ft3)
    std::vector<double> stat_imperv_vol; ///< Cumulative impervious runoff volume (ft3)
    std::vector<double> stat_perv_vol;   ///< Cumulative pervious runoff volume (ft3)

    /**
     * @brief Total runoff volume (project volume units).
     * @see Legacy: SubcatchStats[i].runoff
     */
    std::vector<double> stat_runoff_vol;

    /**
     * @brief Maximum reported runoff rate (project flow units).
     * @see Legacy: SubcatchStats[i].maxFlow
     */
    std::vector<double> stat_max_runoff;

    // Gap #63: Per-subcatch groundwater statistics (accumulated each GW step)
    std::vector<double> stat_gw_infil_vol;      ///< Cumulative infiltration to GW (ft³)
    std::vector<double> stat_gw_upper_evap_vol; ///< Cumulative upper zone evap (ft³)
    std::vector<double> stat_gw_lower_evap_vol; ///< Cumulative lower zone evap (ft³)
    std::vector<double> stat_gw_deep_perc_vol;  ///< Cumulative deep percolation (ft³)
    std::vector<double> stat_gw_flow_vol;       ///< Cumulative lateral GW outflow (ft³)
    std::vector<double> stat_gw_max_flow;       ///< Peak lateral GW outflow (CFS)
    std::vector<double> stat_gw_sum_theta;      ///< Time integral of upper-zone theta (seconds)
    std::vector<double> stat_gw_sum_depth; ///< Time integral of water table elevation (ft-seconds)
    std::vector<double> stat_gw_final_theta; ///< Upper-zone theta at last GW step
    std::vector<double> stat_gw_final_depth; ///< Water table elevation at last GW step (ft)
    std::vector<long> stat_gw_steps;         ///< Step count for GW averages

    // -----------------------------------------------------------------------
    // Groundwater parameters (from [GROUNDWATER] section)
    // -----------------------------------------------------------------------

    /** @brief Aquifer index for this subcatchment (-1 = none). */
    std::vector<int> gw_aquifer;

    /** @brief Receiving node index for groundwater flow (-1 = none). */
    std::vector<int> gw_node;

    /** @brief Surface elevation for groundwater calculations. */
    std::vector<double> gw_surf_elev;

    /** @brief Groundwater flow coefficient A1. */
    std::vector<double> gw_a1;

    /** @brief Groundwater flow exponent B1. */
    std::vector<double> gw_b1;

    /** @brief Groundwater flow coefficient A2. */
    std::vector<double> gw_a2;

    /** @brief Groundwater flow exponent B2. */
    std::vector<double> gw_b2;

    /** @brief Groundwater flow coefficient A3. */
    std::vector<double> gw_a3;

    /** @brief [GROUNDWATER] Dsw: fixed surface-water depth (project length units, 0 = live node depth). */
    std::vector<double> gw_tw;

    /**
     * @brief [GROUNDWATER] Egwt: threshold groundwater table elevation
     *        (project length units) below which no lateral flow occurs.
     *        constants::MISSING when the row gave `*` or omitted it, in which
     *        case legacy uses the receiving node's invert (gwater.c Hstar).
     */
    std::vector<double> gw_hstar;

    /** @brief [GROUNDWATER] Ebot: aquifer bottom elevation override; MISSING = the aquifer's. */
    std::vector<double> gw_bot_elev;

    /** @brief [GROUNDWATER] Wgw: initial water-table elevation override; MISSING = the aquifer's. */
    std::vector<double> gw_wt_elev;

    /** @brief [GROUNDWATER] Umc: initial upper-zone moisture override; MISSING = the aquifer's. */
    std::vector<double> gw_upper_moist;

    // -----------------------------------------------------------------------
    // Snowpack assignment (index into SnowpackStore, -1 = none)
    // -----------------------------------------------------------------------

    /** @brief Snowpack index for this subcatchment (-1 = none). */
    std::vector<int> snowpack;

    /**
     * @brief Snow-modified net precipitation for impervious subareas (ft/sec).
     * @details Set by SWMMEngine after each snow execute step.
     *          Combines plowable + non-plowable imperv: imelt + rainfall*(1-asc).
     *          -1.0 means no snowpack active (use raw rainfall instead).
     * @see Legacy: netPrecip[SNOW_PLOWABLE/SNOW_IMPERV] in snow.c
     */
    std::vector<double> snow_net_imperv;

    /**
     * @brief Snow-modified net precipitation for pervious subarea (ft/sec).
     * @details Set by SWMMEngine after each snow execute step.
     *          = imelt_perv + rainfall*(1-asc_perv).
     *          -1.0 means no snowpack active (use raw rainfall instead).
     * @see Legacy: netPrecip[SNOW_PERV] in snow.c
     */
    std::vector<double> snow_net_perv;

    /**
     * @brief The MELT-ONLY part of `snow_net_imperv` (ft/sec).
     *
     * @details Same plowable/non-plowable area blend as `snow_net_imperv`,
     *          over `imelt` alone — so `snow_net_imperv − snow_melt_imperv`
     *          is the rain that fell on the snow-free fraction and reached
     *          the ground directly.
     *
     *          Published for S2: arriving water under a pack is **two
     *          different waters**. Meltwater is at 0 °C essentially by
     *          definition — that is what melting means — and carries the
     *          pack's age; rain-through carries the configured RAINFALL
     *          values. Their SUM is all `snow_net_*` records, and a sum
     *          cannot say what the water is worth. Following A4's precedent:
     *          the split exists as a local in the solver, so publish it
     *          rather than reconstruct it downstream.
     *
     *          -1.0 means no snowpack active, matching `snow_net_*`.
     */
    std::vector<double> snow_melt_imperv;

    /// The melt-only part of `snow_net_perv` (ft/sec). See above.
    std::vector<double> snow_melt_perv;

    /**
     * @brief S2b — WATER AGE of the meltwater in `snow_melt_imperv` (sec).
     *
     * @details The pack's own residence time, area-blended over plowable and
     *          non-plowable impervious with the **identical** weights
     *          `snow_melt_imperv` uses. Reusing the blend is not tidiness:
     *          the rate and the age it describes have to come from the same
     *          weighting or a caller mixing by one and ageing by the other
     *          gets a mixture that never existed.
     *
     *          -1.0 means no snowpack active, matching `snow_net_*` and
     *          `snow_melt_*`. Only meaningful where `snow_melt_imperv > 0`.
     */
    std::vector<double> snow_melt_age_imperv;

    /// S2b — water age of the meltwater in `snow_melt_perv` (sec). See above.
    std::vector<double> snow_melt_age_perv;

    /**
     * @brief Total LID area for this subcatchment (ft²).
     * @details Sum of all LID unit areas (ft²) that belong to this subcatchment.
     *          Set by LIDSolver::init(). Used by snow plowing and snow cover
     *          calculations to exclude LID area (matching legacy Build 5.2.0).
     * @see Legacy: Subcatch[i].lidArea (snow.c Build 5.2.0 note)
     */
    std::vector<double> total_lid_area_ft2;

    /**
     * @brief LID surface return flow to pervious area (CFS).
     * @details Set by LIDSolver output routing when to_perv==1. Consumed by
     *          RunoffSolver as additional pervious-subarea inflow next step.
     *          Matches legacy lid_getFlowToPerv() called in subcatch_getRunon().
     * @see Legacy: lidUnit->surfaceOutflow (lid.c), lid_getFlowToPerv()
     */
    std::vector<double> lid_return_to_perv_cfs;

    /**
     * @brief LID return flow the runoff step applied to the pervious area (CFS).
     * @details Written by RunoffSolver when it consumes lid_return_to_perv_cfs and read later in
     *          the same step by the ponded-quality mix, whose inflow volume must include this
     *          water. Not carried between steps.
     * @see Legacy: lid_getFlowToPerv() in subcatch_getRunoff's Vinflow
     */
    std::vector<double> lid_return_applied_cfs;

    /**
     * @brief LID drain flow routed to a target subcatchment (CFS).
     * @details Accumulated each runoff step when drain_subcatch >= 0.
     *          Drained into runon_inflow[] by assembleRunon() (after the clear),
     *          then reset, so the drain reaches the target as runon next step.
     *          Matches legacy lid_addDrainRunon() in lid.c.
     * @see Legacy: lid.c lid_addDrainRunon()
     */
    std::vector<double> lid_drain_runon_cfs;

    // -----------------------------------------------------------------------
    // Cumulative pollutant washoff loads — flat 2D: [subcatch * n_pollutants + pollutant]
    // -----------------------------------------------------------------------

    /**
     * @brief Total washoff load per (subcatchment x pollutant) (mass units).
     * @see Legacy: Subcatch[i].totalLoad[p]
     */
    std::vector<double> total_load;

    /** @brief Number of pollutants in total_load matrix. */
    int total_load_n_pollutants = 0;

    /**
     * @brief Replace cumulative subcatchment pollutant-load storage.
     *
     * Stores total_load_n_pollutants and assigns n_sc*n_poll zeros, including clearing for a zero
     * dimension. Does not resize other arrays; no negative/overflow guard or rollback on allocation
     * failure.
     *
     * @param[in] n_sc Nonnegative subcatchment row count, normally count().
     * @param[in] n_poll Nonnegative pollutant stride; dimension product must fit size_t.
     */
    void resize_total_load(int n_sc, int n_poll) {
        total_load_n_pollutants = n_poll;
        total_load.assign(static_cast<std::size_t>(n_sc) * static_cast<std::size_t>(n_poll), 0.0);
    }

    // -----------------------------------------------------------------------
    // Land-use coverage — flat 2D: [subcatch * n_landuses + landuse]
    // -----------------------------------------------------------------------

    /**
     * @brief Coverage fraction per (subcatchment x landuse).
     * @details Indexed as [sc_idx * n_landuses + lu_idx].  Values are 0–1.
     */
    std::vector<double> coverage;

    /** @brief Number of landuses stored in the coverage and sweep matrices. */
    int coverage_n_landuses = 0;

    /** @brief Gap #34: days since last swept per (subcatch x landuse).
     *  @details Flat 2D: [sc_idx * n_landuses + lu_idx].
     *           Matches legacy Subcatch[i].landFactor[j].lastSwept.
     *           Per-(subcatch,landuse) tracking so each subcatchment sweeps
     *           independently on its own schedule. */
    std::vector<double> sweep_last_swept;
    /// [sc * n_landuses + lu] 1 when the land use sweeps this runoff step
    /// (decided at the step's start, applied by the surface kernel between
    /// buildup and washoff).
    std::vector<unsigned char> sweep_now;
    /// [sc * n_landuses + lu] absolute date (days) the land use was last
    /// swept — legacy landFactor[].lastSwept. The sweep decision compares
    /// the step's start date with it, as legacy does; sweep_last_swept stays
    /// the readable "days since last swept". Runtime only.
    std::vector<double> sweep_last_date;

    /**
     * @brief Resize the coverage and sweep matrices.
     * @param n_sc      Number of subcatchments.
     * @param n_lu      Number of landuses.
     */
    void resize_coverage(int n_sc, int n_lu) {
        coverage_n_landuses = n_lu;
        auto sz = static_cast<std::size_t>(n_sc) * static_cast<std::size_t>(n_lu);
        coverage.assign(sz, 0.0);
        sweep_last_swept.assign(sz, 0.0);
    }

    // -----------------------------------------------------------------------
    // Capacity management
    // -----------------------------------------------------------------------

    /**
     * @brief Count subcatchment rows from the area column.
     * @return area.size() converted to int; does not inspect names, subtype stores or parallel-column
     *     alignment.
     */
    int count() const noexcept { return static_cast<int>(area.size()); }

    /**
     * @brief Replace the base subcatchment store with a requested row count.
     *
     * Replaces base subcatchment geometry/state/statistic columns with defaults; references start
     * unresolved, rainfall/snow factors=1, Manning n=0.013/0.1 and snow-routing channels=-1.
     * outlet_name/snowpack_name/gage_name preserve retained prefixes through resize. Pollutant and
     * land-use matrices require separate sizing; names/spatial geometry are external. Independent
     * assignments can fail without rollback; borrowed elements may be invalidated.
     *
     * @param[in] n Nonnegative row count; unchecked conversion to size_t, with valid size products for
     *     flat statistics.
     */
    void resize(int n) {
        const auto un = static_cast<std::size_t>(n);

        outlet_node.assign(un, -1);
        outlet_subcatch.assign(un, -1);
        outlet_name.resize(un);
        snowpack_name.resize(un);
        gage_name.resize(un);
        gage.assign(un, -1);
        area.assign(un, 0.0);
        width.assign(un, 0.0);
        slope.assign(un, 0.0);
        curb_length.assign(un, 0.0);
        rain_scale_factor.assign(un, 1.0);
        snow_scale_factor.assign(un, 1.0);
        frac_imperv.assign(un, 0.0);
        frac_imperv_no_store.assign(un, 0.0);
        pct_zero.assign(un, 0.0);
        subarea_runoff_rate.assign(un, 0.0);
        n_imperv.assign(un, 0.013);
        n_perv.assign(un, 0.1);
        ds_imperv.assign(un, 0.0);
        ds_perv.assign(un, 0.0);
        subarea_routing.assign(un, 0); // TO_OUTLET
        pct_routed.assign(un, 0.0);

        infil_model.assign(un, 0);
        infil_p1.assign(un, 0.0);
        infil_p2.assign(un, 0.0);
        infil_p3.assign(un, 0.0);
        infil_p4.assign(un, 0.0);
        infil_p5.assign(un, 0.0);

        runoff.assign(un, 0.0);
        rainfall.assign(un, 0.0);
        evap_loss.assign(un, 0.0);
        infil_loss.assign(un, 0.0);
        ponded_depth.assign(un, 0.0);
        old_ponded_depth.assign(un, 0.0);
        washoff_vout1.assign(un, 0.0);
        gw_flow.assign(un, 0.0);
        snow_depth.assign(un, 0.0);
        lid_drain_flow.assign(un, 0.0);
        old_runoff.assign(un, 0.0);
        old_gw_flow.assign(un, 0.0);
        old_snow_depth.assign(un, 0.0);
        old_lid_drain_flow.assign(un, 0.0);
        runon_inflow.assign(un, 0.0);
        old_runon_inflow.assign(un, 0.0);
        runon_rate.assign(un, 0.0);
        outfall_runon_vol.assign(un, 0.0);
        gw_sw_head.assign(un, 0.0);
        gw_node_avail_flow.assign(un, 0.0);
        gw_max_infil_vol.assign(un, std::numeric_limits<double>::max());

        comments.assign(un, std::string{});
        tags.assign(un, std::string{});

        rpt_flag.assign(un, 0);

        stat_precip_vol.assign(un, 0.0);
        stat_gw_time.assign(un, 0.0);
        stat_runon_vol.assign(un, 0.0);
        stat_evap_vol.assign(un, 0.0);
        stat_infil_vol.assign(un, 0.0);
        stat_imperv_vol.assign(un, 0.0);
        stat_perv_vol.assign(un, 0.0);
        stat_runoff_vol.assign(un, 0.0);
        stat_max_runoff.assign(un, 0.0);
        stat_gw_infil_vol.assign(un, 0.0);
        stat_gw_upper_evap_vol.assign(un, 0.0);
        stat_gw_lower_evap_vol.assign(un, 0.0);
        stat_gw_deep_perc_vol.assign(un, 0.0);
        stat_gw_flow_vol.assign(un, 0.0);
        stat_gw_max_flow.assign(un, 0.0);
        stat_gw_sum_theta.assign(un, 0.0);
        stat_gw_sum_depth.assign(un, 0.0);
        stat_gw_final_theta.assign(un, 0.0);
        stat_gw_final_depth.assign(un, 0.0);
        stat_gw_steps.assign(un, 0L);

        gw_aquifer.assign(un, -1);
        gw_node.assign(un, -1);
        gw_surf_elev.assign(un, 0.0);
        gw_a1.assign(un, 0.0);
        gw_b1.assign(un, 0.0);
        gw_a2.assign(un, 0.0);
        gw_b2.assign(un, 0.0);
        gw_a3.assign(un, 0.0);
        gw_tw.assign(un, 0.0);
        gw_hstar.assign(un, -1.0e10); // constants::MISSING
        gw_bot_elev.assign(un, -1.0e10);
        gw_wt_elev.assign(un, -1.0e10);
        gw_upper_moist.assign(un, -1.0e10);
        snowpack.assign(un, -1);
        snow_net_imperv.assign(un, -1.0);
        snow_net_perv.assign(un, -1.0);
        snow_melt_imperv.assign(un, -1.0);
        snow_melt_perv.assign(un, -1.0);
        snow_melt_age_imperv.assign(un, -1.0);
        snow_melt_age_perv.assign(un, -1.0);
        total_lid_area_ft2.assign(un, 0.0);
        lid_return_to_perv_cfs.assign(un, 0.0);
        lid_return_applied_cfs.assign(un, 0.0);
        lid_drain_runon_cfs.assign(un, 0.0);
    }

    /**
     * @brief Extend base subcatchment columns while preserving existing prefixes.
     *
     * New rows use the corresponding resize() defaults. Configured flattened quality, load and
     * coverage matrices grow with zero rows, preserving existing entries. Does not grow name
     * indexes, subtype stores or spatial arrays; caller resizes those separately. Requires
     * initially aligned columns and valid size products; allocation failure can interrupt extension.
     *
     * @param[in] n Requested total count; <=count() is a no-op, including negatives.
     */
    void grow_to(int n) {
        if (n <= count())
            return;
        const auto un = static_cast<std::size_t>(n);
        auto g = [&](auto& vec, auto def) { vec.resize(un, def); };
        g(outlet_node, -1);
        g(outlet_subcatch, -1);
        outlet_name.resize(un);
        snowpack_name.resize(un);
        gage_name.resize(un);
        g(gage, -1);
        g(area, 0.0);
        g(width, 0.0);
        g(slope, 0.0);
        g(curb_length, 0.0);
        g(rain_scale_factor, 1.0);
        g(snow_scale_factor, 1.0);
        g(frac_imperv, 0.0);
        g(frac_imperv_no_store, 0.0);
        g(pct_zero, 0.0);
        g(subarea_runoff_rate, 0.0);
        g(n_imperv, 0.013);
        g(n_perv, 0.1);
        g(ds_imperv, 0.0);
        g(ds_perv, 0.0);
        g(subarea_routing, 0);
        g(pct_routed, 0.0);
        g(infil_model, 0);
        g(infil_p1, 0.0);
        g(infil_p2, 0.0);
        g(infil_p3, 0.0);
        g(infil_p4, 0.0);
        g(infil_p5, 0.0);
        g(runoff, 0.0);
        g(rainfall, 0.0);
        g(evap_loss, 0.0);
        g(infil_loss, 0.0);
        g(ponded_depth, 0.0);
        g(old_ponded_depth, 0.0);
        g(washoff_vout1, 0.0);
        g(gw_flow, 0.0);
        g(snow_depth, 0.0);
        g(lid_drain_flow, 0.0);
        g(old_runoff, 0.0);
        g(old_gw_flow, 0.0);
        g(old_snow_depth, 0.0);
        g(old_lid_drain_flow, 0.0);
        g(runon_inflow, 0.0);
        g(old_runon_inflow, 0.0);
        g(runon_rate, 0.0);
        g(gw_sw_head, 0.0);
        g(gw_node_avail_flow, 0.0);
        g(gw_max_infil_vol, std::numeric_limits<double>::max());
        g(outfall_runon_vol, 0.0);
        comments.resize(un, std::string{});
        tags.resize(un, std::string{});

        g(rpt_flag, static_cast<char>(0));
        g(stat_precip_vol, 0.0);
        g(stat_gw_time, 0.0);
        g(stat_runon_vol, 0.0);
        g(stat_evap_vol, 0.0);
        g(stat_infil_vol, 0.0);
        g(stat_imperv_vol, 0.0);
        g(stat_perv_vol, 0.0);
        g(stat_runoff_vol, 0.0);
        g(stat_max_runoff, 0.0);
        g(stat_gw_infil_vol, 0.0);
        g(stat_gw_upper_evap_vol, 0.0);
        g(stat_gw_lower_evap_vol, 0.0);
        g(stat_gw_deep_perc_vol, 0.0);
        g(stat_gw_flow_vol, 0.0);
        g(stat_gw_max_flow, 0.0);
        g(stat_gw_sum_theta, 0.0);
        g(stat_gw_sum_depth, 0.0);
        g(stat_gw_final_theta, 0.0);
        g(stat_gw_final_depth, 0.0);
        stat_gw_steps.resize(un, 0L);
        g(gw_aquifer, -1);
        g(gw_node, -1);
        g(gw_surf_elev, 0.0);
        g(gw_a1, 0.0);
        g(gw_b1, 0.0);
        g(gw_a2, 0.0);
        g(gw_b2, 0.0);
        g(gw_a3, 0.0);
        g(gw_tw, 0.0);
        g(gw_hstar, -1.0e10);
        g(gw_bot_elev, -1.0e10);
        g(gw_wt_elev, -1.0e10);
        g(gw_upper_moist, -1.0e10);
        g(snowpack, -1);
        g(snow_net_imperv, -1.0);
        g(snow_net_perv, -1.0);
        g(snow_melt_imperv, -1.0);
        g(snow_melt_perv, -1.0);
        g(snow_melt_age_imperv, -1.0);
        g(snow_melt_age_perv, -1.0);
        g(total_lid_area_ft2, 0.0);
        g(lid_return_to_perv_cfs, 0.0);
        g(lid_return_applied_cfs, 0.0);
        g(lid_drain_runon_cfs, 0.0);
        if (conc_n_pollutants > 0) {
            const auto size = un * static_cast<std::size_t>(conc_n_pollutants);
            for (auto* matrix : {&conc, &conc_old, &init_loading, &ponded_qual, &runon_qual_rate,
                                 &lid_drain_runon_qual, &outfall_runon_qual, &washoff_load})
                matrix->resize(size, 0.0);
        }
        if (total_load_n_pollutants > 0)
            total_load.resize(un * static_cast<std::size_t>(total_load_n_pollutants), 0.0);
        if (coverage_n_landuses > 0) {
            const auto size = un * static_cast<std::size_t>(coverage_n_landuses);
            coverage.resize(size, 0.0);
            sweep_last_swept.resize(size, 0.0);
        }
    }

    /**
     * @brief Reserve capacity for `n` subcatchments without changing count().
     *
     * @details Parsing grows these arrays one row at a time via grow_to(),
     *          so each of the ~76 parallel vectors reallocates and copies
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
        if (outlet_node.capacity() >= un)
            return;
        auto r = [&](auto& vec) { vec.reserve(un); };
        r(outlet_node);
        r(outlet_subcatch);
        r(gage);
        r(area);
        r(width);
        r(slope);
        r(curb_length);
        r(rain_scale_factor);
        r(snow_scale_factor);
        r(frac_imperv);
        r(frac_imperv_no_store);
        r(pct_zero);
        r(subarea_runoff_rate);
        r(n_imperv);
        r(n_perv);
        r(ds_imperv);
        r(ds_perv);
        r(subarea_routing);
        r(pct_routed);
        r(infil_model);
        r(infil_p1);
        r(infil_p2);
        r(infil_p3);
        r(infil_p4);
        r(infil_p5);
        r(runoff);
        r(rainfall);
        r(evap_loss);
        r(infil_loss);
        r(ponded_depth);
        r(gw_flow);
        r(snow_depth);
        r(lid_drain_flow);
        r(old_runoff);
        r(old_gw_flow);
        r(old_snow_depth);
        r(old_lid_drain_flow);
        r(runon_inflow);
        r(old_runon_inflow);
        r(runon_rate);
        r(gw_sw_head);
        r(gw_node_avail_flow);
        r(gw_max_infil_vol);
        r(outfall_runon_vol);
        r(rpt_flag);
        r(stat_precip_vol);
        r(stat_gw_time);
        r(stat_runon_vol);
        r(stat_evap_vol);
        r(stat_infil_vol);
        r(stat_imperv_vol);
        r(stat_perv_vol);
        r(stat_runoff_vol);
        r(stat_max_runoff);
        r(stat_gw_infil_vol);
        r(stat_gw_upper_evap_vol);
        r(stat_gw_lower_evap_vol);
        r(stat_gw_deep_perc_vol);
        r(stat_gw_flow_vol);
        r(stat_gw_max_flow);
        r(stat_gw_sum_theta);
        r(stat_gw_sum_depth);
        r(stat_gw_final_theta);
        r(stat_gw_final_depth);
        r(gw_aquifer);
        r(gw_node);
        r(gw_surf_elev);
        r(gw_a1);
        r(gw_b1);
        r(gw_a2);
        r(gw_b2);
        r(gw_a3);
        r(gw_tw);
        r(gw_hstar);
        r(gw_bot_elev);
        r(gw_wt_elev);
        r(gw_upper_moist);
        r(snowpack);
        r(snow_net_imperv);
        r(snow_net_perv);
        r(snow_melt_imperv);
        r(snow_melt_perv);
        r(snow_melt_age_imperv);
        r(snow_melt_age_perv);
        r(total_lid_area_ft2);
        r(lid_return_to_perv_cfs);
        r(lid_return_applied_cfs);
        r(lid_drain_runon_cfs);
        r(outlet_name);
        r(gage_name);
        r(comments);
        r(tags);
        r(stat_gw_steps);
    }

    /**
     * @brief Call @p f with a pointer to every per-subcatchment column member; the one list
     *        erase_at and the delete record's take_row/put_row share (SoaRow.hpp).
     *
     * The pollutant-strided ([sc * np + p]) and land-use-strided ([sc * n_lu + lu]) columns are
     * handled by take_row/put_row.
     */
    template <class F> static void for_each_column(F&& f) {
        f(&SubcatchData::outlet_node);
        f(&SubcatchData::outlet_subcatch);
        f(&SubcatchData::outlet_name);
        f(&SubcatchData::snowpack_name);
        f(&SubcatchData::gage_name);
        f(&SubcatchData::gage);
        f(&SubcatchData::area);
        f(&SubcatchData::width);
        f(&SubcatchData::slope);
        f(&SubcatchData::curb_length);
        f(&SubcatchData::rain_scale_factor);
        f(&SubcatchData::snow_scale_factor);
        f(&SubcatchData::frac_imperv);
        f(&SubcatchData::frac_imperv_no_store);
        f(&SubcatchData::pct_zero);
        f(&SubcatchData::n_imperv);
        f(&SubcatchData::n_perv);
        f(&SubcatchData::ds_imperv);
        f(&SubcatchData::ds_perv);
        f(&SubcatchData::subarea_routing);
        f(&SubcatchData::pct_routed);
        f(&SubcatchData::infil_model);
        f(&SubcatchData::infil_p1);
        f(&SubcatchData::infil_p2);
        f(&SubcatchData::infil_p3);
        f(&SubcatchData::infil_p4);
        f(&SubcatchData::infil_p5);
        f(&SubcatchData::runoff);
        f(&SubcatchData::rainfall);
        f(&SubcatchData::evap_loss);
        f(&SubcatchData::infil_loss);
        f(&SubcatchData::ponded_depth);
        f(&SubcatchData::old_ponded_depth);
        f(&SubcatchData::washoff_vout1);
        f(&SubcatchData::gw_flow);
        f(&SubcatchData::snow_depth);
        f(&SubcatchData::lid_drain_flow);
        f(&SubcatchData::old_runoff);
        f(&SubcatchData::old_gw_flow);
        f(&SubcatchData::old_snow_depth);
        f(&SubcatchData::old_lid_drain_flow);
        f(&SubcatchData::runon_inflow);
        f(&SubcatchData::old_runon_inflow);
        f(&SubcatchData::runon_rate);
        f(&SubcatchData::outfall_runon_vol);
        f(&SubcatchData::gw_sw_head);
        f(&SubcatchData::gw_node_avail_flow);
        f(&SubcatchData::gw_max_infil_vol);
        f(&SubcatchData::subarea_runoff_rate);
        f(&SubcatchData::comments);
        f(&SubcatchData::tags);
        f(&SubcatchData::rpt_flag);
        f(&SubcatchData::stat_precip_vol);
        f(&SubcatchData::stat_runon_vol);
        f(&SubcatchData::stat_gw_time);
        f(&SubcatchData::stat_evap_vol);
        f(&SubcatchData::stat_infil_vol);
        f(&SubcatchData::stat_imperv_vol);
        f(&SubcatchData::stat_perv_vol);
        f(&SubcatchData::stat_runoff_vol);
        f(&SubcatchData::stat_max_runoff);
        f(&SubcatchData::stat_gw_infil_vol);
        f(&SubcatchData::stat_gw_upper_evap_vol);
        f(&SubcatchData::stat_gw_lower_evap_vol);
        f(&SubcatchData::stat_gw_deep_perc_vol);
        f(&SubcatchData::stat_gw_flow_vol);
        f(&SubcatchData::stat_gw_max_flow);
        f(&SubcatchData::stat_gw_sum_theta);
        f(&SubcatchData::stat_gw_sum_depth);
        f(&SubcatchData::stat_gw_final_theta);
        f(&SubcatchData::stat_gw_final_depth);
        f(&SubcatchData::stat_gw_steps);
        f(&SubcatchData::gw_aquifer);
        f(&SubcatchData::gw_node);
        f(&SubcatchData::gw_surf_elev);
        f(&SubcatchData::gw_a1);
        f(&SubcatchData::gw_b1);
        f(&SubcatchData::gw_a2);
        f(&SubcatchData::gw_b2);
        f(&SubcatchData::gw_a3);
        f(&SubcatchData::gw_tw);
        f(&SubcatchData::gw_hstar);
        f(&SubcatchData::gw_bot_elev);
        f(&SubcatchData::gw_wt_elev);
        f(&SubcatchData::gw_upper_moist);
        f(&SubcatchData::snowpack);
        f(&SubcatchData::snow_net_imperv);
        f(&SubcatchData::snow_net_perv);
        f(&SubcatchData::snow_melt_imperv);
        f(&SubcatchData::snow_melt_perv);
        f(&SubcatchData::snow_melt_age_imperv);
        f(&SubcatchData::snow_melt_age_perv);
        f(&SubcatchData::total_lid_area_ft2);
        f(&SubcatchData::lid_return_to_perv_cfs);
        f(&SubcatchData::lid_return_applied_cfs);
        f(&SubcatchData::lid_drain_runon_cfs);
    }

    /**
     * @brief Erase one subcatchment row: every listed column and the strided chunks.
     *
     * Caller separately repairs outlet/gage/snowpack references, names and spatial geometry.
     * Following rows shift down.
     *
     * @param[in] idx Caller-validated existing row index.
     */
    void erase_at(int idx) { (void)take_row(idx); }

    /**
     * @brief Remove a subcatchment's cells from every column, chunks included, and return them as
     *        a one-row SubcatchData. put_row(idx, row) is the exact inverse while the pollutant and
     *        land-use strides are unchanged.
     * @param[in] idx Caller-validated existing subcatchment index.
     */
    SubcatchData take_row(int idx) {
        auto q_conc = soa::take_chunk(conc, idx, conc_n_pollutants);
        auto q_conc_old = soa::take_chunk(conc_old, idx, conc_n_pollutants);
        auto q_init_loading = soa::take_chunk(init_loading, idx, conc_n_pollutants);
        auto q_ponded_qual = soa::take_chunk(ponded_qual, idx, conc_n_pollutants);
        auto q_runon_qual_rate = soa::take_chunk(runon_qual_rate, idx, conc_n_pollutants);
        auto q_lid_drain_runon_qual = soa::take_chunk(lid_drain_runon_qual, idx, conc_n_pollutants);
        auto q_outfall_runon_qual = soa::take_chunk(outfall_runon_qual, idx, conc_n_pollutants);
        auto q_washoff_load = soa::take_chunk(washoff_load, idx, conc_n_pollutants);
        auto load = soa::take_chunk(total_load, idx, total_load_n_pollutants);
        auto l_coverage = soa::take_chunk(coverage, idx, coverage_n_landuses);
        auto l_sweep_last_swept = soa::take_chunk(sweep_last_swept, idx, coverage_n_landuses);
        auto l_sweep_now = soa::take_chunk(sweep_now, idx, coverage_n_landuses);
        auto l_sweep_last_date = soa::take_chunk(sweep_last_date, idx, coverage_n_landuses);
        SubcatchData row = soa::take_row(*this, idx);
        row.conc = std::move(q_conc);
        row.conc_old = std::move(q_conc_old);
        row.init_loading = std::move(q_init_loading);
        row.ponded_qual = std::move(q_ponded_qual);
        row.runon_qual_rate = std::move(q_runon_qual_rate);
        row.lid_drain_runon_qual = std::move(q_lid_drain_runon_qual);
        row.outfall_runon_qual = std::move(q_outfall_runon_qual);
        row.washoff_load = std::move(q_washoff_load);
        row.total_load = std::move(load);
        row.coverage = std::move(l_coverage);
        row.sweep_last_swept = std::move(l_sweep_last_swept);
        row.sweep_now = std::move(l_sweep_now);
        row.sweep_last_date = std::move(l_sweep_last_date);
        return row;
    }

    /**
     * @brief Insert a row taken by take_row back at idx; later subcatchments shift up by one.
     * @param[in] idx Index the row was taken from.
     * @param[in] row Value returned by take_row(idx), taken with the current strides.
     */
    void put_row(int idx, SubcatchData&& row) {
        soa::put_chunk(conc, idx, conc_n_pollutants, row.conc);
        soa::put_chunk(conc_old, idx, conc_n_pollutants, row.conc_old);
        soa::put_chunk(init_loading, idx, conc_n_pollutants, row.init_loading);
        soa::put_chunk(ponded_qual, idx, conc_n_pollutants, row.ponded_qual);
        soa::put_chunk(runon_qual_rate, idx, conc_n_pollutants, row.runon_qual_rate);
        soa::put_chunk(lid_drain_runon_qual, idx, conc_n_pollutants, row.lid_drain_runon_qual);
        soa::put_chunk(outfall_runon_qual, idx, conc_n_pollutants, row.outfall_runon_qual);
        soa::put_chunk(washoff_load, idx, conc_n_pollutants, row.washoff_load);
        soa::put_chunk(total_load, idx, total_load_n_pollutants, row.total_load);
        soa::put_chunk(coverage, idx, coverage_n_landuses, row.coverage);
        soa::put_chunk(sweep_last_swept, idx, coverage_n_landuses, row.sweep_last_swept);
        soa::put_chunk(sweep_now, idx, coverage_n_landuses, row.sweep_now);
        soa::put_chunk(sweep_last_date, idx, coverage_n_landuses, row.sweep_last_date);
        soa::put_row(*this, idx, std::move(row));
    }

    /**
     * @brief Set the pollutant stride and replace positive-sized quality arrays.
     *
     * Always stores conc_n_pollutants; nonpositive counts leave existing vectors unchanged. Zeroes
     * current/old concentrations, initial loading, ponded/run-on/LID drain/outfall return species
     * loads and washoff_load. Allocation failure may leave partial assignments. No pollutant registry update or
     * initial-concentration seeding.
     *
     * @param[in] n_pollutants Pollutants per subcatchment; positive count requires count()*n_pollutants
     *     to fit size_t.
     */
    void resize_quality(int n_pollutants) {
        conc_n_pollutants = n_pollutants;
        if (n_pollutants > 0) {
            auto total = static_cast<std::size_t>(count()) * static_cast<std::size_t>(n_pollutants);
            conc.assign(total, 0.0);
            conc_old.assign(total, 0.0);
            init_loading.assign(total, 0.0);
            ponded_qual.assign(total, 0.0);
            runon_qual_rate.assign(total, 0.0);
            lid_drain_runon_qual.assign(total, 0.0);
            outfall_runon_qual.assign(total, 0.0);
            washoff_load.assign(total, 0.0);
        }
    }

    /**
     * @brief Zero the washoff-load matrix for a positive pollutant count.
     *
     * Does not update conc_n_pollutants or any other quality dimensions; caller keeps strides coherent.
     *
     * @param[in] n_pollutants Positive count allocates count()*n_pollutants entries; <=0 leaves
     *     existing storage untouched.
     */
    void resize_washoff_load(int n_pollutants) {
        if (n_pollutants > 0) {
            washoff_load.assign(
                static_cast<std::size_t>(count()) * static_cast<std::size_t>(n_pollutants), 0.0);
        }
    }

    /**
     * @brief Release excess vector capacity accumulated during parsing.
     */
    void shrink_to_fit() {
        outlet_node.shrink_to_fit();
        outlet_subcatch.shrink_to_fit();
        outlet_name.shrink_to_fit();
        gage.shrink_to_fit();
        area.shrink_to_fit();
        width.shrink_to_fit();
        slope.shrink_to_fit();
        curb_length.shrink_to_fit();
        rain_scale_factor.shrink_to_fit();
        snow_scale_factor.shrink_to_fit();
        frac_imperv.shrink_to_fit();
        frac_imperv_no_store.shrink_to_fit();
        pct_zero.shrink_to_fit();
        subarea_runoff_rate.shrink_to_fit();
        n_imperv.shrink_to_fit();
        n_perv.shrink_to_fit();
        ds_imperv.shrink_to_fit();
        ds_perv.shrink_to_fit();
        subarea_routing.shrink_to_fit();
        pct_routed.shrink_to_fit();

        infil_model.shrink_to_fit();
        infil_p1.shrink_to_fit();
        infil_p2.shrink_to_fit();
        infil_p3.shrink_to_fit();
        infil_p4.shrink_to_fit();
        infil_p5.shrink_to_fit();

        runoff.shrink_to_fit();
        rainfall.shrink_to_fit();
        evap_loss.shrink_to_fit();
        infil_loss.shrink_to_fit();
        ponded_depth.shrink_to_fit();
        gw_flow.shrink_to_fit();
        snow_depth.shrink_to_fit();
        lid_drain_flow.shrink_to_fit();
        old_runoff.shrink_to_fit();
        old_gw_flow.shrink_to_fit();
        old_snow_depth.shrink_to_fit();
        old_lid_drain_flow.shrink_to_fit();
        runon_inflow.shrink_to_fit();
        old_runon_inflow.shrink_to_fit();
        runon_rate.shrink_to_fit();
        outfall_runon_vol.shrink_to_fit();
        gw_sw_head.shrink_to_fit();
        gw_node_avail_flow.shrink_to_fit();
        gw_max_infil_vol.shrink_to_fit();

        comments.shrink_to_fit();
        tags.shrink_to_fit();

        rpt_flag.shrink_to_fit();

        stat_precip_vol.shrink_to_fit();
        stat_gw_time.shrink_to_fit();
        stat_runon_vol.shrink_to_fit();
        stat_evap_vol.shrink_to_fit();
        stat_infil_vol.shrink_to_fit();
        stat_imperv_vol.shrink_to_fit();
        stat_perv_vol.shrink_to_fit();
        stat_runoff_vol.shrink_to_fit();
        stat_max_runoff.shrink_to_fit();

        gw_aquifer.shrink_to_fit();
        gw_node.shrink_to_fit();
        gw_surf_elev.shrink_to_fit();
        gw_a1.shrink_to_fit();
        gw_b1.shrink_to_fit();
        gw_a2.shrink_to_fit();
        gw_b2.shrink_to_fit();
        gw_a3.shrink_to_fit();
        gw_tw.shrink_to_fit();
        gw_hstar.shrink_to_fit();
        gw_bot_elev.shrink_to_fit();
        gw_wt_elev.shrink_to_fit();
        gw_upper_moist.shrink_to_fit();
        snowpack.shrink_to_fit();
        snow_net_imperv.shrink_to_fit();
        snow_net_perv.shrink_to_fit();
        snow_melt_imperv.shrink_to_fit();
        snow_melt_perv.shrink_to_fit();
        snow_melt_age_imperv.shrink_to_fit();
        snow_melt_age_perv.shrink_to_fit();

        conc.shrink_to_fit();
        conc_old.shrink_to_fit();
        ponded_qual.shrink_to_fit();
        runon_qual_rate.shrink_to_fit();
        lid_drain_runon_qual.shrink_to_fit();
        outfall_runon_qual.shrink_to_fit();
        washoff_load.shrink_to_fit();
        total_load.shrink_to_fit();
        coverage.shrink_to_fit();
        sweep_last_swept.shrink_to_fit();
    }

    /**
     * @brief Snapshot runoff-step discharge, run-on, concentration and ponded depth.
     *
     * Copies runoff/runon_inflow/conc/ponded_depth to corresponding old arrays, which must already be
     * long enough. Call once per runoff evaluation so routing-step interpolation retains its original
     * endpoints; no allocation.
     */
    void save_state() noexcept {
        std::copy(runoff.begin(), runoff.end(), old_runoff.begin());
        std::copy(runon_inflow.begin(), runon_inflow.end(), old_runon_inflow.begin());
        std::copy(conc.begin(), conc.end(), conc_old.begin());
        std::copy(ponded_depth.begin(), ponded_depth.end(), old_ponded_depth.begin());
    }

    /**
     * @brief Clear the subcatchment dynamic arrays visited here.
     *
     * Zeroes runoff/rain/evap/infiltration, ponded depth, old runoff/GW/snow/LID values, run-on and
     * current/old concentrations/washoff loads. Snow net/melt/age channels become -1 (unresolved). Does
     * not rebuild initial stores, reset statistics or clear all pending outfall/LID/ponded-quality
     * accumulators; wider initialization owns those.
     */
    void reset_state() noexcept {
        std::fill(runoff.begin(), runoff.end(), 0.0);
        std::fill(rainfall.begin(), rainfall.end(), 0.0);
        std::fill(snow_net_imperv.begin(), snow_net_imperv.end(), -1.0);
        std::fill(snow_net_perv.begin(), snow_net_perv.end(), -1.0);
        std::fill(snow_melt_imperv.begin(), snow_melt_imperv.end(), -1.0);
        std::fill(snow_melt_perv.begin(), snow_melt_perv.end(), -1.0);
        std::fill(snow_melt_age_imperv.begin(), snow_melt_age_imperv.end(), -1.0);
        std::fill(snow_melt_age_perv.begin(), snow_melt_age_perv.end(), -1.0);
        std::fill(evap_loss.begin(), evap_loss.end(), 0.0);
        std::fill(infil_loss.begin(), infil_loss.end(), 0.0);
        std::fill(ponded_depth.begin(), ponded_depth.end(), 0.0);
        std::fill(old_runoff.begin(), old_runoff.end(), 0.0);
        std::fill(old_gw_flow.begin(), old_gw_flow.end(), 0.0);
        std::fill(snow_depth.begin(), snow_depth.end(), 0.0);
        std::fill(old_snow_depth.begin(), old_snow_depth.end(), 0.0);
        std::fill(lid_drain_flow.begin(), lid_drain_flow.end(), 0.0);
        std::fill(old_lid_drain_flow.begin(), old_lid_drain_flow.end(), 0.0);
        std::fill(runon_inflow.begin(), runon_inflow.end(), 0.0);
        std::fill(old_runon_inflow.begin(), old_runon_inflow.end(), 0.0);
        std::fill(runon_rate.begin(), runon_rate.end(), 0.0);
        std::fill(gw_sw_head.begin(), gw_sw_head.end(), 0.0);
        std::fill(gw_node_avail_flow.begin(), gw_node_avail_flow.end(), 0.0);
        std::fill(washoff_load.begin(), washoff_load.end(), 0.0);
        std::fill(conc.begin(), conc.end(), 0.0);
        std::fill(conc_old.begin(), conc_old.end(), 0.0);
    }
};

} /* namespace openswmm */

#endif /* OPENSWMM_ENGINE_SUBCATCH_DATA_HPP */
