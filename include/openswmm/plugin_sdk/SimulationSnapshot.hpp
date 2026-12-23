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
 * @file      SimulationSnapshot.hpp
 * @brief     Read-only snapshot of simulation state passed to plugins.
 *
 * @details Numeric vectors own copied output-boundary data. ID, unit and species
 *          pointers borrow host metadata: they can be null and must remain alive
 *          and immutable until queued callbacks finish. Copying this struct copies
 *          those pointers rather than their targets.
 *
 *          Plugins read the const snapshot while the simulation advances. They
 *          must use snapshot data only, qualify optional arrays/metadata and copy
 *          anything retained beyond update; no mutable live-context access.
 *
 * @note The snapshot is allocated on the heap and managed by the IOThread's
 *       ring buffer. Do NOT store pointers to snapshot data beyond the
 *       scope of IOutputPlugin::update() or IReportPlugin::update().
 *
 * @ingroup engine_plugins
 * @see IOThread.hpp (in src/engine/output/)
 * @see IOutputPlugin.hpp
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_SIMULATION_SNAPSHOT_HPP
#define OPENSWMM_SIMULATION_SNAPSHOT_HPP

#include "SnowResults.hpp"
#include <vector>
#include <string>
#include <cstdint>

namespace openswmm {

// NOTE ON UNITS: the 1D node / link / subcatchment / gage / system fields below
// are delivered in PROJECT DISPLAY units (e.g. m, m³, CMS for an SI project;
// ft, ft³, CFS for US). The engine applies a single conversion boundary
// (convertSnapshotToDisplay) when building the snapshot, so output plugins
// write values directly without re-applying Ucf/Qcf. Dimensionless fields
// (capacity, soil moisture, pollutant concentrations) are unconverted. The 2D
// surface_* arrays on SimulationSnapshot are the exception: they are SI-native
// solver outputs and are NOT touched by the boundary.

/**
 * @brief Snapshot of node state at an output time step.
 * @ingroup engine_plugins
 */
struct NodeSnapshot {
    std::vector<double> depth;          ///< Water depth [display length units]
    std::vector<double> head;           ///< Hydraulic head [display length units]
    std::vector<double> volume;         ///< Stored volume [display volume units]
    std::vector<double> lateral_inflow; ///< Lateral inflow [display flow units]
    std::vector<double> total_inflow;   ///< Total inflow [display flow units]
    std::vector<double> overflow;       ///< Overflow / surcharge [display flow units]
};

/**
 * @brief Snapshot of link state at an output time step.
 * @ingroup engine_plugins
 */
struct LinkSnapshot {
    std::vector<double> flow;     ///< Flow rate [display flow units]
    std::vector<double> depth;    ///< Water depth [display length units]
    std::vector<double> velocity; ///< Mean velocity [display length/time]
    std::vector<double> volume;   ///< Link volume [display volume units]
    std::vector<double> capacity; ///< Full-flow capacity fraction [0, 1]
};

/**
 * @brief Snapshot of subcatchment state at an output time step.
 * @ingroup engine_plugins
 */
struct SubcatchSnapshot {
    // Optional UEB process columns, in SWMM_OUT_SUBCATCH_SNOW_* order.
    // SI regardless of project display units; missing values remain NaN.
    static constexpr int snow_process_count = 10;
    std::vector<double> snow_process; // [subcatch * snow_process_count + field]
    std::vector<double> rainfall;     ///< Rainfall rate [display rate units]
    std::vector<double> snow_depth;   ///< Snow depth [display depth units]
    std::vector<double> evap;         ///< Evaporation [display rate units]
    std::vector<double> infil;        ///< Infiltration [display rate units]
    std::vector<double> runoff;       ///< Surface runoff [display flow units]
    std::vector<double> gw_flow;      ///< Groundwater outflow [display flow units]
    std::vector<double> gw_elev;      ///< Groundwater elevation [display length units]
    std::vector<double> soil_moist;   ///< Soil moisture [-]
    // Appended for plugin-ABI compatibility: optional frozen-ground columns, in
    // SWMM_OUT_SUBCATCH_FROZEN_* order. Empty without [FROZEN_GROUND]; a subcatchment
    // with no row is NaN.
    static constexpr int frozen_ground_count = 2;
    std::vector<double> frozen_ground; // [subcatch * frozen_ground_count + field]
};

/**
 * @brief Snapshot of rain gage state at an output time step.
 * @ingroup engine_plugins
 */
struct GageSnapshot {
    std::vector<double> rainfall; ///< Current rainfall rate [project rate units]
};

/**
 * @brief Complete simulation state snapshot at one output time step.
 *
 * @details Created by the main simulation thread when output is due, then
 *          posted to the IOThread write queue. Plugins receive a const
 *          reference to this during IOutputPlugin::update().
 *
 * @ingroup engine_plugins
 */
struct SimulationSnapshot {
    // -----------------------------------------------------------------------
    // Timing
    // -----------------------------------------------------------------------

    /** @brief Simulation date/time (SWMM DateTime: days since 12/31/1899). */
    double sim_time = 0.0;

    /** @brief Wall-clock Unix timestamp when snapshot was taken. */
    std::int64_t wall_time_unix = 0;

    /** @brief Sequential output step index (0-based). */
    int output_step_index = 0;

    // -----------------------------------------------------------------------
    // Object counts
    // -----------------------------------------------------------------------

    int node_count = 0;     ///< Number of nodes
    int link_count = 0;     ///< Number of links
    int subcatch_count = 0; ///< Number of subcatchments
    int gage_count = 0;     ///< Number of rain gages
    int pollut_count = 0;   ///< Number of pollutants

    // -----------------------------------------------------------------------
    // State arrays (parallel to the engine's SoA arrays)
    // -----------------------------------------------------------------------

    NodeSnapshot nodes;        ///< Node state
    LinkSnapshot links;        ///< Link state
    SubcatchSnapshot subcatch; ///< Subcatchment state
    GageSnapshot gages;        ///< Gage state

    // -----------------------------------------------------------------------
    // System-level results (for binary output file)
    // -----------------------------------------------------------------------

    double sys_temperature = 0.0; ///< Air temperature
    double sys_rainfall = 0.0;    ///< Average rainfall over all gages
    double sys_snow_depth = 0.0;  ///< Total snow depth
    double sys_evap = 0.0;        ///< Total evaporation loss
    double sys_infil = 0.0;       ///< Total infiltration loss
    double sys_runoff = 0.0;      ///< Total runoff flow
    double sys_dw_inflow = 0.0;   ///< Total dry weather inflow
    double sys_gw_inflow = 0.0;   ///< Total groundwater inflow
    double sys_ii_inflow = 0.0;   ///< Total RDII inflow
    double sys_ext_inflow = 0.0;  ///< Total external inflow
    double sys_flooding = 0.0;    ///< Total flooding
    double sys_outflow = 0.0;     ///< Total outflow
    double sys_storage = 0.0;     ///< Total storage volume
    double sys_pet = 0.0;         ///< Potential evapotranspiration

    /**
     * @brief Whether the model has any subcatchments.
     * @details Legacy assigns SYS_TEMPERATURE and SYS_PET — and applies the SI
     *          temperature conversion — at the end of
     *          output_saveSubcatchResults, which is called only behind
     *          `if (Nobjects[SUBCATCH] > 0)` (output.c:489-490). With no
     *          subcatchments both stay at the zero-initialised value of
     *          SysResults and are never converted, so a raw 0 is reported
     *          whatever the unit system. Carried on the snapshot because the
     *          display-unit conversion is where that has to be honoured: the
     *          degF->degC conversion is AFFINE, so converting a zero yields
     *          -17.78 degC rather than zero.
     */
    bool has_subcatchments = true;

    // -----------------------------------------------------------------------
    // Pollutant concentrations (optional; populated only if quality routing active)
    // -----------------------------------------------------------------------

    /**
     * @brief Node pollutant concentrations.
     * @details Layout: [node_index * pollut_count + pollut_index]
     *          Size: node_count * pollut_count doubles.
     */
    std::vector<double> node_quality;

    /**
     * @brief Link pollutant concentrations.
     * @details Layout: [link_index * pollut_count + pollut_index]
     */
    std::vector<double> link_quality;

    /**
     * @brief Subcatchment pollutant loadings.
     */
    std::vector<double> subcatch_quality;

    // -----------------------------------------------------------------------
    // String tables (for plugins that need to label their output)
    // -----------------------------------------------------------------------

    /** @brief Node IDs in index order. Pointer to engine-managed strings. */
    const std::vector<std::string>* node_ids = nullptr;

    /** @brief Link IDs in index order. */
    const std::vector<std::string>* link_ids = nullptr;

    /** @brief Subcatchment IDs in index order. */
    const std::vector<std::string>* subcatch_ids = nullptr;

    /** @brief Gage IDs in index order. */
    const std::vector<std::string>* gage_ids = nullptr;

    /** @brief Pollutant names in index order. */
    const std::vector<std::string>* pollut_names = nullptr;

    // -----------------------------------------------------------------------
    // Unit information
    // -----------------------------------------------------------------------

    /** @brief Flow unit string (e.g., "CFS", "LPS"). */
    const char* flow_units = nullptr;

    /** @brief Length unit string (e.g., "FEET", "METERS"). */
    const char* length_units = nullptr;

    /** @brief Flow units code (FlowUnits enum value: 0=CFS, 3=CMS, etc.). */
    int flow_units_code = 0;

    // -----------------------------------------------------------------------
    // 2D surface routing state (optional; populated only when the engine was
    // built with OPENSWMM_BUILD_2D and the input file contains a 2D mesh)
    //
    // Layout: per-cell vectors are sized `surface_tri_count` (a "tri" is any
    // cell — triangle or quadrilateral, triangles first); per-vertex vectors
    // are sized `surface_vert_count`. `surface_edge_flux` is flat
    // [cell * surface_edge_stride + edge] of size
    // `surface_tri_count * surface_edge_stride`, where the stride is 3 for an
    // all-triangle mesh (byte-compatible with pre-quad consumers) and 4 once
    // any quad exists; padding slots of a triangle row are 0.
    //
    // Fields are deep-copied from `SurfaceRouter2D::state()` on the main
    // simulation thread; consumers (Default2DOutputPlugin and any third-party
    // 2D output plugins) read them through the IO-thread snapshot reference
    // without further synchronization.
    //
    // Vectors are empty when 2D is inactive (either OPENSWMM_BUILD_2D=OFF or
    // the input file contained no [2D_VERTICES] section). Plugins must check
    // `surface_tri_count == 0` to skip 2D-specific work in that case.
    // -----------------------------------------------------------------------

    int surface_tri_count = 0;   ///< Number of cells (faces): triangles + quads
    int surface_vert_count = 0;  ///< Number of vertices (nodes)
    int surface_quad_count = 0;  ///< Number of quadrilateral cells (0 = all triangles)
    int surface_edge_stride = 3; ///< Edge slots per cell row in surface_edge_flux (3 | 4)
    /// Vertices per cell (3 or 4), sized surface_tri_count. Empty when the
    /// mesh is all triangles (consumers may treat empty as "all 3").
    std::vector<uint8_t> surface_cell_nv;

    std::vector<double> surface_depth;       ///< Overland flow depth ψ_o (m), per face
    std::vector<double> surface_head;        ///< Total head h_o = z_s + ψ_o (m), per face
    std::vector<double> surface_grad_hx;     ///< Unlimited head gradient ∂h/∂x, per face
    std::vector<double> surface_grad_hy;     ///< Unlimited head gradient ∂h/∂y, per face
    std::vector<double> surface_grad_hx_lim; ///< Slope-limited head gradient ∂h/∂x, per face
    std::vector<double> surface_grad_hy_lim; ///< Slope-limited head gradient ∂h/∂y, per face
    MeshSnowSnapshot surface_snow;        ///< Accepted snow state/ledgers, SI; own completed clock.
    std::vector<double> surface_rainfall; ///< Rainfall intensity (m/s), per face
    std::vector<double>
        surface_coupling_flux; ///< Coupling flux to SWMM node (m/s, + = into 2D), per face
    std::vector<double> surface_net_source; ///< Net source/sink (m/s), per face
    std::vector<double>
        surface_infil_rate; ///< Held infiltration loss rate (m/s, ≥ 0), per face — all zero when no [2D_INFILTRATION*] model resolved
    std::vector<double> surface_infil_cum; ///< Cumulative infiltrated depth (m), per face
    std::vector<double> surface_rain_cum;  ///< Cumulative rainfall volume (m³), per face
    /**
     * @brief 2D surface species concentration (overland transport S1/S2).
     * @details Layout: [species * surface_tri_count + face], species-major to
     *          match the engine's own cell store. `surface_species_count`
     *          rows in the 1D row order (pollutants, MSX, age,
     *          temperature — see `surface_species_names`).
     *          A dry cell reports 0 (its mass is held, not divided).
     *          Empty when the model carries no 2D transport.
     */
    std::vector<double> surface_species_conc;
    int surface_species_count = 0;
    /// S4: the 2D row names in row order (pollutant ids, MSX ids,
    /// `__WATER_AGE__`, `__TEMPERATURE__`) — `surface_species_count` entries.
    /// Null before S4 / when 2D transport is off; consumers fall back to
    /// `pollut_names`.
    const std::vector<std::string>* surface_species_names = nullptr;
    /// S4b: per-row unit labels in the same order as `surface_species_names`
    /// (pollutant units "MG/L" | "UG/L" | "#/L", the MSX species' declared
    /// units, "hours" for `__WATER_AGE__`, "degC" for `__TEMPERATURE__`).
    /// Null when 2D transport is off.
    const std::vector<std::string>* surface_species_units = nullptr;
    /**
     * @brief S7: buildup on the cells' land-use surfaces, per surface species
     *        (the pollutant and MSX rows only — the first
     *        `surface_buildup_count` rows of `surface_species_names`), user
     *        mass per acre (US) or hectare (SI), summed over the cell's land
     *        uses. Layout `[species * surface_tri_count + face]`. Empty when
     *        no `[2D_COVERAGES]` row resolved.
     */
    std::vector<double> surface_buildup;
    int surface_buildup_count = 0;
    /**
     * @brief G-O: the two-zone `[2D_AQUIFER]` kernel's per-cell state, SI,
     *        one value per face (`surface_tri_count`), empty when no aquifer
     *        resolved. Rates are the cell's LAST firing (held between
     *        firings, like the surface's held infiltration rate).
     */
    bool gw2d_active = false;
    std::vector<double> gw2d_table_elev; ///< water-table elevation (m) = bed + hg
    std::vector<double> gw2d_hg;         ///< saturated thickness (m)
    std::vector<double>
        gw2d_hu; ///< bulk unsaturated storage (m of water); the sigma column total under closure B
    std::vector<double> gw2d_recharge; ///< q0 (m/s), + down, − capillary rise
    std::vector<double> gw2d_lateral;  ///< net lateral Darcy into the cell (m³/s)
    std::vector<double>
        gw2d_node_exchange;                ///< exchange with a 1D node (m³/s), + out of the aquifer
    std::vector<double> gw2d_deep;         ///< deep loss (m/s)
    std::vector<double> gw2d_et;           ///< subsurface ET (m/s, ≥ 0 out)
    std::vector<double> gw2d_dunne;        ///< saturation excess returned to the surface (m³/s)
    std::vector<double> gw2d_infil_in;     ///< infiltration delivered from the surface (m/s)
    std::vector<double> gw2d_link_seepage; ///< G-X3: conduit seepage delivered in (m³/s)
    /// T7.5: the aquifer's transported tuple, `[s * n_cells + c]`, as
    /// CONCENTRATIONS (mass / water volume of the zone) — the quantity a
    /// reader plots, derived here so no consumer has to know how the kernel
    /// stores it. A zone with no water reports 0 rather than dividing.
    std::vector<double> gw2d_sat_conc;
    std::vector<double> gw2d_unsat_conc;
    /// `[s * kTerms + t]` cumulative species ledger; the term order is the
    /// `terms` attribute the writer emits.
    std::vector<double> gw2d_species_ledger;
    int gw2d_species_count = 0;
    const std::vector<std::string>* gw2d_species_names = nullptr;
    /// Static per-cell descriptors (filled every snapshot; the writer stores
    /// them once): aquifer bottom elevation (m) and the resolved closure
    /// (SWMM_GW2D_CLOSURE_*: 0 closed form, 1 enslaved, 2 sigma).
    std::vector<double> gw2d_bed_elev;
    std::vector<int> gw2d_closure;
    /// Closure B water content per σ layer, `[layer * surface_tri_count + face]`,
    /// layer 0 at the ground surface; `gw2d_m_layers` layers. A cell not under
    /// closure B carries 0 in every layer (mask with `gw2d_closure`).
    std::vector<double> gw2d_theta_sigma;
    int gw2d_m_layers = 0;
    /// Domain ledger (m³, cumulative): recharge, lateral, deep, node, dunne,
    /// caprise, et, infil_in, init_storage, storage (live, incl. accumulators),
    /// link (G-X3, conduit seepage in), continuity residual (ledgered) — the
    /// historical order above, then named source injection and extraction.
    std::vector<double> gw2d_ledger;
    /// Cumulative exchange per `[2D_AQUIFER_NODE]` bed (m³, + out of the
    /// aquifer into the pipe), in the authored bed order; `gw2d_node_names`
    /// is the parallel name list (null when there are no beds).
    std::vector<double> gw2d_bed_exchange_cum;
    const std::vector<std::string>* gw2d_node_names = nullptr;

    // P9 thermal result contract. Values are copied from accepted runtime
    // owners on the simulation thread; energy terms are cumulative signed J.
    // Missing cells/layers are NaN so a report never fabricates a temperature.
    bool thermal2d_active = false;
    int thermal2d_layer_count = 0;
    int thermal2d_surface_budget_terms = 6;
    int thermal2d_ground_budget_terms = 12;
    std::vector<double> thermal2d_water_temperature; ///< degC, face
    std::vector<double> thermal2d_bed_temperature;   ///< degC, face
    std::vector<double> thermal2d_bed_energy;        ///< J, face
    std::vector<double> thermal2d_bed_capacity;      ///< J K-1, face
    /// Local finite-bed porewater species outputs, species-major [species, face].
    /// Temperature rows are omitted; age is expressed in hours. A cell without
    /// a local bed pore volume is NaN in each field.
    int thermal2d_bed_species_count = 0;
    std::vector<std::string> thermal2d_bed_species_names;
    std::vector<std::string> thermal2d_bed_species_units;
    std::vector<double> thermal2d_bed_pore_volume;
    std::vector<double> thermal2d_bed_species_concentration;
    /// Cumulative exchange amount, positive from surface water into the bed,
    /// in the corresponding reported species unit multiplied by m3.
    std::vector<double> thermal2d_bed_species_exchange;
    /// Cumulative local bed age generation in hour m3.
    std::vector<double> thermal2d_bed_age_generation;
    /// [face, term]: radiation, sensible, latent, deep boundary, water->bed,
    /// accepted non-advective water increment. All terms are cumulative J.
    std::vector<double> thermal2d_surface_budget;
    std::vector<double> thermal2d_evaporation_m3;     ///< cumulative accepted evaporation, face
    std::vector<double> thermal2d_ground_temperature; ///< capacity-weighted degC, face
    std::vector<double> thermal2d_ground_energy;      ///< J, face
    std::vector<double> thermal2d_ground_capacity;    ///< J K-1, face
    /// [layer, face], fixed-grid depth positive downward.
    std::vector<double> thermal2d_ground_layer_center_m;
    std::vector<double> thermal2d_ground_layer_temperature;
    std::vector<double> thermal2d_ground_layer_energy;
    std::vector<double> thermal2d_ground_layer_capacity;
    /// [face, term]: initial, advective, source, surface, deep, latent,
    /// lateral, water contact, channel contact, residual, pending lateral, LID contact.
    std::vector<double> thermal2d_ground_budget;
    /// Mesh-connected Richards LID thermal stores, in stable [lid_layer]
    /// order. Static arrays describe the node/face/physical LID cell mapping;
    /// time-varying arrays carry accepted canonical energy and capacity.
    int thermal2d_lid_layer_count = 0;
    std::vector<int> thermal2d_lid_layer_node_index;
    std::vector<int> thermal2d_lid_layer_face_index;
    std::vector<int> thermal2d_lid_layer_physical_index;
    std::vector<int> thermal2d_lid_layer_control_index;
    std::vector<int> thermal2d_lid_layer_authored_index;
    std::vector<std::string> thermal2d_lid_layer_node_id;
    std::vector<double> thermal2d_lid_layer_top_m;
    std::vector<double> thermal2d_lid_layer_bottom_m;
    std::vector<double> thermal2d_lid_layer_area_m2;
    std::vector<double> thermal2d_lid_layer_temperature;
    std::vector<double> thermal2d_lid_layer_energy;
    std::vector<double> thermal2d_lid_layer_capacity;
    std::vector<double> thermal2d_lid_layer_ground_contact_j;

    std::vector<double>
        surface_edge_flux; ///< Normal integrated edge flux m3/s, [cell*surface_edge_stride+edge].
    std::vector<double>
        surface_vert_head; ///< Reconstructed head at vertices (m) — SOLVER field (dry-cell head = bed)
    std::vector<double>
        surface_vert_depth; ///< SIGNED vertex depth η_v − z_v (m) — wet-masked, wetted-contact-gated render reconstruction; > 0 where water reaches the vertex, 0 = no-data sentinel (older engines also emitted negatives on the dry side of partially wet cells — readers stay negative-tolerant)
    std::vector<double> surface_face_vx;        ///< Cell-centred velocity X (m/s), per face
    std::vector<double> surface_face_vy;        ///< Cell-centred velocity Y (m/s), per face
    std::vector<double> surface_continuity_err; ///< Per-cell continuity residual (m³/s), per face

    // Cumulative rendering envelopes (SI-native, monotone over the run), per face.
    // A snapshot of these at any time is the envelope up to that time; the 2D
    // output plugin overwrites the fixed [nFace] envelope datasets in place.
    std::vector<double> surface_stat_max_depth;    ///< Max overland depth ψ_o (m), per face
    std::vector<double> surface_stat_max_velocity; ///< Max cell speed |v| (m/s), per face
    std::vector<double> surface_stat_max_cont_err; ///< Max |continuity residual| (m³/s), per face
    // Whole-run statistics up to the snapshot, per face; NaN where a cell has no sample.
    std::vector<double> surface_stat_max_head;          ///< Max free-surface elevation (m)
    std::vector<double> surface_stat_min_head;          ///< Min free-surface elevation (m)
    std::vector<double> surface_stat_mean_depth;        ///< Time-weighted mean depth (m)
    std::vector<double> surface_stat_mean_vx;           ///< Time-weighted mean velocity X (m/s)
    std::vector<double> surface_stat_mean_vy;           ///< Time-weighted mean velocity Y (m/s)
    std::vector<double> surface_stat_peak_vx;           ///< Velocity X at the max speed (m/s)
    std::vector<double> surface_stat_peak_vy;           ///< Velocity Y at the max speed (m/s)
    std::vector<double> surface_stat_time_max_depth;    ///< Time of max depth (h from start)
    std::vector<double> surface_stat_time_max_velocity; ///< Time of max speed (h from start)
    std::vector<double> gw2d_infil_capacity; ///< Aquifer top-interface receiving capacity (m s-1)
    std::vector<double>
        gw2d_infil_remaining; ///< Remaining receiving allowance after pending receipts (m3)
    std::vector<double> gw2d_infil_refresh; ///< Capacity refresh time since simulation start (s)
    std::vector<double> gw2d_infil_pending; ///< Reserved surface water pending aquifer firing (m3)
    std::vector<double>
        gw2d_reject; ///< Rejected top-interface delivery returned to surface (m3 s-1)
    std::vector<double> gw2d_reject_cum; ///< Cumulative rejected top-interface delivery (m3)
    std::vector<double> gw2d_dunne_cum;  ///< Cumulative physical saturation excess (m3)
    std::vector<double> gw2d_et_pending;
    std::vector<double> gw2d_et_potential_cum;
    std::vector<double> gw2d_et_surface_cum;
    std::vector<double> gw2d_et_soil_cum;
    std::vector<double> gw2d_et_unused_cum;
    std::vector<double> gw2d_et_surface;
    std::vector<double> gw2d_et_potential;
    std::vector<double> gw2d_et_stress;
    std::vector<double> gw2d_et_refresh;

    // Appended for plugin-ABI compatibility: initial finite local-bed stores.
    /// Initial local-storage bed sensible energy, constant `[face]` over time.
    std::vector<double> thermal2d_bed_initial_energy;
    /// Initial finite bed-porewater amount, species-major `[species, face]`;
    /// age is converted from seconds to hours, matching the reported species.
    std::vector<double> thermal2d_bed_species_initial_amount;
    // Additive groundwater completion output, absent for compatibility BULK profiles.
    int gw2d_transport_layers = 0, gw2d_boundary_count = 0;
    std::vector<double> gw2d_layer_mass, gw2d_layer_concentration; // [species,layer,face]
    std::vector<double> gw2d_boundary_water; // [boundary,4]: requested in/out, accepted in/out
    std::vector<double>
        gw2d_boundary_species; // [species,boundary,4]: advective in/out, imposed in/out
    std::vector<int> gw2d_boundary_cell_edge;  // [boundary,2], zero-based
    std::vector<double> gw2d_transport_ledger; // [species,20], append-only public SPL terms
    // Appended for plugin-ABI compatibility: groundwater Darcy specific discharge
    // (m/s), cell reconstruction of the last gathered lateral face flows (held).
    std::vector<double> gw2d_qx, gw2d_qy;
    // Appended for plugin-ABI compatibility: mesh frozen-ground slab state per face.
    // Empty without [2D_FROZEN_GROUND]; a cell no row covers is NaN.
    std::vector<double> surface_frozen_fraction;           ///< Frozen fraction of the slab, 0..1
    std::vector<double> surface_frozen_ground_temperature; ///< Slab temperature, degC
    // Appended for plugin-ABI compatibility: the sealed lids of the 2D-coupled nodes with
    // SurDepth > 0, in ascending node order; `coupling_lid_node_names` is the parallel name
    // list. Codes: 1 sealed, 2 blown out, 3 closing. Empty (null) without sealed lids.
    std::vector<double> coupling_lid_state;
    const std::vector<std::string>* coupling_lid_node_names = nullptr;
    // Appended for plugin-ABI compatibility: AMR DYNAMIC. Per authored face, the level of the
    // run cell that holds it in the [2D_REFINEMENT] tree (0 = a base triangle; the authored
    // level is the deepest); a green half of a coarse leaf is -(level + 1). Empty when AMR is
    // OFF, so the output plugin writes Mesh2_face_level only for a dynamic run.
    std::vector<int8_t> surface_level;

    // Optional per-face uncertainty quantiles from the 2D spectral ROM
    // ([2D_ROM]/[UNCERTAINTY]). Empty when no 2D ROM is active; otherwise sized
    // `surface_tri_count` and refreshed at report cadence. q50 tracks the
    // deterministic depth by construction (nominal member is zero-deviation),
    // so these are purely additive and change no deterministic output field.
    std::vector<double> surface_rom_q05; ///< 5th-percentile overland depth (m), per face
    std::vector<double> surface_rom_q50; ///< Median overland depth (m), per face
    std::vector<double> surface_rom_q95; ///< 95th-percentile overland depth (m), per face
    /// Fraction of ROM members whose depth exceeds surface_rom_exceed_depth, per
    /// face. Empty unless [2D_ROM] EXCEED_DEPTH > 0.
    std::vector<double> surface_rom_p_exceed;
    double surface_rom_exceed_depth = 0.0; ///< Threshold (m) behind surface_rom_p_exceed
};

} /* namespace openswmm */

#endif /* OPENSWMM_SIMULATION_SNAPSHOT_HPP */
