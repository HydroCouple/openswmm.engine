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
 * @file      NodeData.hpp
 * @brief     Structure-of-Arrays (SoA) storage for all node types.
 *
 * @details Replaces the global `Node[]` array and `TNode`/`TJunct`/`TOutfall`/
 *          `TStorage` structs from src/solver/objects.h with a data-oriented
 *          layout. Parallel arrays improve cache efficiency for the hydraulic
 *          solver, which typically touches a subset of fields across all nodes.
 *
 * Node types supported:
 * - JUNCTION   — standard junction node
 * - OUTFALL    — open boundary condition
 * - DIVIDER    — flow diversion node
 * - STORAGE    — storage unit (pond/tank)
 *
 * @see Legacy reference: src/solver/objects.h  — TNode, TJunct, TOutfall, TStorage
 * @see Legacy reference: src/solver/globals.h  — Node[], Nnodes[]
 * @ingroup engine_data
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

/**
 * @defgroup engine_data Engine data model
 * @brief Parallel storage, resolved model records and simulation state.
 * @ingroup new_engine
 */

#ifndef OPENSWMM_ENGINE_NODE_DATA_HPP
#define OPENSWMM_ENGINE_NODE_DATA_HPP

#include <vector>
#include <cstdint>
#include <limits>
#include <string>
#include <algorithm>

#include "SoaRow.hpp"

namespace openswmm {

// ============================================================================
// Node type enumeration
// ============================================================================

/**
 * @brief Node type codes.
 * @see Legacy: NodeType in src/solver/enums.h
 */
enum class NodeType : int8_t { JUNCTION = 0, OUTFALL = 1, DIVIDER = 2, STORAGE = 3 };

/**
 * @brief Outfall boundary condition type.
 * @see Legacy: OutfallType in src/solver/enums.h
 */
enum class OutfallType : int8_t { FREE = 0, NORMAL = 1, FIXED = 2, TIDAL = 3, TIMESERIES = 4 };

/**
 * @brief Flow divider type.
 * @see Legacy: DividerType in src/solver/enums.h
 */
enum class DividerType : int8_t {
    CUTOFF = 0,
    OVERFLOW_DIV = 1, ///< Renamed from OVERFLOW to avoid macOS math.h macro collision
    TABULAR = 2,
    WEIR = 3
};

/**
 * @brief Storage-unit surface-area relation.
 *
 * @details Values mirror legacy `enum StorageType` (src/legacy/engine/enums.h:833-847)
 *          ordinal-for-ordinal, so the int carried by the C API is the same code the
 *          legacy solver uses.
 *
 *          The relation determines how the StorageData a/b/c coefficients are read —
 *          they are **overloaded**:
 *            - FUNCTIONAL:            Area = c + a*d^b        (power law)
 *            - CYLINDRICAL..PYRAMIDAL: Area = c + a*d + b*d²   (quadratic)
 *          See StorageGeometry.hpp for the raw-parameter → coefficient mapping.
 *
 * @see Legacy: StorageType in src/legacy/engine/enums.h
 */
enum class StorageShape : int8_t {
    TABULAR = 0,     ///< Area vs. depth from a curve (StorageData::curve)
    FUNCTIONAL = 1,  ///< Area = c + a*d^b
    CYLINDRICAL = 2, ///< Elliptical cylinder  (p1 = major axis, p2 = minor axis)
    CONICAL = 3,     ///< Elliptical cone      (p1, p2 = base axes, p3 = side slope)
    PARABOLOID = 4,  ///< Elliptical paraboloid(p1, p2 = top axes,  p3 = height ≠ 0)
    PYRAMIDAL = 5    ///< Rectangular pyramid  (p1 = length, p2 = width, p3 = side slope)
};

// ============================================================================
// NodeData — SoA layout
// ============================================================================

/**
 * @brief Structure-of-Arrays storage for all nodes.
 *
 * @details All parallel arrays are indexed by node index [0, count).
 *          Use SimulationContext::node_names to translate name → index.
 *
 * Fields are divided into:
 * - **Static properties** (set during input parsing, not changed during sim)
 * - **State variables** (updated each timestep by the hydraulic solver)
 * - **Cumulative statistics** (totals updated each timestep)
 *
 * @ingroup engine_data
 */
struct NodeData {

    // -----------------------------------------------------------------------
    // Static properties — set at parse time
    // -----------------------------------------------------------------------

    /** @brief Node type for each node. */
    std::vector<NodeType> type;

    /**
     * @brief Invert elevation (project length units).
     * @see Legacy: Node[i].invertElev
     */
    std::vector<double> invert_elev;

    /**
     * @brief Full depth of the node (project length units).
     * @see Legacy: Node[i].fullDepth
     */
    std::vector<double> full_depth;

    /**
     * @brief The full depth the model states, for a node whose full_depth the open raised to a
     *        connected link's crown (legacy link_validate); NaN where full_depth is as stated.
     *        Internal units. Saves write it, so a save keeps what was authored; a depth stated
     *        after the open (set_full_depth()) clears it.
     */
    std::vector<double> full_depth_authored;

    /**
     * @brief Initial water depth (project length units).
     * @see Legacy: Node[i].initDepth
     */
    std::vector<double> init_depth;

    /**
     * @brief Maximum depth allowed at the node (ponding or surcharge limit).
     * @see Legacy: Node[i].surDepth
     */
    std::vector<double> sur_depth;

    /**
     * @brief Ponding area at the surface (sq project length units).
     * @see Legacy: Node[i].pondedArea
     */
    std::vector<double> ponded_area;
    std::vector<double>
        storage_area; ///< Physical junction area (ft2); zero retains legacy behavior.

    /**
     * @brief Virtual-junction flag (0 = regular node, 1 = virtual junction).
     *
     * @details A virtual junction is a zero-storage, momentum-transmitting
     *          JUNCTION connecting exactly two conduits of identical cross
     *          section (INP section [VIRTUAL_JUNCTIONS]). The NodeType stays
     *          JUNCTION so the binary .out type-code space is unchanged.
     *          Refactored engine only — the legacy engine has no support.
     */
    std::vector<uint8_t> is_virtual;

    /**
     * @brief Inlet-junction flag (0 = plain node, 1 = inlet junction).
     *
     * @details An inlet junction is a virtual junction (`is_virtual` is always
     *          set alongside this flag) that additionally carries a street
     *          inlet: it sits between two STREET conduits and diverts captured
     *          gutter flow to a separate capture node through the usage row
     *          `InletUsageStore::find_by_node_host(idx)` (INP section
     *          [INLET_JUNCTIONS]). Refactored engine only.
     */
    std::vector<uint8_t> is_inlet;

    /**
     * @brief Rendering-only rim (ground) depth above the invert, project
     *        length units. 0 = unset.
     *
     * @details Optional third token of a [VIRTUAL_JUNCTIONS] row. A virtual
     *          junction's `full_depth` is derived — it is always the shared
     *          pipe crown — which makes every ground/terrain line a viewer
     *          draws collapse to the crown at the break point. This field
     *          carries the surface elevation for those drawings and nothing
     *          else: it is written by the input and edit paths and read only
     *          by renderers. No hydraulics, routing, reporting or output-file
     *          code may read it, so a model produces bit-identical results
     *          whether or not it is supplied.
     */
    std::vector<double> rim_depth;

    // -----------------------------------------------------------------------
    // Node subtype properties (storage / outfall / divider)
    // -----------------------------------------------------------------------
    // Relational node refactor (Phase 4): the wide per-node storage_* / outfall_*
    // / divider_* / exfil_* arrays that used to live here have been REMOVED. They
    // now live in the dense relational side-tables (StorageData / OutfallData /
    // DividerData in NodeSubtypes.hpp), sized to the count of each subtype and
    // joined to base nodes by node_idx — the memory win of the refactor. Only the
    // base `type[i]` discriminator remains on NodeData. See
    // docs/relational/RELATIONAL_NODE_REFACTOR_PLAN.md.

    // -----------------------------------------------------------------------
    // State variables — updated each timestep
    // -----------------------------------------------------------------------

    /**
     * @brief Current water depth above invert (project length units).
     * @see Legacy: Node[i].newDepth
     */
    std::vector<double> depth;

    /**
     * @brief Current water surface head (project length units = invert + depth).
     * @see Legacy: Node[i].newHead
     */
    std::vector<double> head;

    /**
     * @brief Current water volume (project volume units).
     * @see Legacy: Node[i].newVolume
     */
    std::vector<double> volume;

    /**
     * @brief Water a junction holds above its crown under NODE_CONTINUITY SEMI_IMPLICIT, beside
     *        `volume` (ft3).
     * @details Eq. 3-45 stores a surcharged junction's head change over the conduits' crown-cutoff
     *          surface area; DWSolver::commitNodeDepthState books that water here. `volume` keeps
     *          the legacy convention untouched, so no hydraulic reader sees it; the junction's
     *          water is volume + held_volume (reported volume, mass balance, node mixing). Zero
     *          below the crown and for every other node and option.
     */
    std::vector<double> held_volume;

    /**
     * @brief Current lateral inflow (project flow units).
     * @see Legacy: Node[i].newLatFlow
     */
    std::vector<double> lat_flow;

    /**
     * @brief User-forced lateral inflow set via the API (project flow units).
     *
     * Unlike lat_flow, this is not cleared between routing steps.  The
     * value persists until the user explicitly changes it and is added
     * to lat_flow at each routing step.
     */
    std::vector<double> user_lat_flow;

    // -----------------------------------------------------------------------
    // Decomposed lateral inflow sources
    // Each source process writes to its own buffer.
    // assembleLateralInflows() sums them all into lat_flow.
    // -----------------------------------------------------------------------

    /** @brief Interpolated surface runoff from subcatchments (project flow units). */
    std::vector<double> runoff_inflow;

    /** @brief Interpolated groundwater flow from subcatchments (project flow units). */
    std::vector<double> gw_inflow;

    /** @brief External (timeseries/baseline) inflows (project flow units). */
    std::vector<double> ext_inflow;

    /** @brief Dry weather flow inflows (project flow units). */
    std::vector<double> dwf_inflow;

    /** @brief RDII unit hydrograph inflows (project flow units). */
    std::vector<double> rdii_inflow;

    /** @brief Interface file (upstream model coupling) inflows (project flow units). */
    std::vector<double> iface_inflow;

    /**
     * @brief 2D ↔ 1D coupling exchange flow at the node (project flow units).
     *
     * @details Signed: positive = 2D → 1D (surface drainage into the node),
     *          negative = 1D → 2D (surcharge spill onto the surface).
     *          Written by SurfaceRouter2D::advancePostRouting at the end of
     *          step N; read by assembleLateralInflows at the start of step
     *          N+1 (so the value persists across the step boundary and is
     *          consumed exactly once by the DW solver).
     *
     *          For mass-balance accounting the signed value is split:
     *          - positive side folds into step_ext_inflow → routing_external
     *          - negative side folds into routing_flooding (absolute value)
     *
     *          This replaces the earlier scheme of routing coupling Q through
     *          forcing.node_lat_inflow_value, which conflated user forcing
     *          with 2D coupling and dropped the negative (1D→2D) volume from
     *          the mass balance entirely.
     *
     * @see docs/1D_2D_COUPLING_GATE_REVIEW.md §11
     */
    std::vector<double> coupling_inflow;

    /**
     * @brief Pending 1D↔2D exchange VOLUME for the next routing step (1D units, ft³).
     *
     * @details The exchange is carried across the staggered-coupling step boundary
     *          as a volume (not a rate) so it stays mass-conservative under
     *          VARIABLE_STEP: the producer (computeCouplingExchange / the live-RHS
     *          booking) writes Q·dt here at the end of step N; the consumer
     *          (assembleLateralInflows) re-derives the rate coupling_inflow =
     *          coupling_volume/dt at the start of step N+1 and clears this, so the
     *          1D node receives exactly the volume 2D exchanged regardless of how
     *          the timestep changes. Signed: + = 2D→1D drain, − = 1D→2D spill.
     *          In-memory only (not serialized to hotstart). See plan / review §11.
     */
    std::vector<double> coupling_volume;
    /// G-X2 (2026-09-19): 1 when the node has a two-zone aquifer bed under
    /// it (a `[2D_AQUIFER_NODE]` row or auto-enrolment). A storage node so
    /// flagged exchanges through the conductance channel and its own
    /// exfiltration is skipped (one owner). Empty until the 2D router
    /// resolved an aquifer.
    std::vector<uint8_t> aquifer2d_bed;

    /**
     * @brief Delivery queue for the 1D↔2D junction exchange (1D units, ft³).
     *
     * @details SurfaceRouter2D::fireAdvanceWindow moves each fired window's
     *          coupling_volume here after the 2D mass-balance ledger books it;
     *          assembleLateralInflows drains the queue at the uniform rate
     *          queue / SimulationContext::coupling_delivery_remaining, so a
     *          multi-step advance window's exchange volume arrives spread over
     *          the following routing steps instead of as a single-step pulse
     *          (window/routing-step × the physical rate — which flooded small
     *          junctions instantly and drove a per-window drain/spill churn).
     *          Degenerates exactly to the legacy one-step delivery when the 2D
     *          advance fires every routing step (delivery window ≤ routing
     *          step). Signed like coupling_volume: + = 2D→1D drain, − = 1D→2D
     *          spill. In-memory only (not serialized to hotstart).
     */
    std::vector<double> coupling_queue;

    /**
     * @brief Head response of a 2D-coupled node to a held inflow, for COUPLING_EQUALIZE.
     *
     * @details The dynamic wave node update moves a node's head by Q·T / (A + θ·T·K) for an
     *          inflow Q held over T: A is the surface area the update divides by (a storage
     *          node's own surface, a junction's MIN_SURFAREA or slot area), K the connected
     *          links' Σdq/dh (without the 2D exchange's own sensitivity) and θ runs from ½ at a
     *          free surface to 1 at a sealed, surcharged junction. equalize_area (ft²) is A and
     *          equalize_rate (ft²/s) is θ·K, as of the last iteration of the last routing step.
     *          SurfaceRouter2D::publishEqualizeAreas sizes the cap with them. Zero on every
     *          uncoupled node and until the first dynamic wave step, where the cap keeps its
     *          pond-area floor. Storage nodes publish it since 2027-01-01 (issue #491).
     */
    std::vector<double> equalize_area;
    std::vector<double> equalize_rate;

    /**
     * @brief S3 — species MASS queue for the 2D→1D junction drain, per
     *        (node, pollutant), 1D mass units (conc × ft³).
     * @details Filled by SurfaceRouter2D from the marcher's per-point
     *          `exch_mass` (2D→1D drains only, at the CELL's concentration);
     *          drained by assembleLateralInflows with the SAME rule as
     *          `coupling_queue` (uniform rate over the remaining delivery span,
     *          flushed when remaining ≤ dt) so mass and water arrive in the
     *          same proportions. Flat 2D `[node * n_pollutants + pollutant]`.
     *          Never negative: a 1D→2D spill removes mass from the node
     *          IMPLICITLY through the reduced mixing volume (the CSTR takes
     *          every outflow at the mixed concentration), so no debit is
     *          queued for it. In-memory only.
     */
    std::vector<double> coupling_qual_queue;
    /** @brief S3 — this step's delivered 2D→1D species mass RATE per
     *  (node, pollutant) (mass/sec); read by QualitySolver::addCouplingLoads(). */
    std::vector<double> coupling_qual_inflow;

    /**
     * @brief S4 — the tuple's age-volume and temperature-volume halves,
     *        per node (age·ft³ / °C·ft³ queued; age·ft³/s / °C·ft³/s
     *        delivered). Same queue/drain rule as `coupling_qual_queue`;
     *        consumed by addCouplingLoads into `node_age_vol_in` /
     *        `node_temp_vol_in` when the 2D surface carries the row
     *        (`coupling_tuple_age` / `coupling_tuple_temp`), which replaces
     *        the EXTERNAL_INFLOW stand-in S3 used. Sized with the node
     *        count (cheap); untouched on decks without a 2D surface.
     */
    std::vector<double> coupling_age_vol_queue;
    std::vector<double> coupling_temp_vol_queue;
    std::vector<double> coupling_age_vol_inflow;
    std::vector<double> coupling_temp_vol_inflow;

    /**
     * @brief GROSS water of the 1D<->2D exchange, beside the NET `coupling_queue` the
     *        hydraulics take (1D ft3 queued; ft3/s delivered). `coupling_drain_queue` holds the
     *        water that carried `coupling_qual_queue`'s mass in (2D drains and aquifer bed
     *        inflow); `coupling_spill_queue` the 2D spill. Same queue/drain rule as
     *        `coupling_qual_queue`, so the quality mix divides delivered mass by the water that
     *        carried it. Mixed with the net instead, mass queued by a drain window could arrive
     *        after a spill window had netted its water away, and a near-empty node divided it by
     *        almost nothing. Used only while `coupling_gross` is set.
     */
    std::vector<double> coupling_drain_queue;
    std::vector<double> coupling_spill_queue;
    std::vector<double> coupling_drain_inflow;
    std::vector<double> coupling_spill_outflow;
    /// Set by SurfaceRouter2D while it queues the gross drain/spill water; the passive exchange
    /// and the FV transport keep the paired net delivery and leave it clear.
    bool coupling_gross = false;
    bool coupling_tuple_age = false; ///< set by SurfaceRouter2D at initialize
    bool coupling_tuple_temp = false;

    // -----------------------------------------------------------------------
    // Quality mass inflow assembly arrays
    // assembleQualityInflows() writes these; mixAtNodes() reads them.
    // -----------------------------------------------------------------------

    /** @brief Accumulated quality mass inflow rate per (node, pollutant).
     *  @details Flat 2D: [node * n_pollutants + pollutant]. Units: mass/sec. */
    std::vector<double> qual_mass_in;

    /** @brief Accumulated volume inflow rate per node (ft3/sec). */
    std::vector<double> qual_vol_in;

    /**
     * @brief Routing interface file quality mass rate per (node, pollutant) (mass/sec).
     * @details Written by iface::InterfaceManager::readInflows() each routing
     *          step (cleared in clearInflowSources()); read by
     *          QualitySolver::addIfaceLoads() → added to qual_mass_in.
     *          Flat 2D: [node * n_pollutants + pollutant].
     * @see Legacy: routing.c addIfaceInflows() quality portion
     */
    std::vector<double> iface_qual_mass;

    /**
     * @brief Direct external inflow quality mass rate per (node, pollutant)
     *        (mass/sec).
     * @details Written by inflow::InflowSolver::evaluate() each routing step
     *          from the `[INFLOWS]` CONCEN/MASS rows (cleared in
     *          clearInflowSources()); read by
     *          QualitySolver::addExtInflowLoads() → added to qual_mass_in.
     *          Flat 2D: [node * n_pollutants + pollutant]. CONCEN rows are
     *          already multiplied by the node's external flow inflow, so this
     *          is a mass rate for either row type.
     * @see Legacy: routing.c addExternalInflows() pollutant portion
     */
    std::vector<double> ext_qual_mass;

    /**
     * @brief Per-node DWF pollutant mass-rate ADJUSTMENT (mass/sec), net of
     *        the global default: row mass (q·pattern-adjusted value) minus
     *        q·Pollut.dwfConcen when the global default is set. Adding it on
     *        top of the global-default DWF load reproduces legacy
     *        addDryWeatherInflows' add-row-then-subtract-default exactly.
     *        Flat 2D: [node * n_pollutants + pollutant].
     * @see Legacy: routing.c addDryWeatherInflows() pollutant portion
     */
    std::vector<double> dwf_qual_mass;

    /**
     * @brief LID drain quality mass rate per (node, pollutant) (mass/sec).
     * @details Set once per runoff step (cleared at runoff step start); read
     *          each routing step by addWetWeatherLoads() → added to qual_mass_in.
     *          Flat 2D: [node * n_pollutants + pollutant].
     *          Covers drain-to-node and drain-to-subcatch (routed to outlet node).
     *          Matches legacy lid_addDrainInflow() / lid_addDrainRunon() quality.
     * @see Legacy: lid.c lid_addDrainInflow(), lid_addDrainRunon()
     */
    std::vector<double> lid_drain_qual_load;

    /**
     * @brief LID drain volume inflow rate per node (ft3/sec).
     * @details Set once per runoff step; read each routing step by
     *          addWetWeatherLoads() → added to qual_vol_in (denominator for mixing).
     * @see Legacy: lid.c lid_addDrainInflow() Node[k].newLatFlow contribution
     */
    std::vector<double> lid_drain_qual_vol;
    /// Previous runoff step's lid_drain_qual_load, for legacy
    /// lid_addDrainInflow's routing-step interpolation:
    ///   w = (1-f)*oldDrainFlow*oldQual + f*newDrainFlow*newQual
    /// (lid.c). Rolled from the current arrays at the top of each runoff
    /// step, before A6b refills them.
    std::vector<double> lid_drain_qual_load_old;
    /// Previous runoff step's lid_drain_qual_vol (the q half of the pair).
    std::vector<double> lid_drain_qual_vol_old;
    /**
     * @brief LID drain WATER inflow rate per node (ft3/sec) — the routing
     *        twin of `lid_drain_qual_vol`.
     * @details Set once per runoff step by the LID block in stepRunoff() and
     *          read by assembleLateralInflows() every routing step until the
     *          next runoff step overwrites it. It is NOT `ext_inflow`: that
     *          array is cleared by clearInflowSources() at the top of every
     *          routing step, i.e. AFTER stepRunoff has added to it, so a drain
     *          booked there never reached the network (LID fix round,
     *          2026-08-30 — every drain-to-node case, not only the target-less
     *          one). Legacy books it as Node.newLatFlow + EXTERNAL_INFLOW.
     */
    std::vector<double> lid_drain_inflow;

    // -----------------------------------------------------------------------
    // Per-node quality state — flat 2D: [node * n_pollutants + pollutant]
    // -----------------------------------------------------------------------

    /**
     * @brief Current quality concentration at each node.
     * @details Size = n_nodes * n_pollutants.
     * @see Legacy: Node[i].newQual[]
     */
    std::vector<double> conc;

    /** @brief Previous-step quality at each node. */
    std::vector<double> conc_old;

    /** @brief Hydraulic residence time for storage nodes (seconds). */
    std::vector<double> hrt;

    /**
     * @brief User-forced quality mass flux at each node (mass/sec).
     *
     * @details Flat 2D: [node * n_pollutants + pollutant].
     *          Unlike the transient forcing in ForcingData, this persists
     *          until the user explicitly changes it and is applied as an
     *          additive mass source at each routing step (analogous to
     *          user_lat_flow for flow).
     */
    std::vector<double> user_conc_mass_flux;

    /** @brief Number of pollutants in the quality arrays. */
    int conc_n_pollutants = 0;

    /**
     * @brief Current total inflow to the node (project flow units).
     * @see Legacy: Node[i].inflow
     */
    std::vector<double> inflow;

    /**
     * @brief Current total outflow from the node (project flow units).
     * @see Legacy: Node[i].outflow
     */
    std::vector<double> outflow;

    /**
     * @brief Current overflow / ponded flow (project flow units).
     * @see Legacy: Node[i].overflow
     */
    std::vector<double> overflow;

    /**
     * @brief Node losses (evaporation + seepage) (project flow units).
     * @see Legacy: Node[i].losses
     */
    std::vector<double> losses;

    /**
     * @brief Crown elevation — top of highest connecting conduit (project length units).
     * @see Legacy: Node[i].crownElev
     */
    std::vector<double> crown_elev;

    /**
     * @brief legacy Node.degree: the OUTFLOW-link count (toposort_sortLinks,
     *        a reversed conduit counted from its other end, an outfall's
     *        link at its downstream node), negated under the dynamic wave
     *        for a node with no inflow links (validateGeneralLayout):
     *        < 0 headwater (EXTRAN surcharge corr 0.6), == 0 terminal.
     *        Set in SWMMEngine::initialize (the resolver's connectivity
     *        count is provisional).
     * @see Legacy: Node[i].degree
     */
    std::vector<int> degree;

    /**
     * @brief Net inflow from previous timestep (inflow - outflow) for averaging.
     * @see Legacy: Node[i].oldNetInflow
     */
    std::vector<double> old_net_inflow;

    /**
     * @brief Full volume at node (project volume units).
     * @see Legacy: Node[i].fullVolume
     */
    std::vector<double> full_volume;

    /**
     * @brief Full volume in the LEGACY convention (legacy Node.fullVolume as
     *        node_validate leaves it): 0 for junctions, outfalls and dividers,
     *        the pump curve's maximum volume for a Type-1 pump's wet well
     *        (link.c:1529), the curve volume for storage.
     *
     * The dynamic wave books node volume in this convention, so a ponded
     * junction holds only the water above its rim and a plain junction none;
     * that is what the .out NODE_VOLUME, the routing mass balance, control
     * rules and quality mixing see. full_volume keeps MIN_SURFAREA*fullDepth
     * for junctions because the FV mesh derives its node area from it.
     */
    std::vector<double> rpt_full_volume;

    // -----------------------------------------------------------------------
    // Previous-step state (for output interpolation / CFL checks)
    // -----------------------------------------------------------------------

    /** @brief Depth at the previous timestep. */
    std::vector<double> old_depth;

    /** @brief Volume at the previous timestep. */
    std::vector<double> old_volume;
    /// held_volume at the start of the routing step (save_hyd_state).
    std::vector<double> old_held_volume;

    /** @brief Lateral flow at the previous timestep. */
    std::vector<double> old_lat_flow;

    /**
     * @brief Total inflow at the previous timestep (for output interpolation).
     * @see Legacy: Node[i].oldFlowInflow (node.c:294, node_getResults node.c:491)
     */
    std::vector<double> old_inflow;

    // -----------------------------------------------------------------------
    // Per-object INP comment
    // -----------------------------------------------------------------------

    /**
     * @brief Object comment from the INP file (lines with a single ';' prefix
     *        immediately above this object's data row).
     *
     * @details Multiple comment lines are joined by the literal two-character
     *          token "\\n" (backslash + n).  Empty string means no comment.
     *          Written back to INP by InpWriter as one ';'-prefixed row per
     *          part.  Also stored verbatim in the GeoPackage 'comment' column.
     */
    std::vector<std::string> comments;

    /**
     * @brief Per-object tag from the INP `[TAGS]` section.
     *
     * @details Free-form string label, used by GUIs for filtering and grouping
     *          (e.g. catchment-name labels, asset IDs, user-defined groups).
     *          Empty string means no tag. Written back to INP by InpWriter as
     *          a `Node <name> <tag>` row in `[TAGS]`. Index-keyed (per-`NodeData`
     *          field) so `swmm_node_rename` keeps the tag attached — the
     *          earlier name-keyed `SimulationContext::node_tags` map lost
     *          tags on rename.
     */
    std::vector<std::string> tags;

    // -----------------------------------------------------------------------
    // Report flag — per-object output filter
    // -----------------------------------------------------------------------

    /** @brief Whether this node is included in report/output (0=no, 1=yes).
     *  @see Legacy: Node[j].rptFlag */
    std::vector<char> rpt_flag;

    // -----------------------------------------------------------------------
    // Cumulative statistics
    // -----------------------------------------------------------------------

    /**
     * @brief Total volume of water lost as overflow (project volume units).
     * @see Legacy: NodeStats[i].volFlooded
     */
    std::vector<double> stat_vol_flooded;

    /**
     * @brief Total duration the node was flooded (seconds).
     * @see Legacy: NodeStats[i].timeFlooded
     */
    std::vector<double> stat_time_flooded;

    /**
     * @brief Maximum reported depth (project length units).
     * @see Legacy: NodeStats[i].maxDepth
     */
    std::vector<double> stat_max_depth;

    /**
     * @brief Maximum reported overflow rate (project flow units).
     * @see Legacy: NodeStats[i].maxOverflow
     */
    std::vector<double> stat_max_overflow;

    /** @brief Date/time when maximum overflow occurred (OADate (days since 12/30/1899)). */
    std::vector<double> stat_max_overflow_date;

    /// Cumulative depth for computing average (project length units × seconds).
    /// @see Legacy: NodeStats[i].avgDepth
    std::vector<double> stat_sum_depth;

    /// Cumulative stored volume for computing average (internal ft³), storage nodes
    /// only. Accumulated per routing step alongside stat_sum_depth so the Storage
    /// Volume Summary's average is the true time-average of the node's nonlinear
    /// volume, not volume-of-the-average-depth (which understates a convex curve).
    /// @see Legacy: StorageStats[k].avgVol
    std::vector<double> stat_sum_volume;
    std::vector<double>
        stat_storage_max_volume; ///< Maximum stored volume, capped at full volume (ft3).
    std::vector<double> stat_storage_max_volume_date; ///< Date of the first maximum stored volume.

    /// Date/time when maximum depth occurred (OADate (days since 12/30/1899)).
    /// @see Legacy: NodeStats[i].maxDepthDate
    std::vector<double> stat_max_depth_date;

    /// Maximum reported depth (used for output-step max tracking).
    /// @see Legacy: NodeStats[i].maxRptDepth
    std::vector<double> stat_max_rpt_depth;

    /// Date/time when maximum total inflow occurred (OADate (days since 12/30/1899)).
    /// @see Legacy: NodeStats[i].maxInflowDate
    std::vector<double> stat_max_inflow_date;

    /// Total time node was surcharged (seconds).
    /// @see Legacy: NodeStats[i].timeSurcharged
    std::vector<double> stat_time_surcharged;

    /// Maximum surcharge height above crown (project length units).
    /// @see Legacy: NodeStats[i].maxDepth - Node[i].fullDepth
    std::vector<double> stat_max_surcharge_height;

    /**
     * @brief Outfall cumulative average flow (flow units × reporting periods).
     * @see Legacy: OutfallStats[k].avgFlow
     */
    std::vector<double> stat_outfall_avg_flow;

    /// Maximum lateral inflow at each node (project flow units).
    /// @see Legacy: NodeStats[i].maxLatFlow
    std::vector<double> stat_max_lat_inflow;

    /// Maximum total inflow at each node (project flow units).
    /// @see Legacy: NodeStats[i].maxInflow
    std::vector<double> stat_max_total_inflow;

    /// Peak outflow released by a storage unit (project flow units). Storage
    /// only; stays zero elsewhere. Tracked separately from inflow because a
    /// pond's whole purpose is that the two differ.
    /// @see Legacy: StorageStats[k].maxFlow (stats.c:588)
    std::vector<double> stat_storage_max_outflow;

    /// Cumulative lateral inflow volume at each node (ft3).
    /// @see Legacy: NodeStats[i].totLatFlow
    std::vector<double> stat_lat_inflow_vol;

    /// Cumulative total inflow volume at each node (ft3).
    std::vector<double> stat_total_inflow_vol;

    /// Cumulative total outflow volume at each node (ft3).
    /// @see Legacy: NodeOutflow[j]
    std::vector<double> stat_total_outflow_vol;

    /**
     * @brief Outfall maximum flow (project flow units).
     * @see Legacy: OutfallStats[k].maxFlow
     */
    std::vector<double> stat_outfall_max_flow;

    /**
     * @brief Outfall number of non-zero flow periods.
     * @see Legacy: OutfallStats[k].totalPeriods
     */
    std::vector<long> stat_outfall_periods;

    /**
     * @brief Count of non-converging steps per node.
     * @details Incremented when a routing step fails to converge and the node
     *          itself did not converge (matching legacy NodeStats[i].nonConvergedCount).
     * @see Legacy: stats_updateConvergenceStats()
     */
    std::vector<int> stat_non_converged_count;

    /**
     * @brief CFL time-step critical count per node.
     * @details Incremented when the node's depth-change rate produces the
     *          smallest CFL-limited timestep (matching legacy
     *          NodeStats[i].timeCourantCritical).
     * @see Legacy: stats_updateCriticalTimeCount()
     */
    std::vector<double> stat_time_courant_critical;

    /**
     * @brief Pressure-step limited count per node (SLOT / DYNAMIC_SLOT / TPA surcharge).
     * @details Incremented when the node's explicit surcharge stability limit
     *          produces the smallest variable timestep (matching legacy
     *          NodeStats[i].timePressureCritical).
     * @see Legacy: stats_updatePressureTimeCount()
     */
    std::vector<double> stat_time_pressure_critical;

    /**
     * @brief Cumulative pollutant loads at each node.
     * @details Flat 2D: [node * n_pollutants + p].  Only meaningful for outfall
     *          nodes.  Resized by resize_loads() after pollutant count is known.
     * @see Legacy: OutfallStats[k].totalLoad[p]
     */
    std::vector<double> stat_total_load;
    int stat_n_pollutants = 0;

    // -----------------------------------------------------------------------
    // Capacity management
    // -----------------------------------------------------------------------

    /** @brief Number of nodes. */
    int count() const noexcept { return static_cast<int>(type.size()); }

    /**
     * @brief Replace the base node store with a requested row count.
     *
     * Replaces base-node numeric/configuration/state/statistics columns with defaults (JUNCTION type);
     * clears incoming pollutant mass arrays. Does not resize concentration, old concentration, user
     * pollutant forcing, HRT or stat_total_load; call the dedicated quality/load sizing functions.
     * Names, subtype stores and spatial rows live separately. Independent assignments can fail without
     * rollback; borrowed elements may be invalidated.
     *
     * @param[in] n Nonnegative row count; unchecked conversion to size_t, with valid size products for
     *     flat statistics.
     */
    void resize(int n) {
        const auto un = static_cast<std::size_t>(n);
        type.assign(un, NodeType::JUNCTION);
        invert_elev.assign(un, 0.0);
        full_depth.assign(un, 0.0);
        full_depth_authored.assign(un, std::numeric_limits<double>::quiet_NaN());
        init_depth.assign(un, 0.0);
        sur_depth.assign(un, 0.0);
        ponded_area.assign(un, 0.0);
        storage_area.assign(un, 0.0);
        is_virtual.assign(un, 0);
        is_inlet.assign(un, 0);
        rim_depth.assign(un, 0.0);

        // Subtype config (storage/outfall/divider) lives in NodeSubtypes side-tables.
        depth.assign(un, 0.0);
        head.assign(un, 0.0);
        volume.assign(un, 0.0);
        held_volume.assign(un, 0.0);
        lat_flow.assign(un, 0.0);
        user_lat_flow.assign(un, 0.0);
        runoff_inflow.assign(un, 0.0);
        gw_inflow.assign(un, 0.0);
        ext_inflow.assign(un, 0.0);
        dwf_inflow.assign(un, 0.0);
        rdii_inflow.assign(un, 0.0);
        iface_inflow.assign(un, 0.0);
        coupling_inflow.assign(un, 0.0);
        coupling_volume.assign(un, 0.0);
        coupling_queue.assign(un, 0.0);
        equalize_area.assign(un, 0.0);
        equalize_rate.assign(un, 0.0);
        coupling_age_vol_queue.assign(un, 0.0);
        coupling_temp_vol_queue.assign(un, 0.0);
        coupling_age_vol_inflow.assign(un, 0.0);
        coupling_temp_vol_inflow.assign(un, 0.0);
        coupling_drain_queue.assign(un, 0.0);
        coupling_spill_queue.assign(un, 0.0);
        coupling_drain_inflow.assign(un, 0.0);
        coupling_spill_outflow.assign(un, 0.0);
        qual_mass_in.clear();
        iface_qual_mass.clear();
        coupling_qual_queue.clear();
        coupling_qual_inflow.clear();
        ext_qual_mass.clear();
        dwf_qual_mass.clear();
        qual_vol_in.assign(un, 0.0);
        lid_drain_qual_load.clear();
        lid_drain_qual_vol.assign(un, 0.0);
        lid_drain_qual_load_old.clear();
        lid_drain_qual_vol_old.assign(un, 0.0);
        lid_drain_inflow.assign(un, 0.0);
        inflow.assign(un, 0.0);
        outflow.assign(un, 0.0);
        overflow.assign(un, 0.0);
        losses.assign(un, 0.0);
        crown_elev.assign(un, 0.0);
        degree.assign(un, 0);
        old_net_inflow.assign(un, 0.0);
        full_volume.assign(un, 0.0);
        rpt_full_volume.assign(un, 0.0);
        old_depth.assign(un, 0.0);
        old_volume.assign(un, 0.0);
        old_held_volume.assign(un, 0.0);
        old_lat_flow.assign(un, 0.0);
        old_inflow.assign(un, 0.0);

        comments.assign(un, std::string{});
        tags.assign(un, std::string{});

        rpt_flag.assign(un, 0);

        stat_vol_flooded.assign(un, 0.0);
        stat_time_flooded.assign(un, 0.0);
        stat_max_depth.assign(un, 0.0);
        stat_max_overflow.assign(un, 0.0);
        stat_max_overflow_date.assign(un, 0.0);
        stat_sum_depth.assign(un, 0.0);
        stat_sum_volume.assign(un, 0.0);
        stat_storage_max_volume_date.assign(un, 0.0);
        stat_storage_max_volume.assign(un, 0.0);
        stat_max_depth_date.assign(un, 0.0);
        stat_max_rpt_depth.assign(un, 0.0);
        stat_max_inflow_date.assign(un, 0.0);
        stat_time_surcharged.assign(un, 0.0);
        stat_max_surcharge_height.assign(un, 0.0);
        stat_max_lat_inflow.assign(un, 0.0);
        stat_max_total_inflow.assign(un, 0.0);
        stat_storage_max_outflow.assign(un, 0.0);
        stat_lat_inflow_vol.assign(un, 0.0);
        stat_total_inflow_vol.assign(un, 0.0);
        stat_total_outflow_vol.assign(un, 0.0);
        stat_outfall_avg_flow.assign(un, 0.0);
        stat_outfall_max_flow.assign(un, 0.0);
        stat_outfall_periods.assign(un, 0);
        stat_non_converged_count.assign(un, 0);
        stat_time_courant_critical.assign(un, 0.0);
        stat_time_pressure_critical.assign(un, 0.0);
    }

    /**
     * @brief Extend base node columns while preserving existing prefixes.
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
        g(type, NodeType::JUNCTION);
        g(invert_elev, 0.0);
        g(full_depth, 0.0);
        g(full_depth_authored, std::numeric_limits<double>::quiet_NaN());
        g(init_depth, 0.0);
        g(sur_depth, 0.0);
        g(ponded_area, 0.0);
        g(storage_area, 0.0);
        g(is_virtual, static_cast<uint8_t>(0));
        g(is_inlet, static_cast<uint8_t>(0));
        g(rim_depth, 0.0);
        // Subtype config (storage/outfall/divider) lives in NodeSubtypes side-tables.
        g(depth, 0.0);
        g(head, 0.0);
        g(volume, 0.0);
        g(held_volume, 0.0);
        g(lat_flow, 0.0);
        g(user_lat_flow, 0.0);
        g(runoff_inflow, 0.0);
        g(gw_inflow, 0.0);
        g(ext_inflow, 0.0);
        g(dwf_inflow, 0.0);
        g(rdii_inflow, 0.0);
        g(iface_inflow, 0.0);
        g(coupling_inflow, 0.0);
        g(coupling_volume, 0.0);
        g(coupling_queue, 0.0);
        g(equalize_area, 0.0);
        g(equalize_rate, 0.0);
        g(coupling_age_vol_queue, 0.0);
        g(coupling_temp_vol_queue, 0.0);
        g(coupling_age_vol_inflow, 0.0);
        g(coupling_temp_vol_inflow, 0.0);
        g(coupling_drain_queue, 0.0);
        g(coupling_spill_queue, 0.0);
        g(coupling_drain_inflow, 0.0);
        g(coupling_spill_outflow, 0.0);
        qual_vol_in.resize(un, 0.0);
        lid_drain_qual_vol.resize(un, 0.0);
        lid_drain_qual_vol_old.resize(un, 0.0);
        lid_drain_inflow.resize(un, 0.0);
        g(inflow, 0.0);
        g(outflow, 0.0);
        g(overflow, 0.0);
        g(losses, 0.0);
        g(crown_elev, 0.0);
        g(degree, 0);
        g(old_net_inflow, 0.0);
        g(full_volume, 0.0);
        g(rpt_full_volume, 0.0);
        g(old_depth, 0.0);
        g(old_volume, 0.0);
        g(old_held_volume, 0.0);
        g(old_lat_flow, 0.0);
        g(old_inflow, 0.0);
        comments.resize(un, std::string{});
        tags.resize(un, std::string{});

        g(rpt_flag, static_cast<char>(0));
        g(stat_vol_flooded, 0.0);
        g(stat_time_flooded, 0.0);
        g(stat_max_depth, 0.0);
        g(stat_max_overflow, 0.0);
        g(stat_max_overflow_date, 0.0);
        g(stat_sum_depth, 0.0);
        g(stat_sum_volume, 0.0);
        g(stat_storage_max_volume_date, 0.0);
        g(stat_storage_max_volume, 0.0);
        g(stat_max_depth_date, 0.0);
        g(stat_max_rpt_depth, 0.0);
        g(stat_max_inflow_date, 0.0);
        g(stat_time_surcharged, 0.0);
        g(stat_max_surcharge_height, 0.0);
        g(stat_max_lat_inflow, 0.0);
        g(stat_max_total_inflow, 0.0);
        g(stat_storage_max_outflow, 0.0);
        g(stat_lat_inflow_vol, 0.0);
        g(stat_total_inflow_vol, 0.0);
        g(stat_total_outflow_vol, 0.0);
        g(stat_outfall_avg_flow, 0.0);
        g(stat_outfall_max_flow, 0.0);
        g(stat_outfall_periods, 0L);
        g(stat_non_converged_count, 0);
        g(stat_time_courant_critical, 0.0);
        g(stat_time_pressure_critical, 0.0);
        // Note: qual_mass_in, conc, conc_old, hrt handled by resize_quality()
    }

    /**
     * @brief Reserve capacity for `n` nodes without changing count().
     *
     * @details Parsing grows these arrays one row at a time via grow_to(),
     *          so each of the ~60 parallel vectors reallocates and copies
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
        r(invert_elev);
        r(full_depth);
        r(full_depth_authored);
        r(init_depth);
        r(sur_depth);
        r(ponded_area);
        r(storage_area);
        r(is_virtual);
        r(is_inlet);
        r(rim_depth);
        r(depth);
        r(head);
        r(volume);
        r(held_volume);
        r(lat_flow);
        r(user_lat_flow);
        r(runoff_inflow);
        r(gw_inflow);
        r(ext_inflow);
        r(dwf_inflow);
        r(rdii_inflow);
        r(iface_inflow);
        r(coupling_inflow);
        r(coupling_volume);
        r(coupling_queue);
        r(equalize_area);
        r(equalize_rate);
        r(inflow);
        r(outflow);
        r(overflow);
        r(coupling_age_vol_queue);
        r(coupling_temp_vol_queue);
        r(coupling_age_vol_inflow);
        r(coupling_temp_vol_inflow);
        r(coupling_drain_queue);
        r(coupling_spill_queue);
        r(coupling_drain_inflow);
        r(coupling_spill_outflow);
        r(losses);
        r(crown_elev);
        r(degree);
        r(old_net_inflow);
        r(full_volume);
        r(rpt_full_volume);
        r(old_depth);
        r(old_volume);
        r(old_held_volume);
        r(old_lat_flow);
        r(old_inflow);
        r(rpt_flag);
        r(stat_vol_flooded);
        r(stat_time_flooded);
        r(stat_max_depth);
        r(stat_max_overflow);
        r(stat_max_overflow_date);
        r(stat_sum_depth);
        r(stat_sum_volume);
        r(stat_storage_max_volume_date);
        r(stat_storage_max_volume);
        r(stat_max_depth_date);
        r(stat_max_rpt_depth);
        r(stat_max_inflow_date);
        r(stat_time_surcharged);
        r(stat_max_surcharge_height);
        r(stat_max_lat_inflow);
        r(stat_max_total_inflow);
        r(stat_storage_max_outflow);
        r(stat_lat_inflow_vol);
        r(stat_total_inflow_vol);
        r(stat_total_outflow_vol);
        r(stat_outfall_avg_flow);
        r(stat_outfall_max_flow);
        r(stat_outfall_periods);
        r(stat_non_converged_count);
        r(stat_time_courant_critical);
        r(stat_time_pressure_critical);
        r(qual_vol_in);
        r(lid_drain_qual_vol);
        r(lid_drain_inflow);
        r(comments);
        r(tags);
    }

    /**
     * @brief Call @p f with a pointer to every per-node column member; the one list erase_at and
     *        the delete record's take_row/put_row share (SoaRow.hpp).
     *
     * Pollutant-strided columns ([node * np + p]) are handled by take_row/put_row.
     * lid_drain_qual_load_old is run-time state sized per node in some paths and per node and
     * pollutant in others, so it is left out, as erase_at always did.
     */
    template <class F> static void for_each_column(F&& f) {
        f(&NodeData::type);
        f(&NodeData::invert_elev);
        f(&NodeData::full_depth);
        f(&NodeData::full_depth_authored);
        f(&NodeData::init_depth);
        f(&NodeData::sur_depth);
        f(&NodeData::ponded_area);
        f(&NodeData::storage_area);
        f(&NodeData::is_virtual);
        f(&NodeData::is_inlet);
        f(&NodeData::rim_depth);
        f(&NodeData::depth);
        f(&NodeData::head);
        f(&NodeData::volume);
        f(&NodeData::held_volume);
        f(&NodeData::lat_flow);
        f(&NodeData::user_lat_flow);
        f(&NodeData::runoff_inflow);
        f(&NodeData::gw_inflow);
        f(&NodeData::ext_inflow);
        f(&NodeData::dwf_inflow);
        f(&NodeData::rdii_inflow);
        f(&NodeData::iface_inflow);
        f(&NodeData::coupling_inflow);
        f(&NodeData::coupling_volume);
        f(&NodeData::aquifer2d_bed);
        f(&NodeData::coupling_queue);
        f(&NodeData::equalize_area);
        f(&NodeData::equalize_rate);
        f(&NodeData::coupling_age_vol_queue);
        f(&NodeData::coupling_temp_vol_queue);
        f(&NodeData::coupling_age_vol_inflow);
        f(&NodeData::coupling_temp_vol_inflow);
        f(&NodeData::coupling_drain_queue);
        f(&NodeData::coupling_spill_queue);
        f(&NodeData::coupling_drain_inflow);
        f(&NodeData::coupling_spill_outflow);
        f(&NodeData::qual_vol_in);
        f(&NodeData::lid_drain_qual_vol);
        f(&NodeData::lid_drain_qual_vol_old);
        f(&NodeData::lid_drain_inflow);
        f(&NodeData::hrt);
        f(&NodeData::inflow);
        f(&NodeData::outflow);
        f(&NodeData::overflow);
        f(&NodeData::losses);
        f(&NodeData::crown_elev);
        f(&NodeData::degree);
        f(&NodeData::old_net_inflow);
        f(&NodeData::full_volume);
        f(&NodeData::rpt_full_volume);
        f(&NodeData::old_depth);
        f(&NodeData::old_volume);
        f(&NodeData::old_held_volume);
        f(&NodeData::old_lat_flow);
        f(&NodeData::old_inflow);
        f(&NodeData::comments);
        f(&NodeData::tags);
        f(&NodeData::rpt_flag);
        f(&NodeData::stat_vol_flooded);
        f(&NodeData::stat_time_flooded);
        f(&NodeData::stat_max_depth);
        f(&NodeData::stat_max_overflow);
        f(&NodeData::stat_max_overflow_date);
        f(&NodeData::stat_sum_depth);
        f(&NodeData::stat_sum_volume);
        f(&NodeData::stat_storage_max_volume);
        f(&NodeData::stat_storage_max_volume_date);
        f(&NodeData::stat_max_depth_date);
        f(&NodeData::stat_max_rpt_depth);
        f(&NodeData::stat_max_inflow_date);
        f(&NodeData::stat_time_surcharged);
        f(&NodeData::stat_max_surcharge_height);
        f(&NodeData::stat_outfall_avg_flow);
        f(&NodeData::stat_max_lat_inflow);
        f(&NodeData::stat_max_total_inflow);
        f(&NodeData::stat_storage_max_outflow);
        f(&NodeData::stat_lat_inflow_vol);
        f(&NodeData::stat_total_inflow_vol);
        f(&NodeData::stat_total_outflow_vol);
        f(&NodeData::stat_outfall_max_flow);
        f(&NodeData::stat_outfall_periods);
        f(&NodeData::stat_non_converged_count);
        f(&NodeData::stat_time_courant_critical);
        f(&NodeData::stat_time_pressure_critical);
    }

    /**
     * @brief Erase one node row: every listed column and the pollutant-strided chunks.
     *
     * Caller updates subtype/coupling tables, model references, names and spatial rows. Following
     * rows shift down.
     *
     * @param[in] idx Caller-validated existing row index.
     */
    void erase_at(int idx) { (void)take_row(idx); }

    /**
     * @brief State a node's full depth after the open: the depth the open raised it from no longer
     *        applies, so a save writes @p depth.
     * @param[in] idx Caller-validated existing row index.
     * @param[in] depth Full depth, internal units.
     */
    void set_full_depth(int idx, double depth) {
        const auto u = static_cast<std::size_t>(idx);
        full_depth[u] = depth;
        if (u < full_depth_authored.size())
            full_depth_authored[u] = std::numeric_limits<double>::quiet_NaN();
    }

    /**
     * @brief Remove a node's cells from every column, chunks included, and return them as a
     *        one-node NodeData. put_row(idx, row) is the exact inverse while the pollutant strides
     *        are unchanged.
     * @param[in] idx Caller-validated existing node index.
     */
    NodeData take_row(int idx) {
        const int np = conc_n_pollutants;
        std::vector<std::vector<double>> chunks;
        for (auto* v : quality_chunks_())
            chunks.push_back(soa::take_chunk(*v, idx, np));
        auto load = soa::take_chunk(stat_total_load, idx, stat_n_pollutants);
        NodeData row = soa::take_row(*this, idx);
        auto rv = row.quality_chunks_();
        for (std::size_t k = 0; k < rv.size(); ++k)
            *rv[k] = std::move(chunks[k]);
        row.stat_total_load = std::move(load);
        return row;
    }

    /**
     * @brief Insert a row taken by take_row back at idx; later nodes shift up by one.
     * @param[in] idx Index the row was taken from.
     * @param[in] row Value returned by take_row(idx), taken with the current pollutant strides.
     */
    void put_row(int idx, NodeData&& row) {
        auto mine = quality_chunks_();
        auto theirs = row.quality_chunks_();
        for (std::size_t k = 0; k < mine.size(); ++k)
            soa::put_chunk(*mine[k], idx, conc_n_pollutants, *theirs[k]);
        soa::put_chunk(stat_total_load, idx, stat_n_pollutants, row.stat_total_load);
        soa::put_row(*this, idx, std::move(row));
    }

    /**
     * @brief Set the pollutant load stride and zero positive-sized load storage.
     *
     * Always assigns stat_n_pollutants. Nonpositive counts preserve the existing stat_total_load vector
     * rather than clearing it. Does not resize concentration state or update names.
     *
     * @param[in] n_pollutants Pollutants per node; positive count sizes count()*n_pollutants, product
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
     * current/old concentrations, HRT, user mass-flux and source/coupling/LID drain load arrays; does
     * not resize old LID drain load storage. Allocation failure may leave partial assignments. No
     * pollutant registry update or initial-concentration seeding.
     *
     * @param[in] n_pollutants Pollutants per node; positive count requires count()*n_pollutants to fit
     *     size_t.
     */
    void resize_quality(int n_pollutants) {
        conc_n_pollutants = n_pollutants;
        if (n_pollutants > 0) {
            auto total = static_cast<std::size_t>(count()) * static_cast<std::size_t>(n_pollutants);
            conc.assign(total, 0.0);
            conc_old.assign(total, 0.0);
            hrt.assign(static_cast<std::size_t>(count()), 0.0);
            user_conc_mass_flux.assign(total, 0.0);
            qual_mass_in.assign(total, 0.0);
            iface_qual_mass.assign(total, 0.0);
            coupling_qual_queue.assign(total, 0.0);
            coupling_qual_inflow.assign(total, 0.0);
            ext_qual_mass.assign(total, 0.0);
            dwf_qual_mass.assign(total, 0.0);
            lid_drain_qual_load.assign(total, 0.0);
        }
    }

    /**
     * @brief Release excess vector capacity accumulated during parsing.
     * @details Called once after final sizing is complete. Each vector's
     *          capacity is reduced to match its size, freeing memory that
     *          was over-allocated by geometric growth during incremental
     *          parsing.
     */
    void shrink_to_fit() {
        type.shrink_to_fit();
        invert_elev.shrink_to_fit();
        full_depth.shrink_to_fit();
        full_depth_authored.shrink_to_fit();
        init_depth.shrink_to_fit();
        sur_depth.shrink_to_fit();
        ponded_area.shrink_to_fit();
        storage_area.shrink_to_fit();
        is_virtual.shrink_to_fit();
        is_inlet.shrink_to_fit();
        rim_depth.shrink_to_fit();

        // Subtype config (storage/outfall/divider) lives in NodeSubtypes side-tables.
        depth.shrink_to_fit();
        head.shrink_to_fit();
        volume.shrink_to_fit();
        held_volume.shrink_to_fit();
        lat_flow.shrink_to_fit();
        user_lat_flow.shrink_to_fit();
        runoff_inflow.shrink_to_fit();
        gw_inflow.shrink_to_fit();
        ext_inflow.shrink_to_fit();
        dwf_inflow.shrink_to_fit();
        rdii_inflow.shrink_to_fit();
        iface_inflow.shrink_to_fit();
        coupling_inflow.shrink_to_fit();
        coupling_volume.shrink_to_fit();
        coupling_queue.shrink_to_fit();
        equalize_area.shrink_to_fit();
        equalize_rate.shrink_to_fit();
        coupling_age_vol_queue.shrink_to_fit();
        coupling_temp_vol_queue.shrink_to_fit();
        coupling_age_vol_inflow.shrink_to_fit();
        coupling_temp_vol_inflow.shrink_to_fit();
        coupling_drain_queue.shrink_to_fit();
        coupling_spill_queue.shrink_to_fit();
        coupling_drain_inflow.shrink_to_fit();
        coupling_spill_outflow.shrink_to_fit();
        qual_mass_in.shrink_to_fit();
        iface_qual_mass.shrink_to_fit();
        coupling_qual_queue.shrink_to_fit();
        coupling_qual_inflow.shrink_to_fit();
        ext_qual_mass.shrink_to_fit();
        dwf_qual_mass.shrink_to_fit();
        qual_vol_in.shrink_to_fit();
        conc.shrink_to_fit();
        conc_old.shrink_to_fit();
        user_conc_mass_flux.shrink_to_fit();
        inflow.shrink_to_fit();
        outflow.shrink_to_fit();
        overflow.shrink_to_fit();
        losses.shrink_to_fit();
        crown_elev.shrink_to_fit();
        degree.shrink_to_fit();
        old_net_inflow.shrink_to_fit();
        full_volume.shrink_to_fit();
        rpt_full_volume.shrink_to_fit();
        old_depth.shrink_to_fit();
        old_volume.shrink_to_fit();
        old_held_volume.shrink_to_fit();
        old_lat_flow.shrink_to_fit();
        old_inflow.shrink_to_fit();

        comments.shrink_to_fit();
        tags.shrink_to_fit();

        rpt_flag.shrink_to_fit();

        stat_vol_flooded.shrink_to_fit();
        stat_time_flooded.shrink_to_fit();
        stat_max_depth.shrink_to_fit();
        stat_max_overflow.shrink_to_fit();
        stat_max_overflow_date.shrink_to_fit();
        stat_sum_depth.shrink_to_fit();
        stat_max_depth_date.shrink_to_fit();
        stat_max_rpt_depth.shrink_to_fit();
        stat_max_inflow_date.shrink_to_fit();
        stat_time_surcharged.shrink_to_fit();
        stat_max_surcharge_height.shrink_to_fit();
        stat_max_lat_inflow.shrink_to_fit();
        stat_max_total_inflow.shrink_to_fit();
        stat_storage_max_outflow.shrink_to_fit();
        stat_lat_inflow_vol.shrink_to_fit();
        stat_total_inflow_vol.shrink_to_fit();
        stat_total_outflow_vol.shrink_to_fit();
        stat_outfall_avg_flow.shrink_to_fit();
        stat_outfall_max_flow.shrink_to_fit();
        stat_outfall_periods.shrink_to_fit();
        stat_total_load.shrink_to_fit();
    }

    /**
     * @brief Snapshot current state into old-step arrays before solving.
     */
    void save_state() noexcept {
        save_hyd_state();
        save_lat_qual_state();
    }

    /**
     * @brief Snapshot depth, volume, inflow and net inflow for a routed hydraulic step.
     *
     * Copies to preallocated old arrays and computes old_net_inflow=inflow-outflow. Requires aligned
     * source/destination arrays. Call only when actually routing; skipped steady steps retain their
     * prior old/new hydraulic pair.
     */
    void save_hyd_state() noexcept {
        std::copy(depth.begin(), depth.end(), old_depth.begin());
        std::copy(volume.begin(), volume.end(), old_volume.begin());
        std::copy(held_volume.begin(), held_volume.end(), old_held_volume.begin());
        std::copy(inflow.begin(), inflow.end(), old_inflow.begin());
        // Save net inflow for trapezoidal averaging in next step
        for (std::size_t i = 0; i < inflow.size(); ++i) {
            old_net_inflow[i] = inflow[i] - outflow[i];
        }
    }

    /**
     * @brief Snapshot lateral inflow and pollutant concentrations every routing step.
     *
     * Copies lat_flow to old_lat_flow and conc to conc_old; destination arrays must already be long
     * enough. Called even when steady hydraulics are skipped; no allocation or timing/state
     * advancement.
     */
    void save_lat_qual_state() noexcept {
        std::copy(lat_flow.begin(), lat_flow.end(), old_lat_flow.begin());
        std::copy(conc.begin(), conc.end(), conc_old.begin());
    }

    /**
     * @brief Apply initial node depths and clear the hydraulic/quality state visited here.
     *
     * Sets current/old depth from init_depth and head=invert_elev+init_depth in feet; volume and
     * old_volume are zeroed, so caller computes geometry-dependent initial volumes. Clears flows,
     * coupling queues and routing-phase inflow sources, plus current/old pollutant concentrations. Does
     * not reset static properties or accumulated statistics; aligned arrays must already exist.
     */
    void reset_state() noexcept {
        const auto n = depth.size();
        // Apply initial depths from input (matching legacy node_initState)
        for (std::size_t i = 0; i < n; ++i) {
            depth[i] = init_depth[i];
            old_depth[i] = init_depth[i];
            head[i] = invert_elev[i] + init_depth[i];
        }
        // Volumes must be computed from init_depth by caller (needs table data)
        std::fill(volume.begin(), volume.end(), 0.0);
        std::fill(held_volume.begin(), held_volume.end(), 0.0);
        std::fill(old_volume.begin(), old_volume.end(), 0.0);
        std::fill(old_held_volume.begin(), old_held_volume.end(), 0.0);
        // Zero flows
        std::fill(lat_flow.begin(), lat_flow.end(), 0.0);
        std::fill(inflow.begin(), inflow.end(), 0.0);
        std::fill(outflow.begin(), outflow.end(), 0.0);
        std::fill(overflow.begin(), overflow.end(), 0.0);
        std::fill(losses.begin(), losses.end(), 0.0);
        std::fill(old_net_inflow.begin(), old_net_inflow.end(), 0.0);
        std::fill(old_lat_flow.begin(), old_lat_flow.end(), 0.0);
        std::fill(old_inflow.begin(), old_inflow.end(), 0.0);
        // coupling_inflow / coupling_volume / coupling_queue are NOT cleared by
        // clearInflowSources (coupling_volume and coupling_queue are the
        // carry-across-steps fields — their end-of-step values must persist into
        // the next step's assembly), so zero them explicitly on cold start.
        std::fill(coupling_inflow.begin(), coupling_inflow.end(), 0.0);
        std::fill(coupling_volume.begin(), coupling_volume.end(), 0.0);
        std::fill(coupling_queue.begin(), coupling_queue.end(), 0.0);
        std::fill(coupling_qual_queue.begin(), coupling_qual_queue.end(), 0.0);
        std::fill(coupling_qual_inflow.begin(), coupling_qual_inflow.end(), 0.0);
        std::fill(coupling_age_vol_queue.begin(), coupling_age_vol_queue.end(), 0.0);
        std::fill(coupling_temp_vol_queue.begin(), coupling_temp_vol_queue.end(), 0.0);
        std::fill(coupling_age_vol_inflow.begin(), coupling_age_vol_inflow.end(), 0.0);
        std::fill(coupling_temp_vol_inflow.begin(), coupling_temp_vol_inflow.end(), 0.0);
        std::fill(coupling_drain_queue.begin(), coupling_drain_queue.end(), 0.0);
        std::fill(coupling_spill_queue.begin(), coupling_spill_queue.end(), 0.0);
        std::fill(coupling_drain_inflow.begin(), coupling_drain_inflow.end(), 0.0);
        std::fill(coupling_spill_outflow.begin(), coupling_spill_outflow.end(), 0.0);
        clearInflowSources();
        std::fill(conc.begin(), conc.end(), 0.0);
        std::fill(conc_old.begin(), conc_old.end(), 0.0);
        (void)n;
    }

    /**
     * @brief Zero routing-phase inflow source arrays.
     * @details Called at the start of each routing step before processes
     *          write to their respective source arrays.
     *
     *          NOTE: runoff_inflow and gw_inflow are zeroed in stepRunoff()
     *          Phase 2 before subcatchment accumulation (matching legacy
     *          initSystemInflows which zeros newLatFlow each routing step).
     */
    void clearInflowSources() noexcept {
        // runoff_inflow and gw_inflow: zeroed in stepRunoff() Phase 2
        std::fill(ext_inflow.begin(), ext_inflow.end(), 0.0);
        std::fill(dwf_inflow.begin(), dwf_inflow.end(), 0.0);
        std::fill(rdii_inflow.begin(), rdii_inflow.end(), 0.0);
        std::fill(iface_inflow.begin(), iface_inflow.end(), 0.0);
        std::fill(iface_qual_mass.begin(), iface_qual_mass.end(), 0.0);
        std::fill(ext_qual_mass.begin(), ext_qual_mass.end(), 0.0);
        std::fill(dwf_qual_mass.begin(), dwf_qual_mass.end(), 0.0);
        std::fill(qual_mass_in.begin(), qual_mass_in.end(), 0.0);
        std::fill(qual_vol_in.begin(), qual_vol_in.end(), 0.0);
    }

private:
    /// The [node * conc_n_pollutants + p] columns, in one fixed order for take_row/put_row.
    std::vector<std::vector<double>*> quality_chunks_() {
        return {&conc,
                &conc_old,
                &qual_mass_in,
                &iface_qual_mass,
                &coupling_qual_queue,
                &coupling_qual_inflow,
                &ext_qual_mass,
                &dwf_qual_mass,
                &lid_drain_qual_load,
                &user_conc_mass_flux};
    }
};

} /* namespace openswmm */

#endif /* OPENSWMM_ENGINE_NODE_DATA_HPP */
