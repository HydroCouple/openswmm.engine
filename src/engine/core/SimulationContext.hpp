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
 * @file      SimulationContext.hpp
 * @brief     The central, reentrant simulation context for the new engine.
 *
 * @details SimulationContext is the single owner of all simulation state.
 *          It replaces the ~70 global variables in src/solver/globals.h with
 *          a value type that is thread-safe (one context per thread) and
 *          trivially clonable for parallel runs.
 *
 * ### Architecture summary
 *
 * | Legacy (globals.h) | New location |
 * |--------------------|-------------|
 * | `FlowUnits`, `RouteModel`, … | `ctx.options` (SimulationOptions) |
 * | `StartDate`, `EndDate`, `ElapsedTime`, … | `ctx.current_time`, `ctx.options.*` |
 * | `Node[]`, `Nnodes[]` | `ctx.nodes` (NodeData) + `ctx.node_names` (NameIndex) |
 * | `Link[]`, `Nlinks[]` | `ctx.links` (LinkData) + `ctx.link_names` (NameIndex) |
 * | `Subcatch[]`, `Nsubcatch` | `ctx.subcatches` (SubcatchData) + `ctx.subcatch_names` |
 * | `Gage[]`, `Ngages` | `ctx.gages` (GageData) + `ctx.gage_names` |
 * | `Pollut[]`, `Npolluts` + quality state | `ctx.pollutants` (PollutantData) |
 * | `Tseries[]` / `Curve[]` | `ctx.tables` (TableData; kind-aware find_curve/find_timeseries) |
 * | `Coord[]` | `ctx.spatial` (SpatialFrame) |
 * | — (new) | `ctx.user_flags` (UserFlags) |
 *
 * ### Lifecycle
 *
 * ```
 * ctx.reset()          — full cold reset (call before re-running)
 * ctx.save_state()     — snapshot current state into old-step arrays
 * ctx.advance(dt)      — advance simulation clock by dt seconds
 * ctx.output_due()     — true when elapsed_ms >= next_report_ms (legacy grid)
 * ctx.is_complete()    — true when current_time >= end_time
 * ```
 *
 * ### Thread safety
 *
 * A SimulationContext must not be shared between threads without external
 * synchronization. The IO thread receives a **deep copy** (SimulationSnapshot)
 * posted through the ring queue — not a pointer to the live context.
 *
 * @see Legacy reference: src/solver/globals.h
 * @see src/engine/data/NodeData.hpp
 * @see src/engine/data/LinkData.hpp
 * @see src/engine/data/SubcatchData.hpp
 * @see src/engine/data/GageData.hpp
 * @see src/engine/data/PollutantData.hpp
 * @see src/engine/data/TableData.hpp
 * @see src/engine/data/NameIndex.hpp
 * @see src/engine/core/SimulationOptions.hpp
 * @see src/engine/core/SpatialFrame.hpp
 * @see src/engine/core/UserFlags.hpp
 * @see include/openswmm/plugin_sdk/SimulationSnapshot.hpp
 * @ingroup engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_SIMULATION_CONTEXT_HPP
#define OPENSWMM_ENGINE_SIMULATION_CONTEXT_HPP

#include <cmath>
#include <ctime>
#include <functional>
#include <limits>
#include "Constants.hpp"
#include "ControlRecorder.hpp"
#include "FilePathPair.hpp"
#include "ResultSeries.hpp"
#include "../data/ArdConfigData.hpp"
#include "../data/BedZoneData.hpp"
#include "../data/ChannelThermalData.hpp"
#include "../data/GageData.hpp"
#include "../data/HeatData.hpp"
#include "../data/WaterAgeData.hpp"
#include "../data/LidLayerSpeciesData.hpp"
#include "../data/LinkData.hpp"
#include "../data/NameIndex.hpp"
#include "../data/NodeData.hpp"
#include "../data/NodeSubtypes.hpp"
#include "../data/LinkSubtypes.hpp"
#include "../data/PollutantData.hpp"
#include "../data/ReactionData.hpp"
#include "../data/SpeciesRegistry.hpp"
#include "../data/SubcatchData.hpp"
#include "../data/TableData.hpp"
#include "SimulationOptions.hpp"
#include "SpatialFrame.hpp"
#include "UserFlags.hpp"
#include "../data/QualityData.hpp"
#include "../data/InitialQualityData.hpp"
#include "../data/InflowData.hpp"
#include "../data/InfraData.hpp"
#include "../data/NodeCoupling2DData.hpp"
#include "../data/Rainfall2DData.hpp"
#include "../hydraulics/Transect.hpp"
#include "../hydraulics/XSectBoundary.hpp"
#include "../hydraulics/ChebSection.hpp"
#include "../data/HydrologyData.hpp"
#include "../data/ForcingData.hpp"
#include "../hydrology/Climate.hpp"
#include "../hydrology/FrozenGround.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace openswmm {

// ============================================================================
// Plugin specification (from [PLUGINS] section)
// ============================================================================

/**
 * @brief One plugin entry from the [PLUGINS] section.
 *
 * @details path is the shared library path (.so/.dylib/.dll).
 *          init_args are the remaining tokens on the same line, passed
 *          verbatim to IOutputPlugin::initialize() / IReportPlugin::initialize().
 *
 * @ingroup engine_core
 */
struct PluginSpec {
    std::string path;                   ///< Shared library path
    std::vector<std::string> init_args; ///< Extra tokens from the [PLUGINS] row
};

// ============================================================================
// [PROCESS_COMPONENTS] section spec — process-component registrations
// ============================================================================

/**
 * @brief One row of [PROCESS_COMPONENTS] (Unified Transport suite, D-UT8).
 *
 * @details `id` is a registered component id
 *          (e.g. `org.hydrocouple.openswmm.reactions`) or — reserved for the
 *          HC2 phase — a shared-library path exporting
 *          `hydrocouple_component_info()`. `config_path` is the component's
 *          external configuration file (the `config="…"` argument), resolved
 *          relative to the parent .inp per the [2D_MESH_FILE] rules. `args`
 *          holds any further key="value" pairs verbatim.
 *
 * @see plans/transport/TRANSPORT_IO_PLUGIN_CONFIG_PLAN.md §2
 */
struct ProcessComponentSpec {
    std::string id;                                        ///< Component id (or library path — HC2)
    std::string config_path;                               ///< config="…" argument (may be empty)
    std::vector<std::pair<std::string, std::string>> args; ///< other key/value args

    /// Effective path the config was READ from (set by
    /// resolve_process_components; empty until then). IO3 uses it to copy
    /// the config file alongside a save-as so relative references never
    /// dangle in the destination directory. A model read from a container
    /// has it set before resolution, to the copy restored beside the container.
    std::string resolved_config_path;

    /// The path to read the configuration from: the restored or resolved file when there is
    /// one, else the authored token (relative to the model's folder).
    [[nodiscard]] const std::string& read_path() const noexcept {
        return resolved_config_path.empty() ? config_path : resolved_config_path;
    }
};

// ============================================================================
// [FILES] section spec — secondary file references
// ============================================================================

/**
 * @brief Mode keyword for one [FILES] row — `SAVE` or `USE`.
 *
 * @details `NONE` is the in-memory default for unconfigured slots so the
 *          writer can skip them.  `SAVE` writes data out at simulation end;
 *          `USE` reads data in at simulation start.
 *
 * @ingroup engine_core
 */
enum class FileMode { NONE, SAVE, USE };

/// File format a `SAVE HOTSTART` row writes. Values match the C API's
/// `SWMM_HOTSTART_FORMAT_*`. AUTO is the behaviour of a row with no format
/// keyword: legacy SWMM5 `.hsf`, or native when node LIDs need it.
enum class HotstartFormat { AUTO = 0, LEGACY = 1, NATIVE = 2 };

/**
 * @brief Configuration parsed from the `[FILES]` section.
 *
 * @details Mirrors legacy SWMM5's `Frainfall`, `Frunoff`, `Frdii`,
 *          `Finflows`, `Foutflows`, `FhotstartInput`, `FhotstartOutputs`
 *          structs (see `legacy/engine/iface.c`).  Each kind has an
 *          (`mode`, `path`) pair; modes that the legacy parser doesn't
 *          accept (e.g. RAINFALL only ever reads `USE`) are still stored
 *          so a faithful round-trip is possible — validation can flag
 *          illegal combinations later.
 *
 *          Multi-save HOTSTART (legacy supported up to 10 SAVE rows
 *          with optional datetimes) is now honoured: `hotstart_saves`
 *          is a vector and the parser appends per row.  The C API's
 *          singular `HOTSTART_SAVE_PATH` / `_DATETIME` keys operate on
 *          slot 0 as a back-compat sugar for GUI clients that only
 *          surface a single hot-start save.
 *
 * @ingroup engine_core
 */
struct HotstartSaveEntry {
    FilePathPair path;
    /// Optional `SAVE HOTSTART` datetime as a SWMM decimal day.
    /// `0.0` means "no datetime — write at end of run".
    double datetime = 0.0;
    /// Optional trailing `LEGACY` / `NATIVE` keyword on the row.
    HotstartFormat format = HotstartFormat::AUTO;
};

struct FilesSpec {
    FileMode rainfall_mode = FileMode::NONE;
    FilePathPair rainfall_path;

    FileMode runoff_mode = FileMode::NONE;
    FilePathPair runoff_path;

    FileMode rdii_mode = FileMode::NONE;
    FilePathPair rdii_path;

    /// Legacy semantics: USE only.
    FilePathPair inflows_path;

    /// Legacy semantics: SAVE only.
    FilePathPair outflows_path;

    /// Legacy semantics: USE — single hot-start input file.
    FilePathPair hotstart_use_path;

    /// Legacy semantics: SAVE — one or more hot-start output files,
    /// each with an optional datetime (SWMM decimal day, 0 = end of
    /// run).  Legacy supported up to 10; we don't enforce that here.
    std::vector<HotstartSaveEntry> hotstart_saves;

    /**
     * @brief Test whether an interface-file operation is configured.
     *
     * Does not access the filesystem. Mode flags count even with empty paths; FilePathPair emptiness
     * refers to the authored token, not its resolved cache.
     * @return True if any rainfall/runoff/RDII mode is enabled or an inflow/outflow/hotstart path or
     *     save schedule is present.
     */
    [[nodiscard]] bool has_any() const noexcept {
        return rainfall_mode != FileMode::NONE || runoff_mode != FileMode::NONE ||
               rdii_mode != FileMode::NONE || !inflows_path.empty() || !outflows_path.empty() ||
               !hotstart_use_path.empty() || !hotstart_saves.empty();
    }
};

/**
 * @brief How a restart record seeds a run (`[RESTART] MODE`).
 */
enum class RestartMode {
    INITIAL_CONDITIONS = 0, ///< Object state at the target's own start date; new run ledgers.
    CONTINUE = 1            ///< The saved engine checkpoint: clocks, histories and ledgers.
};

/**
 * @brief Container a run records its restart states into (`[RESTART] RECORD_FORMAT`).
 *
 * Chosen explicitly, never from a file suffix.
 */
enum class RestartFormat { NONE = 0, GEOPACKAGE = 1, HDF5 = 2 };

/**
 * @brief The `[RESTART]` section: which saved state starts the run, and where this run records
 *        its own states.
 *
 * A restart record holds the bytes of a native hot start file captured at an accepted step. Paths
 * resolve against the input file like `[FILES]` paths.
 */
struct RestartSpec {
    FilePathPair source_file;  ///< SOURCE_FILE; empty turns restoring off.
    std::string source_run;    ///< SOURCE_RUN; empty selects the file's only run.
    std::string source_record; ///< SOURCE_RECORD: a record ID, or LATEST resolved at start.
    RestartMode mode = RestartMode::INITIAL_CONDITIONS; ///< MODE.
    FilePathPair record_file;                           ///< RECORD_FILE; empty turns recording off.
    RestartFormat record_format = RestartFormat::NONE;  ///< RECORD_FORMAT.
    std::vector<double> record_at;    ///< RECORD_AT rows as decimal days; 0.0 is END.
    double record_every = 0.0;        ///< RECORD_EVERY interval in seconds; 0 is none.
    bool record_continuation = false; ///< RECORD_CONTINUATION: embed the engine checkpoint.

    /** @brief True when the section has any setting, so writers emit it. */
    [[nodiscard]] bool has_any() const noexcept {
        return !source_file.empty() || !source_run.empty() || !source_record.empty() ||
               mode != RestartMode::INITIAL_CONDITIONS || !record_file.empty() ||
               record_format != RestartFormat::NONE || !record_at.empty() || record_every > 0.0 ||
               record_continuation;
    }
};

// ============================================================================
// Engine state enumeration
// ============================================================================

/**
 * @brief High-level engine lifecycle state.
 *
 * @details Mirrors SWMM_EngineState in include/openswmm/engine/openswmm_engine.h
 *          but lives in the C++ domain (scoped enum).
 *
 * @ingroup engine_core
 */
enum class EngineState : int32_t {
    CREATED = 0,     ///< Context allocated, no input loaded
    OPENED = 1,      ///< Input file parsed, objects allocated
    INITIALIZED = 2, ///< Initial conditions applied
    RUNNING = 3,     ///< Simulation loop in progress
    PAUSED = 4,      ///< Simulation paused (future hot-swap support)
    ENDED = 5,       ///< Simulation loop completed
    REPORTED = 6,    ///< Summary report written
    CLOSED = 7,      ///< Resources released
    ERROR_STATE = 8, ///< Fatal error; call swmm_engine_last_error()
    BUILDING = 9     ///< Programmatic model construction in progress (no .inp)
};

// ============================================================================
// StateAccessors
// ============================================================================

/**
 * @brief Solver-neutral hooks for reading and writing solver-internal state
 *        (infiltration, groundwater) at hot-start save/load time.
 *
 * @details The state-IO plugin layer intentionally does not depend on
 *          `runoff::RunoffSolver` or `groundwater::GWSolver` types — those are
 *          implementation details of the engine. SWMMEngine wires the engine's
 *          live solvers into these callbacks at open() time so plugins can
 *          read/write per-subcatchment state through `SimulationContext` alone.
 *
 *          Each callback returns `true` if it handled the call, `false` if no
 *          handler is wired (in which case the caller may choose to fall back
 *          to default values or skip that part of the snapshot).
 *
 * @ingroup engine_core
 */
struct StateAccessors {
    /// Guard saves when a caller has no FV dry-inventory accessor.
    std::function<bool()> has_fv_retained_dry_mass;
    std::function<std::string()> get_fv_dry_state;
    std::function<std::string(const std::string&, bool)> set_fv_dry_state;
    std::function<std::vector<double>()> get_fv_retained_pollutant_mass;
    std::function<std::vector<double>()> get_fv_retained_species_mass;
    std::function<std::vector<ChannelThermalRegion>()> get_channel_thermal_regions;
    // Each region appears once. Validate the complete batch before mutation.
    std::function<std::string(const std::vector<ChannelThermalIncrement>&)>
        apply_channel_thermal_increments;
    std::function<std::vector<ChannelSpeciesRegion>()> get_channel_species_regions;
    std::function<std::string(const std::vector<ChannelSpeciesIncrement>&)>
        apply_channel_species_increments;
    std::function<std::string()> get_snow_state;
    // Empty result means valid; false validates without publishing.
    std::function<std::string(const std::string&, bool)> set_snow_state;
    /// Subcatchment surface state for the native hot start (V16): subarea
    /// ponded depths, groundwater flow, and the pollutant and reaction
    /// species surface stores, keyed by name. Same contract as the snow
    /// pair: an empty result from the setter means valid; false validates
    /// without applying.
    std::function<std::string()> get_surface_state;
    std::function<std::string(const std::string&, bool)> set_surface_state;
    /// Read infiltration model id and the 6-double infiltration state into
    /// the caller-provided buffers. `out_infil` must point to a 6-element array.
    std::function<bool(int subcatch_index, int& out_model, double* out_infil)> get_infil_state;

    /// Apply infiltration state to a subcatchment.
    /// `infil` must point to a 6-element array.
    std::function<bool(int subcatch_index, int model, const double* infil)> set_infil_state;

    /// Read groundwater zone state (upper-zone moisture and lower-zone depth).
    std::function<bool(int subcatch_index, double& out_theta, double& out_lower_depth)>
        get_gw_state;

    /// Apply groundwater zone state to a subcatchment.
    std::function<bool(int subcatch_index, double theta, double lower_depth)> set_gw_state;

    /// True iff the read-side accessors are wired.
    bool can_read() const noexcept {
        return static_cast<bool>(get_infil_state) || static_cast<bool>(get_gw_state);
    }

    /// True iff the write-side accessors are wired.
    bool can_write() const noexcept {
        return static_cast<bool>(set_infil_state) || static_cast<bool>(set_gw_state);
    }
};

// ============================================================================
// 2D model-IO bridge (forward declarations)
// ============================================================================

// Plain 2D data structs (all header-only and define-free; see
// src/engine/2d/data/). Forward-declared so SimulationContext can carry
// non-owning pointers without pulling the 2D module into every TU.
namespace twoD {
struct MeshData;
struct SolverOptions2D;
struct AuthoredValues2D;
struct BoundaryData;
class Infil2D;
class SurfaceRouter2D;
struct PendingBoundaryRow;
struct PendingEdgeConveyanceRow;
struct PendingInitialQualityRow;
struct PendingInitialBedQualityRow;
struct PendingBoundaryQualityRow;
struct GwTransportData;
class SurfaceQuality2D;          // S7 (2026-09-19)
struct SubsurfaceConfig;         // G1: the [2D_AQUIFER*] rows
struct SubsurfaceState;          // G1: the running two-zone kernel state
struct SubsurfaceTransportState; // T7.5: and what is dissolved in it
} // namespace twoD

// ============================================================================
// SimulationContext
// ============================================================================

/**
 * @brief Central, reentrant simulation context.
 *
 * @details Owns all simulation data. Passed by (non-const) reference to every
 *          solver function. One context per concurrent simulation.
 *
 * @ingroup engine_core
 */
struct SimulationContext {

    // =========================================================================
    // Engine state
    // =========================================================================

    /** @brief Current lifecycle state of the engine. */
    EngineState state = EngineState::CREATED;

    /**
     * @brief Wall-clock time stamped at the start of SWMMEngine::open().
     *
     * @details Reported as "Analysis begun on:" and used as the origin for
     *          "Total elapsed time:" in the .rpt. Stamped before input
     *          parsing so that parse + cross-reference resolution +
     *          validation + module initialization are all included in the
     *          reported elapsed time. This matches legacy, which takes its
     *          timestamp in report_writeLogo() before project_readInput()
     *          (see legacy/engine/report.c). Zero until open() runs.
     */
    std::time_t wall_start = 0;

    // =========================================================================
    // Project title / notes
    // =========================================================================

    /**
     * @brief Project title and notes (from [TITLE] section).
     *
     * @details Each entry is one line of free-form text from the [TITLE]
     *          section of the .inp file. Lines beginning with ";;" (comments)
     *          are stripped by the input reader before reaching the handler.
     *
     * @see Legacy: Title[MAXTITLE] in globals.h (limited to 3 lines)
     */
    std::vector<std::string> title_notes;

    /**
     * @brief Sections the solver never reads, kept verbatim so a save does not
     *        delete them: `[LABELS]`, `[BACKDROP]`, `[PROFILE]`.
     *
     * @details Keyed by section tag, holding the data lines exactly as they
     *          were read (comments and blank lines already stripped by the
     *          reader). Legacy SWMM has no `case` for any of them in
     *          `parseLine`, so their content is whatever the authoring GUI
     *          chose to put there and no engine can validate it — which is
     *          precisely why replaying it byte-for-byte is both the safest and
     *          the most faithful thing to do.
     *
     *          These were registered as no-op handlers, so a model's map
     *          labels and backdrop image vanished on the first Open → Save.
     */
    std::map<std::string, std::vector<std::string>> passthrough_sections;

    // =========================================================================
    // Options & configuration
    // =========================================================================

    /**
     * @brief Parsed simulation options (from [OPTIONS] section).
     * @see Legacy: FlowUnits, RouteModel, RouteStep, … in globals.h
     */
    SimulationOptions options;

    /**
     * @brief Daily climate state — temperature, evaporation, wind, humidity.
     *
     * @details Scalar broadcast to all subcatchments; updated at the runoff
     *          step boundary by SWMMEngine. Lives on the context so that
     *          downstream solvers (RDII exponential IA, future models)
     *          can read it through `ctx.climate_state` without reaching
     *          into the engine.
     *
     * @see Legacy: Temp, Evap, Wind, Humidity in globals.h
     */
    climate::ClimateState climate_state;

    // =========================================================================
    // Simulation clock
    // =========================================================================

    /**
     * @brief Current simulation time in SECONDS from start_date.
     *
     * @details Updated by TimestepController::advance() with the routing
     *          step in seconds (TimestepController.cpp:88). The value 0.0
     *          corresponds to options.start_date.
     *
     *          The companion field current_date is the OADate (decimal
     *          days since 12/30/1899) computed via
     *          datetime::addSeconds(start_date, current_time).
     *
     *          Callers that need elapsed time in decimal days (e.g. the
     *          control engine's SIM_TIME premise) must divide by
     *          constants::SEC_PER_DAY.  Legacy `ElapsedTime` is in days;
     *          this field stores seconds.
     *
     * @see Legacy: ElapsedTime in globals.h (legacy is in days)
     */
    double current_time = 0.0;

    /**
     * @brief Absolute current date/time (decimal days, OADate (days since 12/30/1899)).
     *
     * @details = options.start_date + current_time
     *
     * @see Legacy: StartDateTime + ElapsedTime in globals.h
     */
    double current_date = 0.0;

    /**
     * @brief Elapsed routing time in MILLISECONDS from start_date.
     *
     * @details Legacy-parity clock: accumulated exactly as legacy
     *          `NewRoutingTime = NewRoutingTime + 1000.0 * routingStep`
     *          (swmm5.c / routing.c:309). Kept alongside current_time
     *          (seconds) because the two accumulations are NOT
     *          FP-identical; report scheduling and report datestamps
     *          must use this clock to match legacy bit-for-bit.
     *
     * @see Legacy: NewRoutingTime in globals.h
     */
    double elapsed_ms = 0.0;

    /**
     * @brief Elapsed routing time (ms) at the START of the current step.
     *
     * @details Legacy OldRoutingTime; with elapsed_ms brackets the report
     *          instant for interpolated output.
     */
    double old_elapsed_ms = 0.0;

    /**
     * @brief Next report instant in MILLISECONDS from start_date.
     *
     * @details Legacy ReportTime: seeded to 1000*report_step at start and
     *          advanced by 1000*report_step per period (swmm5.c:721,1044).
     *          The grid is anchored at SIM start; periods whose datestamp
     *          falls before options.report_start are skipped (not written)
     *          but the grid still advances — exactly legacy
     *          output_saveResults() (output.c:481).
     */
    double next_report_ms = 0.0;

    /**
     * @brief Where this routing instant falls between the two runoff times.
     * @details Legacy's `f = (routingTime - OldRunoffTime) /
     *          (NewRunoffTime - OldRunoffTime)`, clamped to [0,1]
     *          (routing.c:707). It weights EVERY subcatchment quantity handed
     *          to a node this step — the runoff flow in
     *          addWetWeatherInflows, and the washoff load right beside it in
     *          surfqual_getWtdWashoff. SWMMEngine::assembleLateralInflows
     *          forms it and publishes it here so the quality loaders use the
     *          same number rather than assuming a midpoint.
     */
    double runoff_interp_f = 1.0;

    /**
     * @brief Time remaining until the next control rule event (seconds).
     *
     * @details 0.0 means no control step scheduled; updated by the control
     *          rule processor.
     */
    double dt_controls_remaining = 0.0;

    // =========================================================================
    // Object data stores (Structure-of-Arrays)
    // =========================================================================

    /**
     * @brief All node state and properties.
     * @see Legacy: Node[], NodeStats[] in globals.h + TNode in objects.h
     */
    NodeData nodes;

    /**
     * @brief Relational side-tables for node subtypes (storage/outfall/divider).
     *
     * @details Phase 1 (shadow) of the relational node refactor: built from
     *          `nodes` at hydraulics init and kept as an exact mirror of the
     *          wide subtype arrays. Not yet read by the solver. See
     *          docs/relational/RELATIONAL_NODE_REFACTOR_PLAN.md and
     *          src/engine/data/NodeSubtypes.hpp.
     */
    NodeSubtypes node_subtypes;

    /**
     * @brief All link state and properties.
     * @see Legacy: Link[], LinkStats[] in globals.h + TLink in objects.h
     */
    LinkData links;

    /**
     * @brief Relational per-subtype link side-tables (Phase 6) — the link
     *        analogue of node_subtypes. Authoritative store for conduit/pump/
     *        orifice/weir/outlet config; shared fields (xsect_*, has_flap_gate,
     *        pump_curve_name) stay on `links`. @see data/LinkSubtypes.hpp.
     */
    LinkSubtypes link_subtypes;

    /**
     * @brief All subcatchment state and properties.
     * @see Legacy: Subcatch[], SubcatchStats[] in globals.h + TSubcatch
     */
    SubcatchData subcatches;

    /**
     * @brief All rain gage state and properties.
     * @see Legacy: Gage[] in globals.h + TGage in objects.h
     */
    GageData gages;

    /**
     * @brief Pollutant definitions and per-object quality state.
     * @see Legacy: Pollut[], node.newQual[], link.newQual[] in globals.h
     */
    PollutantData pollutants;

    /**
     * @brief Species registry — the single source of truth for transported
     *        constituents (master plan §4.1, phase T0a). Pollutants occupy
     *        the first slots (index-aligned with the legacy pollutant
     *        index); MSX species append via the reactions component (R1);
     *        reserved age/temperature species append with phases A1/H1.
     *        Rebuilt at each open().
     */
    SpeciesRegistry species_registry;

    /**
     * @brief Multispecies reaction system (EPANET-MSX conventions), parsed
     *        from the reactions component's config file or embedded
     *        [REACTION_*] sections (phase R1). Compiled bytecode arrives
     *        with phase R2.
     */
    ReactionData reactions;

    /**
     * @brief Eulerian ARD transport component configuration, parsed from the
     *        `model.ard` config file registered via [PROCESS_COMPONENTS]
     *        (phase E3: the dispersion subset — global mode + per-conduit
     *        overrides). @see data/ArdConfigData.hpp.
     */
    ArdConfigData ard_config;

    /**
     * @brief Water-age tracking (phase A1a): per-source initial ages parsed
     *        from the waterage component (`model.age`) + the runtime age
     *        state the engines and loaders share. @see data/WaterAgeData.hpp.
     */
    WaterAgeConfigData water_age_config;
    WaterAgeState water_age_state;

    /**
     * @brief A4: per-(LID unit, layer, species) transported state.
     * @see data/LidLayerSpeciesData.hpp — generic over species so H5's
     *      temperature is a row rather than a second array.
     */
    LidLayerSpeciesState lid_layer_state;

    /**
     * @brief Heat transport (phase H1): per-source inlet temperatures parsed
     *        from the heat component (`model.heat`) + the runtime
     *        temperature state the engines and loaders share.
     *        @see data/HeatData.hpp.
     */
    HeatConfigData heat_config;
    HeatState heat_state;

    /**
     * @brief The bed / hyporheic transient-storage zone (phase H6b).
     *
     * @details One entry per LINK, carrying a temperature and a per-species
     *          concentration. It sits beside `heat_state` rather than inside
     *          it because it holds solute state too — the reference's HTS
     *          zone is a transient-storage zone for tracers as much as a
     *          thermal mass. Empty and untouched unless `[HEAT_FLUXES]
     *          SEDIMENT_EXCHANGE` is on. @see data/BedZoneData.hpp.
     */
    BedZoneState bed_state;

    /**
     * @brief Species names as REPORTED (phase A2b): the pollutant names,
     *        then `__WATER_AGE__` when `[OPTIONS] WATER_AGE` is on.
     *
     * @details The `.out` format has exactly one per-species column block,
     *          so age reports as a trailing pseudo-pollutant column. This
     *          vector is the single naming truth the output writers and the
     *          snapshot's `pollut_names` pointer share — built once at open
     *          so the pointer stays valid for the run. `n_reported_species()`
     *          is its length and is what the writers must stride by; plain
     *          `n_pollutants()` remains the TRANSPORT stride for
     *          `nodes.conc` etc. Keeping the two counts distinct and named
     *          is deliberate: conflating them is the stride-slip family
     *          (roadmap lessons 14/15).
     */
    std::vector<std::string> reported_species_names;

    /// Rebuild derived output columns after pre-initialization reaction edits.
    void refreshReportedSpecies() {
        reported_species_names.clear();
        for (int p = 0; p < n_pollutants(); ++p)
            reported_species_names.push_back(pollutant_names.name_of(p));
        if (options.water_age)
            reported_species_names.push_back("__WATER_AGE__");
        if (options.heat_transport)
            reported_species_names.push_back("__TEMPERATURE__");
        reactions.reported_species.clear();
        for (int m = 0; m < reactions.n_species(); ++m) {
            if (!reactions.report_enabled.empty() && !reactions.report_enabled[m])
                continue;
            reactions.reported_species.push_back(m);
            reported_species_names.push_back(reactions.species_name[m]);
        }
    }

    /// Length of reported_species_names (pollutants + age when enabled).
    int n_reported_species() const noexcept {
        return static_cast<int>(reported_species_names.size());
    }

    /**
     * @brief All time series and rating curves.
     * @see Legacy: Tseries[], Curve[] in globals.h + TTable in objects.h
     */
    TableData tables;

    // =========================================================================
    // Name-to-index lookup (O(1))
    // =========================================================================

    /**
     * @brief Node name → node index.
     * @see Legacy: project_findObject(NODE, name) in project.c
     */
    NameIndex node_names;

    /**
     * @brief Link name → link index.
     * @see Legacy: project_findObject(LINK, name) in project.c
     */
    NameIndex link_names;

    /**
     * @brief Subcatchment name → subcatchment index.
     * @see Legacy: project_findObject(SUBCATCH, name) in project.c
     */
    NameIndex subcatch_names;

    /**
     * @brief Rain gage name → gage index.
     * @see Legacy: project_findObject(GAGE, name) in project.c
     */
    NameIndex gage_names;

    /**
     * @brief Pollutant name → pollutant index.
     * @see Legacy: project_findObject(POLLUT, name) in project.c
     */
    NameIndex pollutant_names;

    // NOTE: there is deliberately NO shared name registry for tables.
    // Legacy keeps TSERIES and CURVE in separate hash tables, so a curve and
    // a timeseries may legally share one name; ctx.tables is the authority
    // (each row stores id + type) and lookups are kind-aware via
    // find_timeseries() / find_curve() below.

    // =========================================================================
    // Quality data (landuse, buildup, washoff, treatment)
    // =========================================================================

    NameIndex landuse_names;
    LanduseData landuses;
    BuildupData buildup;
    WashoffData washoff;
    TreatmentData treatment;

    /**
     * @brief Per-element initial quality rows from [INITIAL_QUALITY].
     * @details Pollutant + reserved-species (__WATER_AGE__/__TEMPERATURE__)
     *          per-node/per-link initial values overriding the global
     *          [POLLUTANTS] Cinit / sidecar INITIAL_STATE seeds. Names are
     *          resolved and constituents classified in PostParseResolver.
     */
    InitialQualityData initial_quality;

    // =========================================================================
    // Inflow data (external, DWF, RDII, patterns)
    // =========================================================================

    ExtInflowData ext_inflows;
    DwfData dwf_inflows;
    RDIIAssignData rdii_assigns;

    /** @brief The optional time series of the run; filled when it starts. */
    ResultSeries result_series;
    /// Families swmm_engine_set_run_series asks for: this run only, never stored with the model.
    std::vector<std::string> run_series;
    UnitHydData unit_hyds;    ///< Parsed [HYDROGRAPHS] data
    RDIIDecayData rdii_decay; ///< Parsed [RDII_DECAY] data (exponential IA model)
    PatternData patterns;

    // =========================================================================
    // Infrastructure data (transects, streets, inlets, controls)
    // =========================================================================

    TransectStore transects;
    /// Built transect geometry tables (indexed same as transects).
    std::vector<transect::TransectData> transect_tables;

    /**
     * @brief Compiled piecewise-Chebyshev cross-sections (Phase 4/5).
     * @details One entry per distinct compiled boundary — every POLYGON
     *          link's `[CURVES] XPOLYGON` curve (memoized by
     *          (curve, scale, is_open), see PostParseResolver), and, under
     *          `[OPTIONS] XSECT_GEOMETRY EXACT`, one per distinct built-in
     *          (shape, y_full, w_max) too. Both memoizations mean the pool is
     *          usually far smaller than one entry per link: measured on
     *          Bellinge (953 CIRCULAR conduits), dedup collapses them to 46
     *          unique sections (promptperf.md Phase C — see ChebSection.hpp's
     *          own note for the full finding).
     *          `LinkData::xsect_cheb_idx` indexes into this. `std::deque`,
     *          NOT `std::vector`: `XSectParams::cheb` holds raw pointers into
     *          it, and a vector's reallocation-on-growth would dangle them —
     *          mirroring the same stability concern already documented for
     *          @ref transect_tables in XSectBatch.cpp. A deque never
     *          invalidates existing elements on push_back, and its per-chunk
     *          overhead is negligible beside the sections' own stores.
     */
    std::deque<chebsec::ChebSection> cheb_sections;

    /**
     * @brief Source boundary (arcs/lines) behind each @ref cheb_sections
     *        entry, indexed identically. Host-only; kept only so a boundary
     *        can be recompiled later (e.g. Phase 7 run-time geometry
     *        changes) without re-parsing the originating curve.
     */
    std::deque<std::vector<xsboundary::BElem>> cheb_boundaries;

    /**
     * @brief Slots of @ref cheb_sections / @ref cheb_boundaries no link points
     *        at any more, left behind by run-time section changes
     *        (input::release_cheb_slot). The next section compiled takes one
     *        back before the pools grow (input::take_cheb_slot), so a client
     *        re-applying a link's section thousands of times holds at most
     *        two slots. Host-only, like the pools.
     */
    std::vector<int> cheb_free_slots;
    /// Bumped whenever a link's cross-section/flow properties are recomputed
    /// mid-run (C-API setters via recompute_conduit_flow_properties), so
    /// consumers holding per-link XSectParams caches know to rebuild
    /// (e.g. SWMMEngine's reporting-path cache).
    std::uint64_t xsect_generation = 0;

    /// Bumped by every edit that moves a link's end node or removes or restores a node or link
    /// row before the end of its table, so node_link_index knows to rebuild.
    std::uint64_t link_ends_generation = 0;

    /**
     * @brief The links ending at each node, built on demand by input::node_links.
     *
     * @details Node n's links are links[start[n]] up to links[start[n + 1]], in increasing index;
     *          a link with both ends at n is listed once. Valid while generation equals
     *          link_ends_generation and the node and link counts are the ones it was built at: an
     *          add or pop at the end of a table changes a count, so it needs no bump.
     */
    struct NodeLinkIndex {
        std::uint64_t generation = 0;
        int n_links = -1;
        std::vector<int> start;
        std::vector<int> links;
    } node_link_index;

    /**
     * @brief Links whose cross-section was replaced at run time (Phase 7).
     *
     * @details Populated by swmm_link_set_polygon once the run has STARTED.
     *          A hotstart file records depths and flows but NOT geometry, so a
     *          file saved after such a change reloads with the `.inp` shape and
     *          the changed run's depths — the two no longer describe the same
     *          model. SAVE HOTSTART warns when this is non-empty rather than
     *          serialising the modified boundary chain, which would need a new
     *          `.hsf` version the legacy reader could not consume.
     */
    std::vector<int> xsect_runtime_changed_links;

    /// True when the model was loaded from a GeoPackage, whose hydraulic fields
    /// are stored in CANONICAL internal units (feet/cfs/ft³) — NOT the display
    /// units a .inp uses. resolve_cross_references then SKIPS the display→
    /// internal conversion (convert_inputs_to_internal) so the round-trip is
    /// bit-for-bit identical (no non-invertible ×0.3048). The GeoPackage reader
    /// converts only the cross-section raw geom1-4 (the lone display-unit fields
    /// it stores) itself. Left false for the .inp path.
    bool gpkg_units_internal = false;

    StreetStore streets;
    InletStore inlets;
    InletUsageStore inlet_usages;
    ControlRuleStore control_rules;

    // =========================================================================
    // Events (from [EVENTS] section)
    // =========================================================================

    /**
     * @brief Event time periods for event-based analysis/reporting.
     * @details Each pair is {start, end} in DateTime (decimal days).
     * @see Legacy: TEvent in objects.h
     */
    struct Event {
        double start = 0.0; ///< Event start (DateTime decimal days)
        double end = 0.0;   ///< Event end (DateTime decimal days)
    };
    std::vector<Event> events;

    // =========================================================================
    // Subcatchment adjustment patterns (from [ADJUSTMENTS] section)
    // =========================================================================

    /**
     * @brief Monthly climate adjustment factors from [ADJUSTMENTS] section.
     * @details Copied into ClimateState during initialize(). Stored here so
     *          that input parsing populates them without accessing SWMMEngine.
     * @see Legacy: Adjust struct (temp[], evap[], rain[], hydcon[])
     */
    double adjust_temp[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    double adjust_evap[12] = {
        0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0}; ///< [ADJUSTMENTS] EVAP: ADDED to the evaporation rate (in/day or mm/day), legacy Adjust.evap
    double adjust_rain[12] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    double adjust_hydcon[12] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};

    /**
     * @brief Per-subcatchment pattern indices for N-PERV, DSTORE, INFIL adjustments.
     * @details Index into ctx.tables / pattern tables. -1 = no pattern.
     * @see Legacy: Subcatch[i].nPervPattern, dStorePattern, infilPattern
     */
    std::vector<int> subcatch_n_perv_pattern;
    std::vector<int> subcatch_d_store_pattern;
    std::vector<int> subcatch_infil_pattern;

    /// Base values for pattern-adjusted parameters (populated at init).
    std::vector<double> base_n_perv;
    std::vector<double> base_ds_perv;
    bool has_subcatch_adj_patterns = false; ///< True if any pattern index >= 0

    // =========================================================================
    // Hydrology data (snowpacks, aquifers, LID)
    // =========================================================================

    SnowpackStore snowpacks;
    /// Frozen-ground slabs ([FROZEN_GROUND]); empty and inert without that section.
    frost::FrozenGroundData frozen_ground;
    NameIndex snowpack_names;
    AquiferStore aquifers;
    NameIndex aquifer_names;
    LidControlStore lid_controls;
    std::vector<LidNodeOutlet> lid_node_outlets;
    NameIndex lid_names;
    LidUsageStore lid_usage;

    // =========================================================================
    // Transient deferred-resolution capture lists (input loading only)
    // =========================================================================
    // Sections whose referenced objects may be defined later in the .inp store
    // the raw name here so PostParseResolver can re-resolve after every section
    // has been parsed. Cleared by the resolver; empty outside input loading, so
    // they can never desync with the editing APIs.

    /// [GROUNDWATER] receiving-node names (subcatch index -> node name).
    /// [GROUNDWATER] normally precedes [JUNCTIONS] in EPA SWMM output.
    std::vector<std::pair<int, std::string>> pending_gw_nodes;

    /// [GROUNDWATER] aquifer names (subcatch index -> aquifer name) not yet
    /// defined when the row was read, for [AQUIFERS] placed further down.
    std::vector<std::pair<int, std::string>> pending_gw_aquifers;

    /// Link end-node names (link index -> {from-node name, to-node name}).
    /// Legacy parsing is order-independent, so [CONDUITS] may precede the node
    /// sections; without this the link loads silently orphaned (node1/node2 -1).
    std::vector<std::pair<int, std::pair<std::string, std::string>>> pending_link_nodes;

    // =========================================================================
    // Spatial data
    // =========================================================================

    /**
     * @brief Coordinate reference system and georeferenced coordinates.
     * @see Legacy: Coord[] in globals.h
     */
    SpatialFrame spatial;

    // =========================================================================
    // User-defined flags
    // =========================================================================

    /**
     * @brief User-defined flags from [USER_FLAGS] section.
     * @details New in 6.0.0. No legacy equivalent.
     * @see UserFlags.hpp
     */
    UserFlags user_flags;

    // =========================================================================
    // Object tags (from [TAGS] section)
    // =========================================================================

    // Tags from the [TAGS] section now live per-index on
    // NodeData::tags / LinkData::tags / SubcatchData::tags. Storing
    // them name-keyed here was a latent rename bug — a tagged node
    // would lose its tag the moment `swmm_node_rename` was called.

    // =========================================================================
    // Runtime forcing data
    // =========================================================================

    /**
     * @brief Per-element runtime forcing state (lateral inflows, head
     *        boundaries, rainfall, evap, link settings, quality mass fluxes).
     * @details Set via swmm_forcing_*() API. Applied by applyForcings() in
     *          the step loop. Auto-cleared by clear_reset_entries() at end
     *          of each step (for RESET-persistence entries).
     * @see ForcingData.hpp, openswmm_forcing.h
     */
    ForcingData forcing;

    // =========================================================================
    // Plugin specifications (from [PLUGINS] section)
    // =========================================================================

    /**
     * @brief Plugin library specs parsed from [PLUGINS].
     * @details Consumed by PluginFactory::load_plugins() during open().
     *          New in 6.0.0 — no legacy equivalent.
     */
    std::vector<PluginSpec> plugin_specs;

    /**
     * @brief Process-component registrations parsed from [PROCESS_COMPONENTS].
     * @details Resolved against the ProcessComponentRegistry during open()
     *          (after the input read, mirroring the external 2D mesh file);
     *          each resolved component's config file is parsed and delivered
     *          to its apply hook. Unified Transport suite D-UT8.
     */
    std::vector<ProcessComponentSpec> process_component_specs;

    /**
     * @brief Embedded component sections found in the legacy .inp
     *        ([REACTION_*] today; other component families as they land) —
     *        the D-UT8 embedded-fallback path. (tag, lines) pairs in file
     *        order; consumed after component resolution with a style
     *        warning, or reported ignored when the external file wins.
     */
    std::vector<std::pair<std::string, std::vector<std::string>>> embedded_component_sections;

    /// The .inp line of each row of each embedded section, beside embedded_component_sections
    /// (missing = none: rows from a GeoPackage), so a row's error is reported at its row.
    std::vector<std::vector<int>> embedded_component_lines;

    /**
     * @brief Secondary file references parsed from [FILES].
     * @details Mirrors legacy SWMM5's TFile struct array — rainfall,
     *          runoff, RDII, inflows, outflows, hotstart save/use.
     *          The simulation engine consults specific slots when the
     *          corresponding feature is requested (e.g. interfacing
     *          a routing run with a separately-saved runoff file).
     */
    FilesSpec files;

    /** @brief Restart source and recording parsed from [RESTART]. */
    RestartSpec restart;

    /**
     * @brief The restart record this run started from, filled when initialize() restores one.
     *
     * Empty strings when the run did not start from a record. Writers store it as the run's
     * provenance.
     */
    struct RestartReceipt {
        std::string source;         ///< File the record was read from.
        std::string run_id;         ///< Run that wrote the record.
        std::string record_id;      ///< The record restored.
        std::string mode;           ///< INITIAL_CONDITIONS or CONTINUE.
        bool binary_output = false; ///< The restored checkpoint carries binary results.
    } restart_receipt;

    /**
     * @brief Solver-neutral accessors for reading and writing solver-internal
     *        state at hot-start save/load time.
     *
     * @details Wired by SWMMEngine at open() time so state-IO plugins can
     *          access per-subcatchment infiltration and groundwater state
     *          without depending on solver types.
     */
    StateAccessors state_accessors;

    /**
     * @brief Non-owning pointers to the engine's 2D surface-routing model
     *        storage (mesh, solver options, boundary conditions, parse-time
     *        pending rows).
     *
     * @details Wired by SWMMEngine (wire2DModelIO) so serialization consumers
     *          — the built-in InpWriter and input plugins such as the
     *          GeoPackage reader/writer — can read AND populate the 2D model
     *          without depending on SurfaceRouter2D or the engine. All
     *          pointers are null when the engine was built without 2D
     *          support, or for detached/test-built contexts; consumers must
     *          runtime-guard on the pointers.
     *
     *          This member is intentionally UNCONDITIONAL (no
     *          OPENSWMM_HAS_2D guard): translation units outside the engine
     *          target (e.g. the geopackage static lib) compile this header
     *          without that define, and a conditional member would give the
     *          struct two layouts in one binary. It is also intentionally
     *          preserved by reset() — it describes wiring, not model data.
     */
    struct TwoDModelIO {
        twoD::MeshData* mesh = nullptr;
        twoD::SolverOptions2D* options = nullptr;
        /// The mesh and options values initialize() changes, as authored.
        const twoD::AuthoredValues2D* authored = nullptr;
        twoD::BoundaryData* boundary = nullptr;
        std::vector<twoD::PendingBoundaryRow>* pending_bc = nullptr;
        std::vector<twoD::PendingEdgeConveyanceRow>* pending_ec = nullptr;
        /// S2/S3: authored [2D_INITIAL_QUALITY] / [2D_BOUNDARY_QUALITY] rows,
        /// retained after initialize() so the InpWriter can round-trip them.
        std::vector<twoD::PendingInitialQualityRow>* pending_iq = nullptr;
        std::vector<twoD::PendingInitialBedQualityRow>* pending_ibq = nullptr;
        std::vector<twoD::PendingBoundaryQualityRow>* pending_bq = nullptr;
        /// Per-cell infiltration (track I, plan §5.5). Owned by
        /// SurfaceRouter2D; the [2D_INFILTRATION*] section handlers populate
        /// its defaults()/overrides()/options() and the InpWriter reads them
        /// back. Null when the engine was built without 2D support.
        twoD::Infil2D* infil = nullptr;
        /// U4 (2026-09-07): the `[GW_*]` subsurface-transport authoring rows.
        /// Owned by SurfaceRouter2D like `infil`; null without 2D support.
        /// Authoring-only until the integrated groundwater kernel lands —
        /// see GwTransportData.hpp.
        twoD::GwTransportData* gw = nullptr;
        /// S7 (2026-09-19): the `[2D_COVERAGES]` / `[2D_LOADINGS]` /
        /// `[2D_CURB_LENGTH]` rows and the cell buildup store. Owned by
        /// SurfaceRouter2D like `gw`; null without 2D support.
        twoD::SurfaceQuality2D* surface_quality = nullptr;
        /// G1: the `[2D_AQUIFER*]` rows, in the user's OWN units. Owned by
        /// SurfaceRouter2D; the section handlers fill it and the InpWriter
        /// echoes it back verbatim. The SI values live only in the kernel's
        /// state — see SubsurfaceSections.hpp's GwUnitFactors note.
        twoD::SubsurfaceConfig* aquifer = nullptr;
        /// The `[2D_AQUIFER_NODE]` node NAMES, parallel to
        /// `aquifer->node_beds`, kept so the writer can round-trip names it
        /// resolved to indices.
        std::vector<std::string>* aquifer_nodes = nullptr;
        /// G-X4: the `[2D_AQUIFER_LINKS]` row names, parallel to
        /// `aquifer->link_rows` — the writer's round-trip key.
        std::vector<std::string>* aquifer_links = nullptr;
        /// G1: the RUNNING kernel state (SI), or null when no `[2D_AQUIFER]`
        /// resolved. Published so the hotstart can carry a water table
        /// across a restart without HotStartManager needing to know about
        /// the 2D module's solver — an aquifer restarted dry has lost the
        /// months of memory that were the reason to model it.
        twoD::SubsurfaceState* aquifer_state = nullptr;
        twoD::SurfaceRouter2D* surface_router = nullptr;
        /// T7.5: the aquifer's transported tuple, for the hotstart block,
        /// the results writer and the `.rpt` quality continuity.
        twoD::SubsurfaceTransportState* aquifer_transport = nullptr;
    } twod_io;

    /**
     * @brief Section rows whose target object had not been parsed yet.
     *
     * @details Sections are dispatched in the order they appear in the file,
     *          so a property section that names an object defined further down
     *          (e.g. an [XSECTIONS] row for a link declared in a later
     *          [ORIFICES]) cannot resolve its name on the first pass. Legacy
     *          SWMM avoids this with an ID pre-pass; here a handler stashes the
     *          unresolved row (section tag, raw line, name's token) and InputReader
     *          re-dispatches it once every section has been read. Rows still
     *          unresolved after that replay name an object that does not exist
     *          and raise ERROR 209, as legacy does.
     *
     *          Parse-time scratch only — empty once reading finishes.
     */
    struct DeferredRow {
        DeferredRow() = default;
        DeferredRow(std::string section_, std::string line_, int token_ = 0)
            : section(std::move(section_)), line(std::move(line_)), token(token_) {}
        std::string section; ///< section tag
        std::string line;    ///< the row as written
        int token = 0;       ///< the row's token whose name was undefined: ERROR 209 names it
        int file_line = 0;   ///< the row's file line, 0 when not known (defer_row)
    };
    std::vector<DeferredRow> deferred_section_rows;

    /**
     * @brief The file line of each [LID_USAGE] row read so far, beside lid_usage, so a row the
     *        replay brings back is put at its place in the file rather than after every other
     *        row. Legacy reads the rows in file order. Parse-time scratch, cleared after the
     *        replay; empty when a row's line is not known.
     */
    std::vector<int> lid_usage_input_lines;

    /**
     * @brief Defer the current row of a section handler's loop to the replay, with its file
     *        line, so an error the replay raises for it is reported at the row.
     * @param section The section tag.
     * @param line The row as the handler received it.
     * @param token The row's token naming the object not defined yet.
     */
    void defer_row(std::string section, std::string line, int token = 0) {
        deferred_section_rows.emplace_back(std::move(section), std::move(line), token);
        deferred_section_rows.back().file_line = input_row_line();
    }

    /**
     * @brief Every [PATTERNS] name the read has met, as legacy's counting pass registers it: a
     *        pattern whose own rows are refused is still defined, so a row naming it is not
     *        ERROR 209 (benchmarks #10). The value is -1 until the pattern's first row (two
     *        items or more) is read. A pattern whose first row was refused is not in
     *        `patterns`; its later rows are still read as continuation rows, as in legacy, and
     *        the value counts their factors (legacy reads 24).
     *
     *          Parse-time scratch, cleared when resolve_cross_references ends.
     */
    std::unordered_map<std::string, int, CiHash, CiEqual> declared_patterns;

    /** @brief Every [HYDROGRAPHS] name the read has met (declared_patterns' rule). */
    std::unordered_set<std::string, CiHash, CiEqual> declared_unit_hyds;

    /** @brief A pattern in `patterns` or one the read declared. */
    bool pattern_declared(const std::string& name) const {
        return patterns.find(name) >= 0 || declared_patterns.count(name) != 0;
    }

    /**
     * @brief Every unknown section header read, as (token as written, 1-based
     *        line number), in file order — legacy's "Unknown section '%s' at
     *        line %ld" warning names both.
     */
    std::vector<std::pair<std::string, long>> unknown_section_headers;

    // =========================================================================
    // Error / warning tracking
    // =========================================================================

    /**
     * @brief Most recent error code (0 = no error).
     * @see Legacy: ErrorCode in globals.h
     */
    int error_code = 0;

    /**
     * @brief Most recent warning code (0 = no warning).
     * @see Legacy: WarningCode in globals.h
     */
    int warning_code = 0;

    /**
     * @brief Human-readable message for the last error/warning.
     */
    std::string error_message;

    /**
     * @brief Accumulated warning messages written to report file.
     * @details Matches legacy behavior where warnings are collected during
     *          validation and written after the title section in the .rpt file.
     *          Format: "WARNING NN: description for ObjectID"
     * @see Legacy: report_writeWarningMsg() in report.c
     */
    std::vector<std::string> warnings;

    /**
     * @brief Accumulated error messages written to report file.
     * @details Matches legacy behavior where errors are collected during
     *          parsing/validation and written to the .rpt file.
     *          Format: "ERROR NNN: description for ObjectID"
     * @see Legacy: report_writeErrorMsg() in report.c
     */
    std::vector<std::string> errors;

    /**
     * @brief Rain-file errors legacy raises only when the run starts (rain_open: a gage's data
     *        file cannot be opened or read, or two gages share a station but not a file).
     * @details The resolver finds them while it loads the gages; SWMMEngine moves them into
     *          errors after validate_project, and only when input and validation raised none, so
     *          a deck with an earlier fault reports what legacy reports (benchmarks issue #6).
     */
    std::vector<std::string> start_errors;

    /**
     * @brief Where an input error was raised: its section and the file line of its row.
     * @details `line` 0 means no row: the error was raised after reading, or the model came
     *          from no file. `exact` is false when the section's handler did not say which row
     *          it was reading; `line` is then the section's first row, which only places the
     *          error in file order (E3.3, benchmarks issue #7). An error raised after reading
     *          names its row by `section` and `object` instead (push_row_error); the open finds
     *          the line only if it fails (InputReader::locate_row_errors).
     */
    struct InputLocation {
        std::string section; ///< section tag, e.g. "JUNCTIONS"
        int line = 0;        ///< 1-based file line of the row, 0 = none
        bool exact = false;  ///< the row is the one the handler was reading
        std::string object;  ///< the row's token `token` when the line is still to be found
        int token = 0;       ///< which token of the row is `object`
        std::string row;     ///< the row as written, for the report (InputReader::read_error_rows)
    };

    /**
     * @brief Location of each error, index-parallel to errors for the errors InputReader
     *        read; errors raised later have none (the vector is shorter).
     */
    std::vector<InputLocation> error_locations;

    /**
     * @brief The read ended as legacy's first pass does: on a duplicate ID or an [OPTIONS]
     *        error, and errors holds only those. SWMMEngine::open reports nothing raised after.
     */
    bool input_first_pass_failed = false;

    /** @brief The file lines [first, last] of one section the reader read. */
    struct InputSectionRange {
        std::string section;
        int first = 0;
        int last = 0;
    };

    /** @brief Every section the text reader read, in file order (empty for other readers). */
    std::vector<InputSectionRange> input_section_ranges;

    /**
     * @brief Push an error raised after reading for the row of [@p section] whose token
     *        @p token is @p object (legacy raises it while it reads that row).
     */
    void push_row_error(std::string msg, std::string section, std::string object, int token = 0) {
        error_locations.resize(errors.size());
        errors.push_back(std::move(msg));
        error_locations.push_back({std::move(section), 0, false, std::move(object), token});
    }

    /**
     * @brief Push an error found after reading, for the row at file line @p line of
     *        [@p section]; 0, a row from no file, leaves it without a line.
     */
    void push_error_at(std::string msg, std::string section, int line) {
        error_locations.resize(errors.size());
        errors.push_back(std::move(msg));
        error_locations.push_back({std::move(section), line, line > 0});
    }

    /** @brief The point of legacy project_validate at which a held validation error is reported. */
    enum class ValidationStage { TABLES, LINKS, NODES };

    /**
     * @brief Errors the resolver finds that legacy raises in project_validate, which runs only
     *        on clean input: validate_project reports them at their stage, and an open with
     *        input errors drops them (E3.3, benchmarks issue #7).
     */
    std::vector<std::pair<ValidationStage, std::string>> validation_errors;

    /**
     * @brief A row error a handler found while a name that one of legacy's earlier checks of the
     *        row reads was still undefined. Sections are read in file order, but legacy's
     *        counting pass knows every name first, so the row's first error depends on names
     *        defined further down (benchmarks #10).
     */
    struct HeldRowError {
        std::string msg;     ///< the error, as the handler formatted it
        std::string section; ///< the row's section tag
        int line = 0;        ///< the row's file line
        /// True when @p msg is the row's error: every name legacy checks before it is defined
        /// (for an ERROR 209, the name it names is not).
        std::function<bool(const SimulationContext&)> names_defined;
    };

    /**
     * @brief Row errors held until the names resolve: resolve_cross_references reports each one
     *        whose names are defined, at its row; otherwise its ERROR 209 for the name is the
     *        row's error, as in legacy.
     */
    std::vector<HeldRowError> held_row_errors;

    /**
     * @brief Hold @p msg for the current row while @p names_defined cannot yet be decided.
     * @param msg The row's error.
     * @param names_defined Evaluated after every section is read.
     */
    void hold_row_error(std::string msg,
                        std::function<bool(const SimulationContext&)> names_defined) {
        held_row_errors.push_back(
            {std::move(msg), input_cursor.section, input_row_line(), std::move(names_defined)});
    }

    /**
     * @brief The current row's error @p msg, which legacy finds only after the names
     *        @p names_defined tests: reported now when they are all defined, held otherwise.
     */
    void row_error_after_names(std::string msg,
                               std::function<bool(const SimulationContext&)> names_defined) {
        if (names_defined(*this))
            errors.push_back(std::move(msg));
        else
            hold_row_error(std::move(msg), std::move(names_defined));
    }

    /** @brief Report the held row errors whose names are defined, at their rows. */
    void report_held_row_errors() {
        for (auto& h : held_row_errors)
            if (h.names_defined(*this)) {
                error_locations.resize(errors.size());
                errors.push_back(std::move(h.msg));
                error_locations.push_back({std::move(h.section), h.line, h.line > 0});
            }
        held_row_errors.clear();
    }

    /**
     * @brief InputReader's row cursor while it dispatches a section: the section, the file
     *        line of each row the handler receives (nullptr outside a dispatch), and the row
     *        the handler is reading (npos until its first input_row call).
     */
    struct InputCursor {
        std::string section;
        const std::vector<int>* lines = nullptr;
        std::size_t row = static_cast<std::size_t>(-1);
    } input_cursor;

    /**
     * @brief Called first in each pass of a section handler's row loop: errors raised since
     *        the last call are stamped with the row read until now, then row @p i is current.
     * @param i Index of the row in the handler's lines.
     */
    void input_row(std::size_t i) {
        stamp_input_errors();
        input_cursor.row = i;
    }

    /** @brief input_row for `for (const auto& line : lines)`: the index is line's offset. */
    template <class Line> void input_row(const std::vector<Line>& lines, const Line& line) {
        input_row(static_cast<std::size_t>(&line - lines.data()));
    }

    /** @brief The file line of the row the handler is reading, 0 when there is none. */
    int input_row_line() const {
        return input_cursor.lines != nullptr && input_cursor.row < input_cursor.lines->size()
                   ? (*input_cursor.lines)[input_cursor.row]
                   : 0;
    }

    /**
     * @brief The file line of each line of each [CONTROLS] block, beside
     *        control_rules.rule_text, for the open's rule check (E3.3, benchmarks issue #7).
     *        Filled by the .inp reader and cleared by the open.
     */
    std::vector<std::vector<int>> control_rule_lines;

    /**
     * @brief Push @p msg, an error legacy writes without a line (report_writeErrorMsg) while it
     *        reads the current row: it keeps the row's place in file order, before the row's
     *        own errors, but the report gives it no line.
     */
    void push_unlined_error(std::string msg) {
        stamp_input_errors();
        error_locations.resize(errors.size());
        errors.push_back(std::move(msg));
        error_locations.push_back({input_cursor.section, input_row_line(), false});
    }

    /** @brief Stamp the errors raised since the last stamp with the cursor's row. */
    void stamp_input_errors() {
        if (input_cursor.lines == nullptr || error_locations.size() >= errors.size())
            return;
        const std::vector<int>& lines = *input_cursor.lines;
        InputLocation loc{input_cursor.section, 0, false};
        if (input_cursor.row < lines.size()) {
            loc.line = lines[input_cursor.row];
            loc.exact = true;
        } else if (!lines.empty()) {
            loc.line = lines.front();
        }
        error_locations.resize(errors.size(), loc);
    }

    /**
     * @brief [2D_NODE_COUPLING] rows: per-node coupling structure type and its
     *        authored parameters (model data, kept with or without a mesh).
     * @details Nodes without a row take their class default
     *          (core/NodeCoupling2D.hpp). Keyed by node index; delete_node
     *          drops and renumbers.
     */
    NodeCoupling2DRows node_coupling_2d;

    /// [2D_RAINFALL] rows: the gage and factor of each mesh region tag, one row per tag
    /// (core/Rainfall2D.hpp). Model data, kept with or without a mesh.
    std::vector<Rainfall2DRow> rainfall_2d;

    /**
     * @brief Per-node flag: 1 if the node is a 2D-coupled junction (a non-outfall
     *        coupling point), else 0. Empty when the 2D module is inactive.
     * @details Populated by SurfaceRouter2D::initialize from the coupling map.
     *          Lets the 1D dynamic-wave solver treat a coupled junction as
     *          pond-capable so its HGL can rise above the crown over the
     *          auto-assigned ponded_area (the 2D-cell footprint), regardless of
     *          the global ALLOW_PONDING option — which only governs ordinary
     *          (uncoupled) junctions. Outfall coupling uses a tailwater head BC
     *          instead, so outfalls are NOT flagged here.
     */
    std::vector<std::uint8_t> coupled_node;

    /**
     * @brief Per-node flag: 1 if the node is the capture (sewer) node of a street inlet, else 0.
     * @details Populated by inlet::InletSolver::init from the inlet usages (legacy
     *          `Node[].inlet == CAPTURE`); empty when the model has no inlets. A capture node
     *          under dynamic wave or finite-volume routing neither surcharges nor floods: its
     *          water returns to the street through the inlet as backflow once its head exceeds
     *          the street's (issue #32, EPA SWMM inlet_improvement dae725b1).
     */
    std::vector<std::uint8_t> inlet_capture_node;

    /**
     * @brief Above-rim pond of each 2D-coupled junction under dynamic wave
     *        (2D_OPTIONS COUPLING_POND_MODE / COUPLING_RIM_BAND).
     * @details Set by SurfaceRouter2D::initialize; EMPTY reproduces the legacy
     *          step onto ponded_area. coupled_pond_area (1D ft²) is the pond
     *          area A_eq — runtime state under TRACKING, which relaxes it each
     *          routing step; coupled_pond_band (ft) is the height above the rim
     *          over which the area ramps in (2d/coupling/PondModel.hpp).
     */
    std::vector<double> coupled_pond_area;
    std::vector<double> coupled_pond_band;

    /**
     * @brief Sealed-lid state of the 2D-coupled nodes with a surcharge depth.
     * @details Set by SurfaceRouter2D::initialize, n_nodes long whenever the model is
     *          2D-coupled. A coupled MANHOLE, GRATE, CURB or OPEN node with SurDepth > 0
     *          starts sealed: it neither ponds nor exchanges with the mesh, and surcharges
     *          like a sealed junction up to rim + SurDepth. When its head reaches that level
     *          the lid blows out (SurfaceRouter2D::updateSealedLids): the head drops to the
     *          rim, the node ponds on its mesh footprint and exchanges at the rim for its
     *          BLOWOUT_DURATION, then the lid is capped again at once and the pond above
     *          the rim moves onto the mesh. coupled_lid_sealed holds a LidState;
     *          coupled_blowout_remaining is the seconds the blown lid stays open (+inf =
     *          never capped again; -1 while capped or for a node without a lid).
     */
    enum LidState : std::uint8_t {
        kLidOpen = 0,   ///< no lid, or a blown lid: ponds and exchanges at the rim
        kLidSealed = 1, ///< the lid holds: no pond, no exchange, surcharges to rim + SurDepth
    };
    std::vector<std::uint8_t> coupled_lid_sealed;
    std::vector<double> coupled_blowout_remaining;
    /// Per node: the pond (1D ft3) a lid capped this routing step took off the node, for the
    /// 2D surface to spread over the node's coupling cells after the step. Set before the step
    /// (SurfaceRouter2D::updateSealedLids, then SWMMEngine::releaseCappedPonds), consumed by
    /// SurfaceRouter2D::advancePostRouting; 0 between steps. A split network process sends it
    /// with each phase request.
    std::vector<double> coupled_lid_release;
    /// Per node: lid blowouts so far, seconds spent blown, and the date of the first blowout
    /// (0 = none).
    std::vector<int> coupled_blowout_count;
    std::vector<double> coupled_time_blown;
    std::vector<double> coupled_first_blowout;
    /// Per node, cumulative over the run (#357): the 1D-to-2D spill (m3) the exchange law asked
    /// for, the share the per-routing-step pond budget withheld (hydraulics reference
    /// eq. 9-30b), the advances where the budget bound and the date of the first (0 = never).
    /// Accumulated by SurfaceRouter2D after each advance from the solver's per-advance ledgers,
    /// carried by the router checkpoint, printed as the Coupled Node Spill Cap Summary.
    std::vector<double> coupled_spill_asked;
    std::vector<double> coupled_spill_withheld;
    std::vector<int> coupled_spill_capped_steps;
    std::vector<double> coupled_spill_first_capped;
    /// Per node, cfs: what a split surface process was told each node receives besides the
    /// exchange (the network's NodeData inflow - outflow - coupling_inflow of its last routing
    /// step), for the spill budget of eq. 9-30b. Empty in a single process, which reads the
    /// three columns themselves.
    std::vector<double> coupled_spill_supply;
    /// The coupled nodes with a sealed lid, ascending, and per node the blowout duration in
    /// seconds (its BLOWOUT_DURATION, else COUPLING_BLOWOUT_DURATION; 0 = never capped again).
    /// Set by SurfaceRouter2D::initialize; a split network process takes them from the
    /// surface's geometry frame, since it advances the lids itself.
    std::vector<int> coupled_lid_nodes;
    std::vector<double> coupled_blowout_duration;

    /**
     * @brief Whether node i may pond above its rim.
     * @details A 2D-coupled node ponds on its mesh footprint whatever ALLOW_PONDING says,
     *          unless its sealed lid holds; any other node ponds
     *          under ALLOW_PONDING. The caller still requires a positive ponded area.
     */
    bool nodeMayPond(std::size_t i) const noexcept {
        if (i < coupled_node.size() && coupled_node[i])
            return !(i < coupled_lid_sealed.size() && coupled_lid_sealed[i] == kLidSealed);
        return options.allow_ponding;
    }

    /// A 2D-coupled node that ponds on its footprint: its lid is open (always, for a node
    /// without a sealed lid).
    bool coupledPondOpen(std::size_t i) const noexcept {
        return i < coupled_node.size() && coupled_node[i] &&
               !(i < coupled_lid_sealed.size() && coupled_lid_sealed[i] == kLidSealed);
    }

    /**
     * @brief Public lid code of node i, as the C API, the report and the 2D results file give it.
     * @return 0 no sealed lid, 1 sealed, 2 blown out.
     */
    int lidStateCode(int i) const noexcept {
        if (!std::binary_search(coupled_lid_nodes.begin(), coupled_lid_nodes.end(), i))
            return 0;
        return coupled_lid_sealed[static_cast<std::size_t>(i)] == kLidSealed ? 1 : 2;
    }

    /**
     * @brief Remaining seconds of the current 1D↔2D coupling delivery window.
     * @details Set by SurfaceRouter2D::fireAdvanceWindow to the length of the
     *          2D advance window whose junction-exchange volumes it just moved
     *          into NodeData::coupling_queue. assembleLateralInflows drains the
     *          queue at the uniform rate queue/remaining, counts this down once
     *          per routing step, and flushes the whole remainder on the step
     *          where remaining ≤ dt — so the 1D node receives exactly the
     *          exchanged volume spread over the window instead of as a
     *          single-step pulse. 0 (the cold-start default, and the steady
     *          state when the 2D advance fires every routing step) reproduces
     *          the legacy one-step delivery exactly.
     */
    double coupling_delivery_remaining = 0.0;

    // =========================================================================
    // Mass balance accumulators (SoA — vectorisable batch updates)
    // =========================================================================

    /**
     * @brief Cumulative mass balance totals for runoff and routing.
     *
     * @details Updated every timestep by the runoff and routing modules.
     *          Stored as contiguous doubles for batch accumulation.
     *          All volumes in ft3, all flows integrated to volumes.
     *
     * @see Legacy: RunoffTotals, RoutingTotals in massbal.c
     */
    // One row per node, booked at the same committed seam as routing totals.
    // Read-only external coupling accounting; never a second withdrawal.
    struct OutfallExports {
        std::vector<double> water_m3, reverse_m3, heat_j, pollutant_amounts;
    } outfall_exports;

    struct MassBalance {
        // Runoff totals
        double runoff_rainfall = 0.0; ///< Total rainfall volume (ft3)
        double runoff_runon = 0.0;    ///< Outfall-routed runon volume (ft3), legacy RUNOFF_RUNON
        double runoff_evap = 0.0;     ///< Total evaporation volume (ft3)
        double runoff_infil = 0.0;    ///< Total infiltration volume (ft3)
        double runoff_runoff = 0.0;   ///< Total surface runoff volume (ft3)
        double runoff_lid_drain =
            0.0; ///< LID drain-to-node outflow (ft3), legacy RUNOFF_DRAINS / VlidDrain
        double runoff_snowremov = 0.0;   ///< Total snow removal volume (ft3)
        double runoff_init_store = 0.0;  ///< Initial surface storage (ft3)
        double runoff_final_store = 0.0; ///< Final surface storage (ft3)
        /// Snow water equivalent PLUS free water held in every pack at the
        /// start of the run (ft3). Legacy `RunoffTotals.initSnowCover`,
        /// summed from `snow_getSnowCover` (`snow.c:587`).
        double runoff_init_snow = 0.0;
        /// The same quantity at the end of the run (ft3). Legacy
        /// `RunoffTotals.finalSnowCover`.
        ///
        /// **These two, and `runoff_snowremov`, were the whole of F8.** The
        /// ledger had no snow terms at all, so on any deck with a
        /// `[SNOWPACKS]` section the starting pack was unaccounted INPUT and
        /// the surviving pack unaccounted OUTPUT, and the printed continuity
        /// percentage was not a meaningful number. Measured on the snow
        /// parity deck: **-8.193 % before, +1.419 % after.**
        double runoff_final_snow = 0.0;

        // RDII generation totals (ft3), distinct from routed RDII and runoff
        // rainfall: sewer service areas need not equal subcatchment areas.
        double rdii_rainfall = 0.0;
        double rdii_produced = 0.0;

        // Routing totals
        double routing_dry_weather = 0.0;
        double routing_wet_weather = 0.0;
        double routing_gw_inflow = 0.0;
        /// G-X4 (2026-09-20): water the two-zone `[2D_AQUIFER]` handed to
        /// conduits running below the water table (ft³, ≥ 0) — a gaining
        /// reach, the inflow term legacy SWMM has no conduit source for.
        /// It is the negative half of `seep_loss_rate`; the positive half
        /// stays `routing_seep_loss`, so the two never net each other out
        /// and a deck can report both in the same run.
        double routing_link_gw_inflow = 0.0;
        double routing_rdii = 0.0;
        double routing_external = 0.0;
        double routing_flooding = 0.0;
        /// C2 (2026-09-07): cumulative water the 1D→2D coupling spill removed
        /// from coupled nodes (ft³). It used to be folded into
        /// `routing_flooding`, which reported a coupling TRANSFER under
        /// "Flooding Loss" — the water did not flood, it went to the 2D
        /// surface, where `MassBalance2D::coupling_1d_to_2d_in` books it
        /// arriving. Both ledgers are individually right; only the 1D report
        /// row was misleading, and a modeller reading it saw flooding they
        /// did not have.
        ///
        /// It remains an OUTFLOW of the 1D system, so `routing_error()`
        /// counts it exactly as before — this change moves a number between
        /// report rows, it does not move water.
        ///
        /// `[2D_OPTIONS] COUPLING_IN_FLOODING YES` restores the old grouping
        /// for run-to-run comparison against previous versions.
        double routing_coupling_out = 0.0;
        double routing_outflow = 0.0;
        double routing_evap_loss = 0.0;
        double routing_seep_loss = 0.0;
        double routing_init_storage = 0.0;
        double routing_final_storage = 0.0;

        /// The eleven routing flow terms above (dry weather, wet weather,
        /// groundwater, conduit GW, RDII, external, flooding, coupling out,
        /// outflow, evaporation, seepage — in that order) for the printed
        /// Flow Routing Continuity block. FV uses accepted-window volumes;
        /// its published rates are already interval means. Other routing
        /// models retain legacy half-step integration of previous/current
        /// rates. The ledger above remains the exact cross-domain authority.
        std::array<double, 11> routing_report{};

        /// Number of time-integrated routing quality terms in `qual_routing_report`.
        static constexpr std::size_t kQualReportTerms = 9;
        /// The nine time-integrated routing quality terms of each pollutant (dry weather, wet
        /// weather, groundwater, RDII, external inflow, outflow, flooding, seepage, reacted;
        /// pollutant-major) for the printed Quality Routing Continuity block, integrated as
        /// `routing_report` is: FV accepted-window totals, otherwise legacy half steps. The
        /// qual_routing_* ledger remains exact.
        std::vector<double> qual_routing_report;
        /// The ledger values `qual_routing_report` was last brought up to (same layout).
        std::vector<double> qual_routing_report_ledger;
        /// The previous routing step's rates of the same terms (same layout): legacy
        /// StepQualTotals as the next step's first massbal_updateRoutingTotals(dt/2) read them.
        std::vector<double> qual_routing_report_rates;

        /// The ledger vectors of the `qual_routing_report` terms, in its order.
        std::array<const std::vector<double>*, kQualReportTerms> qualReportLedger() const {
            return {&qual_routing_dw_in, &qual_routing_wet,   &qual_routing_gw_in,
                    &qual_routing_ii_in, &qual_routing_ex_in, &qual_routing_outflow,
                    &qual_routing_flood, &qual_routing_seep,  &qual_routing_reacted};
        }

        /// Printed value of quality report term `k` for pollutant `p`: the integrated copy plus
        /// any ledger change since it was last brought up to date (the ledger value when the
        /// copy is not sized).
        double qualReportTerm(std::size_t p, std::size_t k) const {
            const std::vector<double>& v = *qualReportLedger()[k];
            const double now = p < v.size() ? v[p] : 0.0;
            const std::size_t i = p * kQualReportTerms + k;
            if (i >= qual_routing_report.size() || i >= qual_routing_report_ledger.size())
                return now;
            return qual_routing_report[i] + (now - qual_routing_report_ledger[i]);
        }

        // User-forced volumes (diagnostic — subset of routing_external)
        double routing_forcing_inflow = 0.0; ///< Cumulative user-forced lateral inflow (ft3)

        // User-forced quality mass (diagnostic — cumulative mass injected via user_conc_mass_flux)
        std::vector<double>
            routing_forcing_qual_inflow; ///< Per-pollutant cumulative user-forced quality mass

        // Groundwater mass balance totals (all in feet — depth per unit area)
        // Matches legacy TGwaterTotals
        double gw_infil = 0.0;         ///< Cumulative infiltration to GW (ft)
        double gw_upper_evap = 0.0;    ///< Cumulative upper zone evaporation (ft)
        double gw_lower_evap = 0.0;    ///< Cumulative lower zone evaporation (ft)
        double gw_lower_perc = 0.0;    ///< Cumulative deep percolation (ft)
        double gw_lateral_flow = 0.0;  ///< Cumulative lateral GW flow (ft)
        double gw_init_storage = 0.0;  ///< Initial GW storage (ft)
        double gw_final_storage = 0.0; ///< Final GW storage (ft)
        /// U3 (track I-b, 2026-09-07): the part of the groundwater's
        /// infiltration input that arrived from the 2D surface
        /// ([2D_OPTIONS] INFIL_DESTINATION SUBCATCH_AQUIFER), ft³ — the same
        /// unit as `gw_infil` (rate × area × dt). Already inside it: the
        /// recharge is added to each subcatchment's infiltration rate before
        /// GWSolver::execute books it, so this is a diagnostic split, not a
        /// second inflow. Booked at delivery, in the same loop as
        /// `mass_balance_2d.infil_to_aquifer` (G1-c item 1), so the two are
        /// the same volumes in two units.
        double gw_infil_2d_recharge = 0.0;

        // Per-step accumulators (reset each step for reporting)
        double step_flooding = 0.0;
        double step_outflow = 0.0;
        double step_dw_inflow = 0.0;
        double step_gw_inflow = 0.0;
        double step_rdii_inflow = 0.0;
        double step_ext_inflow = 0.0;
        /// legacy massbal_getStepFlowError() of the PREVIOUS routing step —
        /// 1 - outflow/inflow of that step's StepFlowTotals, formed at the
        /// end of updateRoutingMassBalance — which isInSteadyState compares
        /// with SysFlowTol at the start of the next step.
        double last_step_flow_error = 0.0;
        /// legacy addExternalInflows (routing.c): a node's NEGATIVE external
        /// flow (a withdrawal) is booked as system OUTFLOW, not as a negative
        /// external inflow; summed here per step, ahead of the outfall and
        /// flooding terms as legacy's StepFlowTotals.outflow is.
        double step_ext_withdrawal = 0.0;
        /// Issue #295: the part of a backwater's conduit fill that a LID node could not pay from
        /// its port this step, ft3. The water came through the conduit from an outfall, so the
        /// routing ledger books it as external inflow from that outfall (the outfall backflow
        /// account); the dynamic wave sets it once per step and updateRoutingMassBalance
        /// consumes it.
        double step_backwater_fill = 0.0;
        /// Issue #304 (S6-17): conduit storage that a stage boundary (a FIXED, TIDAL or TIMESERIES
        /// outfall) added (> 0) or took away (< 0) at each outfall node this step, ft3, by node
        /// index. A node books its end of a conduit through its share of the conduit's surface
        /// area times its depth change; a stage-set outfall never runs that update, so the dynamic
        /// wave fills this once per step with the outfall's share times its end-depth change;
        /// updateRoutingMassBalance folds it into the outfall's system discharge and zeroes it.
        /// Empty until the first dynamic-wave step.
        std::vector<double> step_stage_storage;

        // Quality mass balance (per-pollutant, in mass units)
        std::vector<double> qual_init_buildup;  ///< Initial buildup mass
        std::vector<double> qual_final_buildup; ///< Final buildup mass
        std::vector<double>
            qual_ponded_lost; ///< Ponded mass written off when a surface dried (legacy FINAL_LOAD)
        std::vector<double> qual_surface_buildup; ///< Accumulated buildup during sim
        std::vector<double> qual_wet_deposition;  ///< Wet deposition mass
        std::vector<double> qual_sweeping;        ///< Mass removed by sweeping
        std::vector<double> qual_bmp_removal;     ///< BMP treatment removal
        std::vector<double> qual_infil_loss;      ///< Mass lost to infiltration
        std::vector<double> qual_runoff_load;     ///< Mass load in surface runoff
        std::vector<double> qual_routing_wet;     ///< Wet weather quality inflow to routing
        std::vector<double> qual_routing_outflow; ///< Quality mass leaving at outfalls
        std::vector<double> qual_routing_flood;   ///< Quality mass lost to flooding
        std::vector<double> qual_routing_init;    ///< Initial stored quality mass
        std::vector<double> qual_routing_final;   ///< Final stored quality mass
        std::vector<double> qual_routing_reacted; ///< Quality mass lost to decay
        std::vector<double> qual_routing_ii_in;   ///< RDII quality mass inflow
        std::vector<double> qual_routing_dw_in;   ///< Dry weather quality mass inflow
        std::vector<double> qual_routing_gw_in;   ///< Groundwater quality mass inflow
        std::vector<double> qual_routing_ex_in;   ///< External (interface file) quality mass inflow
        std::vector<double> qual_routing_seep;    ///< Quality mass lost to seepage
        std::vector<double> qual_routing_evap;    ///< Quality mass lost to evaporation
        /// Mass booked to final storage as a link went dry, accumulated over
        /// the run (legacy massbal_addToFinalStorage). Legacy adds the
        /// end-of-run stored mass ON TOP of this running total
        /// (massbal.c:885), so it is kept apart from qual_routing_final,
        /// which SWMMEngine recomputes from state every routing step.
        std::vector<double> qual_routing_final_dry;

        /**
         * @brief Resize and zero all pollutant continuity arrays.
         *
         * Replaces all prior pollutant totals, including initial buildup and runtime forcing loads; scalar
         * totals are unchanged. Allocation failure can interrupt the sequence of independent assignments.
         *
         * @param[in] n_pollutants Nonnegative pollutant count matching the model registry; no negative
         *     guard before conversion to size_t.
         */
        void resize_quality(int n_pollutants) {
            auto np = static_cast<std::size_t>(n_pollutants);
            qual_init_buildup.assign(np, 0.0);
            qual_final_buildup.assign(np, 0.0);
            qual_ponded_lost.assign(np, 0.0);
            qual_surface_buildup.assign(np, 0.0);
            qual_wet_deposition.assign(np, 0.0);
            qual_sweeping.assign(np, 0.0);
            qual_bmp_removal.assign(np, 0.0);
            qual_infil_loss.assign(np, 0.0);
            qual_runoff_load.assign(np, 0.0);
            qual_routing_wet.assign(np, 0.0);
            qual_routing_outflow.assign(np, 0.0);
            qual_routing_flood.assign(np, 0.0);
            qual_routing_init.assign(np, 0.0);
            qual_routing_final.assign(np, 0.0);
            qual_routing_reacted.assign(np, 0.0);
            qual_routing_ii_in.assign(np, 0.0);
            qual_routing_dw_in.assign(np, 0.0);
            qual_routing_gw_in.assign(np, 0.0);
            qual_routing_ex_in.assign(np, 0.0);
            qual_routing_seep.assign(np, 0.0);
            qual_routing_evap.assign(np, 0.0);
            qual_routing_final_dry.assign(np, 0.0);
            routing_forcing_qual_inflow.assign(np, 0.0);
            qual_routing_report.assign(np * kQualReportTerms, 0.0);
            qual_routing_report_ledger.assign(np * kQualReportTerms, 0.0);
            qual_routing_report_rates.assign(np * kQualReportTerms, 0.0);
        }

        /**
         * @brief Reset continuity totals while retaining pollutant array sizes and initial buildup.
         *
         * Restores default scalar values, preserves qual_init_buildup values, and zeroes every other
         * pollutant continuity array. Owned vector storage is moved aside and restored rather than resized;
         * initial buildup is computed once by quality initialization.
         */
        void reset() {
            // Save quality vectors, reset scalars, restore vectors
            auto qi = std::move(qual_init_buildup);
            auto qf = std::move(qual_final_buildup);
            auto qpl = std::move(qual_ponded_lost);
            auto qsb = std::move(qual_surface_buildup);
            auto qwd = std::move(qual_wet_deposition);
            auto qsw = std::move(qual_sweeping);
            auto qbmp = std::move(qual_bmp_removal);
            auto qil = std::move(qual_infil_loss);
            auto qrl = std::move(qual_runoff_load);
            auto qrw = std::move(qual_routing_wet);
            auto qro = std::move(qual_routing_outflow);
            auto qrf = std::move(qual_routing_flood);
            auto qri = std::move(qual_routing_init);
            auto qrfi = std::move(qual_routing_final);
            auto qrr = std::move(qual_routing_reacted);
            auto qrii = std::move(qual_routing_ii_in);
            auto qrdw = std::move(qual_routing_dw_in);
            auto qrgw = std::move(qual_routing_gw_in);
            auto qrex = std::move(qual_routing_ex_in);
            auto qrseep = std::move(qual_routing_seep);
            auto qrevap = std::move(qual_routing_evap);
            auto qrfd = std::move(qual_routing_final_dry);
            auto qrrp = std::move(qual_routing_report);
            auto qrrl = std::move(qual_routing_report_ledger);
            auto qrrr = std::move(qual_routing_report_rates);
            auto qrfqi = std::move(routing_forcing_qual_inflow);
            *this = MassBalance{};
            qual_init_buildup = std::move(qi);
            qual_final_buildup = std::move(qf);
            qual_ponded_lost = std::move(qpl);
            qual_surface_buildup = std::move(qsb);
            qual_wet_deposition = std::move(qwd);
            qual_sweeping = std::move(qsw);
            qual_bmp_removal = std::move(qbmp);
            qual_infil_loss = std::move(qil);
            qual_runoff_load = std::move(qrl);
            qual_routing_wet = std::move(qrw);
            qual_routing_outflow = std::move(qro);
            qual_routing_flood = std::move(qrf);
            qual_routing_init = std::move(qri);
            qual_routing_final = std::move(qrfi);
            qual_routing_reacted = std::move(qrr);
            qual_routing_ii_in = std::move(qrii);
            qual_routing_dw_in = std::move(qrdw);
            qual_routing_gw_in = std::move(qrgw);
            qual_routing_ex_in = std::move(qrex);
            qual_routing_seep = std::move(qrseep);
            qual_routing_evap = std::move(qrevap);
            qual_routing_final_dry = std::move(qrfd);
            qual_routing_report = std::move(qrrp);
            qual_routing_report_ledger = std::move(qrrl);
            qual_routing_report_rates = std::move(qrrr);
            routing_forcing_qual_inflow = std::move(qrfqi);
            // Zero out the quality vectors (except init_buildup which is
            // computed once during initQuality and must survive reset)
            for (auto* v : {&qual_final_buildup,     &qual_ponded_lost,
                            &qual_surface_buildup,   &qual_wet_deposition,
                            &qual_sweeping,          &qual_bmp_removal,
                            &qual_infil_loss,        &qual_runoff_load,
                            &qual_routing_wet,       &qual_routing_outflow,
                            &qual_routing_flood,     &qual_routing_init,
                            &qual_routing_final,     &qual_routing_reacted,
                            &qual_routing_ii_in,     &qual_routing_dw_in,
                            &qual_routing_gw_in,     &qual_routing_ex_in,
                            &qual_routing_seep,      &qual_routing_evap,
                            &qual_routing_final_dry, &routing_forcing_qual_inflow,
                            &qual_routing_report,    &qual_routing_report_ledger}) {
                std::fill(v->begin(), v->end(), 0.0);
            }
            std::fill(qual_routing_report_rates.begin(), qual_routing_report_rates.end(), 0.0);
        }

        /// Runoff continuity error (fraction).
        double runoff_error() const {
            // Snow is a STORE on both sides, and snow ploughed out of the
            // system is a loss — matching legacy massbal.c:685-692. A pack
            // present at the start is water the model was given; a pack still
            // standing at the end is water it still holds.
            double total_in = runoff_rainfall + runoff_runon + runoff_init_store + runoff_init_snow;
            double total_out = runoff_evap + runoff_infil + runoff_runoff + runoff_lid_drain +
                               runoff_final_store + runoff_snowremov + runoff_final_snow;
            return (total_in > 0.0) ? (total_in - total_out) / total_in : 0.0;
        }

        /// Routing continuity error (fraction).
        double routing_error() const {
            double total_in = routing_dry_weather + routing_wet_weather + routing_gw_inflow +
                              routing_link_gw_inflow + // G-X4
                              routing_rdii + routing_external + routing_init_storage;
            double total_out = routing_flooding + routing_coupling_out + routing_outflow +
                               routing_evap_loss + routing_seep_loss + routing_final_storage;
            return (total_in > 0.0) ? (total_in - total_out) / total_in : 0.0;
        }

        /// Routing continuity error (fraction) as the report prints it: from the
        /// printed terms (`routing_report`) with legacy massbal_getFlowError's
        /// rules — a signed term moves to the other side and the error is
        /// relative to the inflow side. EPA SWMM 5.2.4 also prints an imbalance
        /// under 1 ft³ as zero whatever the totals, which hid a 7 % error on a
        /// lab flume (#284); there is no absolute cut-off here.
        /// `routing_error()` remains the exact ledger's residual.
        double routing_report_error() const {
            const auto& rr = routing_report;
            double tin = routing_init_storage + rr[1] + rr[4] + rr[3];
            double tout = routing_final_storage + rr[6] + rr[7] + rr[9] + rr[10];
            if (rr[0] >= 0.0)
                tin += rr[0];
            else
                tout -= rr[0];
            if (rr[2] >= 0.0)
                tin += rr[2];
            else
                tout -= rr[2];
            if (rr[5] >= 0.0)
                tin += rr[5];
            else
                tout -= rr[5];
            if (rr[8] >= 0.0)
                tout += rr[8];
            else
                tin -= rr[8];
            if (std::fabs(tin) > 0.0)
                return 1.0 - tout / tin;
            if (std::fabs(tout) > 0.0)
                return tin / tout - 1.0;
            return 0.0;
        }

        /// Routing continuity error (fraction) of pollutant `p` as the report prints it: from the
        /// printed terms with legacy massbal_getQualError's rules.
        double quality_report_error(std::size_t p) const {
            const auto at = [p](const std::vector<double>& v) { return p < v.size() ? v[p] : 0.0; };
            const auto r = [&](std::size_t k) { return qualReportTerm(p, k); };
            const double tin = r(0) + r(1) + r(2) + r(3) + r(4) + at(qual_routing_init);
            const double tout = r(6) + r(5) + r(8) + r(7) + at(qual_routing_final);
            if (std::fabs(tin - tout) < 0.001)
                return 0.0;
            if (tin > 0.0)
                return 1.0 - tout / tin;
            if (tout > 0.0)
                return tin / tout - 1.0;
            return 0.0;
        }

        /// Groundwater continuity error (fraction). Gap #72.
        double gw_error() const {
            double total_in = gw_infil + gw_init_storage;
            double total_out =
                gw_upper_evap + gw_lower_evap + gw_lower_perc + gw_lateral_flow + gw_final_storage;
            return (total_in > 0.0) ? (total_in - total_out) / total_in : 0.0;
        }
    } mass_balance;

    /**
     * @brief D-NS1 negative-source clamp bookkeeping (subplan §3.1, X6).
     *
     * @details A negative source (mass extraction) is clamped per step to
     *          the mass its element holds; each clamp is counted here, its
     *          shortfall un-booked from the extraction's ledger row (the
     *          ledger carries what was ACTUALLY removed), and the first
     *          clamp warns. Age extraction (age·volume) is counted but not
     *          ledgered — age has no continuity row until A2c.
     */
    struct NegativeSourceStats {
        long clamp_events = 0;       ///< pollutant clamps, all engines
        double shortfall_mass = 0.0; ///< unmet extraction, internal units
        long age_clamp_events = 0;   ///< age-row clamps
        int first_node = -1;         ///< element of the first clamp
        /// First clamp seen — captures `first_node` once. NOT a warning flag:
        /// the per-clamp runtime warning was removed 2026-08-29 because it
        /// fired on every correct extraction deck (a deck extracting 40 % of
        /// its inflow logged 108 clamps while the chain wetted). The
        /// end-of-run summary is the diagnostic.
        bool first_clamp_recorded = false;
        bool api_warned = false; ///< first negative API mass flux
        /**
         * @brief Clear extraction-clamp diagnostics for a new run.
         *
         * Restores zero counts/mass, first_node=-1 and both first-event flags=false.
         */
        void reset() { *this = NegativeSourceStats{}; }
    } negsrc;

    /**
     * @brief System mass-balance totals for the optional 2D surface domain.
     *
     * @details Accumulated each executed 2D step by SurfaceRouter2D. Unlike
     *          the 1D MassBalance (ft³ for US flow units), all volumes here are
     *          in the 2D solver's SI internal units (m³). This is a SEPARATE
     *          balance from the 1D routing balance: the coupling terms are
     *          inflows/outflows of the 2D domain, signed oppositely to the 1D
     *          routing_external/routing_flooding terms.
     */
    // Per-incident-link surface donation limit (ft³/s), indexed by node.
    // Empty for ordinary models; infinity for nodes without a surface outfall.
    std::vector<double> surface_outfall_link_limit;

    /// Review D2 / gaining conduits (2026-10-15): quality for water that has
    /// ALREADY reached a node hydraulically outside the lateral-inflow
    /// assembly — mesh water entering through a surface outfall, aquifer
    /// water a conduit gained (delivered to its end nodes as `inflow`). The
    /// next quality step adds the volume to the node's mixing volume and the
    /// mass to its loads (QualitySolver::addQualityOnlyInflows), then clears
    /// it. 1D units: ft³, concentration × ft³, age·ft³ (hours), °C·ft³.
    struct QualityOnlyInflow {
        std::vector<double> vol, mass, msx, age_vol, temp_vol;
        bool any = false;
        /**
         * @brief Ensure node and flattened species accumulator dimensions.
         *
         * Only arrays with a changed shape are zero-initialized; matching shapes retain accumulated values
         * and any is unchanged. Node volume is ft3, mass concentration*ft3, age hours*ft3 and heat
         * degC*ft3. Caller ensures products fit size_t and age_vol/temp_vol remain aligned whenever vol
         * already has the requested length. Allocation failures can leave a partially resized object.
         *
         * @param[in] nn Node count; negative counts are treated as zero.
         * @param[in] np Pollutants per node; negative counts are treated as zero.
         * @param[in] ns MSX species per node; negative counts are treated as zero.
         */
        void ensure(int nn, int np, int ns) {
            const auto un = static_cast<std::size_t>(nn > 0 ? nn : 0);
            if (vol.size() != un) {
                vol.assign(un, 0.0);
                age_vol.assign(un, 0.0);
                temp_vol.assign(un, 0.0);
            }
            if (mass.size() != un * static_cast<std::size_t>(np > 0 ? np : 0))
                mass.assign(un * static_cast<std::size_t>(np > 0 ? np : 0), 0.0);
            if (msx.size() != un * static_cast<std::size_t>(ns > 0 ? ns : 0))
                msx.assign(un * static_cast<std::size_t>(ns > 0 ? ns : 0), 0.0);
        }
        /**
         * @brief Zero accumulated inflow and clear the pending-data flag.
         *
         * Preserves all vector sizes/capacities; no hydraulic or mass-balance ledger is modified.
         */
        void clear() {
            for (auto* v : {&vol, &mass, &msx, &age_vol, &temp_vol})
                std::fill(v->begin(), v->end(), 0.0);
            any = false;
        }
    };
    QualityOnlyInflow surface_outfall_quality; ///< D2: booked as external inflow
    QualityOnlyInflow link_gain_quality;       ///< gaining conduits: groundwater inflow

    bool runtime_coupling_used = false; ///< Runtime prescriptions require a future restart format.
    struct MassBalance2D {
        double init_storage = 0.0;                    ///< Initial surface storage (m³)
        double final_storage = 0.0;                   ///< Latest surface storage (m³)
        double external_in = 0.0, external_out = 0.0; ///< Runtime external source volumes (m³)
        double rainfall_in = 0.0;                     ///< Cumulative rainfall volume (m³)
        double coupling_1d_to_2d_in = 0.0;            ///< Cumulative 1D→2D spill into 2D (m³)
        double coupling_2d_to_1d_out = 0.0;           ///< Cumulative 2D→1D drainage out (m³)
        double outfall_in = 0.0;   ///< Cumulative 1D outfall discharge into 2D (m³)
        double outfall_out = 0.0;  ///< Cumulative 2D→pipe withdrawal at submerged outfalls (m³)
        double boundary_in = 0.0;  ///< Cumulative boundary inflow (m³)
        double boundary_out = 0.0; ///< Cumulative boundary outflow (m³)
        double evap_out = 0.0;     ///< Cumulative evaporation loss (m³)
        /// Cumulative 2D per-cell infiltration loss (m³). Track I, plan §5.5.4.
        /// Destination is LOST in this release (D-I4), so this is a true exit
        /// from the modelled system and enters the continuity balance as a loss
        /// term alongside evap_out.
        double infil_out = 0.0;
        /// U3 (track I-b, 2026-09-07): the part of `infil_out` routed into a
        /// legacy subcatchment aquifer ([2D_OPTIONS] INFIL_DESTINATION
        /// SUBCATCH_AQUIFER), m³. It is a TRANSFER, not an exit: the same
        /// volume enters the 1D groundwater ledger as recharge, so a
        /// whole-model balance nets it out. `infil_out` still carries it,
        /// so the 2D-only continuity check is unchanged.
        double infil_to_aquifer = 0.0;
        /// G1-c item 1 (2026-09-19): the SUBCATCH_AQUIFER share the marcher
        /// has applied but the runoff step has not yet delivered to the
        /// aquifer (m³) — the volume between one runoff drain and the next,
        /// non-zero at the end of a run. `infil_to_aquifer` is booked at
        /// delivery, so `infil_to_aquifer + infil_aquifer_pending` is the
        /// aquifer-bound share of `infil_out` at any instant.
        double infil_aquifer_pending = 0.0;
        /// G1 (2026-09-07): cumulative water the two-zone `[2D_AQUIFER]`
        /// returned to the surface — Dunne saturation excess and top-layer
        /// rejection — m³. An INFLOW to the surface domain, and the mirror of
        /// the `infil_out` share the aquifer received. Without it the returned
        /// water reads as storage created from nothing and the 2D continuity
        /// error grows by exactly the volume that came back up. Zero unless a
        /// `[2D_AQUIFER]` resolved.
        double aquifer_in = 0.0;
        bool active = false; ///< True if the 2D module ran

        // Cumulative marcher statistics (published by SurfaceRouter2D at
        // finalize from ISurfaceSolver::run_stats). Printed as the "2D Solver
        // Statistics" report block. -1 = not populated.
        long solver_nsteps = -1;    ///< internal (marcher) substeps
        long solver_nrhs = 0;       ///< face-kernel evaluations
        double solver_avg_h = 0.0;  ///< mean accepted internal step (s)
        double solver_last_h = 0.0; ///< last accepted internal step (s)

        // Marcher telemetry (guarded by n_tiers > 0 / non-negative fractions).
        double solver_active_min = -1.0;  ///< min active-cell fraction
        double solver_active_mean = -1.0; ///< mean active-cell fraction
        double solver_active_max = -1.0;  ///< max active-cell fraction
        long solver_tier_cells[8] = {0};  ///< cumulative cells per LTS tier
        int solver_n_tiers = 0;           ///< populated tier count

        // Eddy-viscosity mixing (TURBULENCE_MODEL); -1 = the run does not mix.
        long solver_mixing_substeps = -1; ///< accepted mixing sub-steps
        long solver_mixing_retries = -1;  ///< mixing sub-steps halved and tried again

        // AMR DYNAMIC (plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md §6, A3'); -1 = AMR OFF.
        long amr_adapts = -1;         ///< adapts that changed the run mesh
        long amr_families_joined = 0; ///< families coarsened over the run
        long amr_families_split = 0;  ///< coarse leaves refined over the run
        long amr_refused = 0;         ///< marked families the closure refused
        int amr_cells_min = 0;        ///< fewest run cells seen
        int amr_cells_max = 0;        ///< most run cells seen (the authored count)

        /// 2D surface continuity error (fraction).
        double error() const {
            double total_in = rainfall_in + coupling_1d_to_2d_in + outfall_in + boundary_in +
                              aquifer_in + init_storage + external_in;
            double total_out = coupling_2d_to_1d_out + outfall_out + boundary_out + evap_out +
                               infil_out + final_storage + external_out;
            return (total_in > 0.0) ? (total_in - total_out) / total_in : 0.0;
        }
    } mass_balance_2d;

    // =========================================================================
    // Routing time-step statistics
    // =========================================================================

    /// Top-N element statistic entry (matching legacy TMaxStats).
    struct MaxStats {
        int obj_type = -1;  ///< 0 = NODE, 1 = LINK, 2 = pressure-step-limited NODE
        int index = -1;     ///< element index (-1 = unused slot)
        double value = 0.0; ///< statistic value (percentage or index)
    };

    static constexpr int MAX_STATS = 5;

    /// Top-5 CFL time-step critical elements.
    MaxStats max_courant_crit[MAX_STATS] = {};
    /// Top-5 links with highest flow instability index.
    MaxStats max_flow_turns[MAX_STATS] = {};
    /// Top-5 nodes with highest non-convergence frequency.
    MaxStats max_non_converged[MAX_STATS] = {};
    /// Top-5 nodes with highest continuity errors.
    MaxStats max_mass_bal_errs[MAX_STATS] = {};

    /// The ranked accuracy lists the report prints (#41): every element whose statistic exceeds
    /// the magnitude SWMM 5's slots started at (1 for time-step criticality and flow turns, 0 for
    /// nonconvergence), largest first and earlier elements first on a tie (SWMM 5's insertion
    /// order), cut to options.rpt_stats_count (0 = ALL). The first five equal the fixed arrays
    /// above, which the checkpoint keeps. Filled by finalize_max_stats(); not checkpointed.
    std::vector<MaxStats> courant_crit_list;
    std::vector<MaxStats> flow_turns_list;
    std::vector<MaxStats> non_converged_list;

    struct RoutingStepStats {
        double min_step = 1.0e30; ///< Minimum routing time step used (sec)
        double max_step = 0.0;    ///< Maximum routing time step used (sec)
        double sum_step = 0.0;    ///< Sum of all routing time steps (sec)
        long n_steps = 0;         ///< Total number of routing steps
        double steady_pct = 0.0;  ///< Percent of time in steady state
        double steady_time = 0.0; ///< Time skipped as steady state (sec)
        long report_steps = 0;    ///< Flow-stat steps after report start (legacy ReportStepCount)
        double report_time = 0.0; ///< Their total time, sec (legacy RoutingTimeSpan)
        double max_outfall_flow =
            0.0; ///< Peak of the summed outfall inflow, cfs (legacy MaxOutfallFlow)

        /// Number of time step histogram bins (matching legacy TIMELEVELS=5).
        static constexpr int N_TIME_BINS = 5;
        long step_counts[N_TIME_BINS + 1] = {};      ///< Histogram bin counts
        double step_intervals[N_TIME_BINS + 1] = {}; ///< Histogram bin edges

        /// Non-convergence and iteration tracking
        long n_non_converged = 0;    ///< Steps that didn't converge
        double sum_iterations = 0.0; ///< Sum of iterations for averaging
        double max_courant = 0.0;    ///< Maximum Courant number observed

        /**
         * @brief Accumulate a step into minimum, maximum, sum and count.
         *
         * Does not update steady time, histogram bins or iteration statistics.
         *
         * @param[in] dt Routing duration in seconds; caller supplies a finite nonnegative value.
         */
        void update(double dt) {
            min_step = std::min(min_step, dt);
            max_step = std::max(max_step, dt);
            sum_step += dt;
            ++n_steps;
        }

        /**
         * @brief Record a step using legacy steady-state and first-step rules.
         *
         * For later nonsteady steps, increments the first bin whose lower edge is <=dt. Values below every
         * lower edge enter no bin. Caller initializes descending histogram edges and separately records
         * iterations.
         *
         * @param[in] dt Finite nonnegative step duration in seconds.
         * @param[in] steady True adds only steady_time and returns without counting a routed step.
         * @param[in] first_step True excludes this nonsteady step from the minimum and histogram, while
         *     still updating maximum/sum/count.
         */
        void record_step(double dt, bool steady, bool first_step) {
            if (steady) {
                steady_time += dt;
                return;
            }
            if (!first_step) {
                min_step = std::min(min_step, dt);
                for (int i = 0; i < N_TIME_BINS; ++i)
                    if (dt >= step_intervals[i + 1]) {
                        step_counts[i]++;
                        break;
                    }
            }
            max_step = std::max(max_step, dt);
            sum_step += dt;
            ++n_steps;
        }

        /**
         * @brief Accumulate routing iterations and non-convergence events.
         *
         * Does not increment n_steps; caller keeps iteration and step populations consistent.
         *
         * @param[in] iters Iteration count for one counted routing step; caller supplies a nonnegative
         *     count.
         * @param[in] converged False increments n_non_converged.
         */
        void update_iterations(int iters, bool converged) {
            sum_iterations += iters;
            if (!converged)
                ++n_non_converged;
        }

        /**
         * @brief Set descending logarithmic time-step histogram edges.
         *
         * Sets N_TIME_BINS+1 edges with exact first/last endpoints. Preserves existing counts; typically
         * called before recording steps.
         *
         * @param[in] route_step Upper step in seconds; <=0 leaves edges unchanged. For active setup supply
         *     finite positive input.
         * @param[in] min_route_step Lower step in seconds; <=0 uses route_step. Caller ensures finite input
         *     and lower<=upper.
         */
        void init_histogram(double route_step, double min_route_step) {
            if (route_step <= 0.0)
                return;
            if (min_route_step <= 0.0)
                min_route_step = route_step;
            double log_hi = std::log10(route_step);
            double log_lo = std::log10(min_route_step);
            double delta = (log_hi - log_lo) / static_cast<double>(N_TIME_BINS);
            step_intervals[0] = route_step;
            for (int i = 1; i <= N_TIME_BINS; ++i)
                step_intervals[i] = std::pow(10.0, log_hi - i * delta);
            step_intervals[N_TIME_BINS] = min_route_step;
        }

        /**
         * @brief Derive histogram edges from recorded extrema.
         *
         * Does nothing for zero steps or nonpositive maximum. An absent/nonpositive minimum falls back to
         * the maximum. Changes edges only; existing counts are neither reset nor redistributed.
         */
        void build_histogram() {
            if (n_steps == 0 || max_step <= 0.0)
                return;
            double hi = max_step;
            double lo = (min_step < 1.0e30) ? min_step : 0.0;
            if (lo <= 0.0)
                lo = hi;
            init_histogram(hi, lo);
        }

        /**
         * @brief Count one duration in the current histogram.
         *
         * Uses the first lower edge <=dt, otherwise increments the final active bin. Unlike record_step(),
         * below-minimum values still count. Does not change time/step totals or use the extra sentinel
         * count slot.
         *
         * @param[in] dt Step duration in seconds; caller initializes finite descending edges first.
         */
        void record_step_bin(double dt) {
            for (int i = 0; i < N_TIME_BINS; ++i) {
                if (dt >= step_intervals[i + 1]) {
                    step_counts[i]++;
                    return;
                }
            }
            step_counts[N_TIME_BINS - 1]++;
        }

        /**
         * @brief Compute the mean duration of counted routing steps.
         * @return sum_step/n_steps in seconds, or zero when n_steps<=0.
         */
        double avg_step() const {
            return (n_steps > 0) ? sum_step / static_cast<double>(n_steps) : 0.0;
        }

        /**
         * @brief Compute non-converged steps as a percentage of counted steps.
         *
         * No clamping: caller must maintain counters from the same step population.
         * @return 100*n_non_converged/n_steps, or zero when n_steps<=0.
         */
        double pct_non_converged() const {
            return (n_steps > 0)
                       ? 100.0 * static_cast<double>(n_non_converged) / static_cast<double>(n_steps)
                       : 0.0;
        }

        /**
         * @brief Compute mean routing iterations per counted step.
         *
         * Caller must pair iteration accumulation with the counted-step population.
         * @return sum_iterations/n_steps, or zero when n_steps<=0.
         */
        double computed_avg_iterations() const {
            return (n_steps > 0) ? sum_iterations / static_cast<double>(n_steps) : 0.0;
        }

        // ---------------------------------------------------------------
        // FV 1D solver statistics (published by SWMMEngine::end() from
        // INetworkSolver::run_stats, printed as the "FV Solver Statistics"
        // report block). The 1D counterpart of mass_balance_2d.solver_*.
        //
        // -1 = not populated: the run was not FLOW_ROUTING FV, or a backend
        // that carries no counters was selected. The report block is skipped
        // on the sentinel rather than printing a row of zeros, which would
        // read as "the solver did nothing" instead of "nobody counted".
        // ---------------------------------------------------------------
        // Slot-storage share (FV slot program R0). Peak instantaneous
        // system share slot/stored and the time that share exceeded 1 %;
        // the run-level integrated share is Σ links.stat_slot_vol_dt /
        // Σ links.stat_vol_dt, summed at report time. 0 under DW.
        double slot_peak_share = 0.0;
        double slot_time_above_s = 0.0;

        std::string fv_backend;       ///< what ran the substeps, e.g. "cuda (RTX 2000 Ada)"
        long fv_nsteps = -1;          ///< explicit substeps over the run
        long fv_nflux = 0;            ///< face flux evaluations
        double fv_avg_h = 0.0;        ///< mean substep (s)
        double fv_last_h = 0.0;       ///< last substep (s)
        double fv_min_h = 0.0;        ///< smallest substep taken (s)
        double fv_active_min = -1.0;  ///< min active-face fraction
        double fv_active_mean = -1.0; ///< mean active-face fraction
        double fv_active_max = -1.0;  ///< max active-face fraction
        long fv_tier_cells[8] = {0};  ///< rebuild-sampled cells per LTS tier
        int fv_n_tiers = 0;           ///< populated tier count

        // dt-argmin attribution (slot program R0): who owned the binding
        // CFL element, counted per census / re-tier.
        long fv_dt_argmin_pressurized = 0;
        long fv_dt_argmin_band = 0;
        long fv_dt_argmin_free = 0;
        long fv_dt_argmin_node = 0;

        // LTS macro cycles that ran / were rejected. Distinguishes "tiering
        // never engaged" from "tiering did not help" (the tier histogram
        // alone cannot).
        long fv_macro_cycles = 0;
        long fv_macro_rejected = 0;

        /// Source of the per-conduit time step summary ([REPORT] LINK_STEPS),
        /// set at init: 0 = not collected / unsupported routing method,
        /// 1 = DW (CFL-allowable step), 2 = FV (local step taken).
        int lstep_mode = 0;
    } routing_stats;

    // =========================================================================
    // Virtual-junction diagnostics (refactored engine only)
    // =========================================================================

    /**
     * @brief Per-virtual-junction momentum-residual accumulators.
     *
     * @details Populated by DWSolver after each converged routing step; the
     *          residual is the discrete momentum-flux imbalance across the
     *          pair interface (see VIRTUAL_JUNCTION_IMPLEMENTATION_PLAN.md
     *          §3.2). Reported in the .rpt Virtual Junction Summary.
     */
    struct VJDiag {
        std::vector<int> node_idx;      ///< virtual junction node index
        std::vector<int> up_link;       ///< upstream conduit (through orientation, -1 sag/peak)
        std::vector<int> dn_link;       ///< downstream conduit (-1 sag/peak)
        std::vector<double> resid_max;  ///< max |R_j| over the run (cfs·ft/s)
        std::vector<double> resid_sum;  ///< Σ|R_j| for mean reporting
        std::vector<long long> resid_n; ///< number of accumulated steps
        /**
         * @brief Erase all virtual-junction diagnostic rows.
         *
         * Retains vector capacities and invalidates element references; does not change network flags or
         * solver state.
         */
        void clear() {
            node_idx.clear();
            up_link.clear();
            dn_link.clear();
            resid_max.clear();
            resid_sum.clear();
            resid_n.clear();
        }
    } vj_diag;

    // =========================================================================
    // Street inlet performance diagnostics
    // =========================================================================

    /**
     * @brief Per-inlet-usage performance block for the .rpt street tables.
     *
     * @details Row i corresponds to `inlet_usages` row i. Populated by
     *          `inlet::InletSolver::gatherStats()` before the summary is
     *          written; these are the legacy `TInletStats` counters
     *          (inlet.c:78-87) that the Street Flow Summary reports and that
     *          `InletUsageStore` (a persistent .inp store) deliberately does
     *          not carry.
     */
    struct InletDiag {
        std::vector<int> host_node;  ///< inlet-junction node (−1 = conduit host)
        std::vector<int> up_link;    ///< approach conduit (−1 = none)
        std::vector<uint8_t> is_sag; ///< resolved placement: 1 = ON_SAG
        std::vector<int> num_inlets;
        std::vector<int> flow_periods;         ///< # periods with approach flow
        std::vector<int> capture_periods;      ///< # periods with captured flow
        std::vector<int> backflow_periods;     ///< # periods with backflow
        std::vector<double> peak_flow;         ///< peak approach flow (cfs)
        std::vector<double> peak_flow_capture; ///< capture efficiency at peak flow (%)
        std::vector<double> avg_flow_capture;  ///< Σ capture efficiency over capture periods
        std::vector<double> bypass_freq;       ///< # capture periods that also bypassed

        /**
         * @brief Count inlet diagnostic rows from the host-node column.
         * @return host_node.size() converted to int; other columns are not checked.
         */
        int count() const { return static_cast<int>(host_node.size()); }

        /**
         * @brief Replace all inlet diagnostic columns with default rows.
         *
         * Sets host/upstream indices to -1, inlet count to one, placement/counters/statistics to zero. Does
         * not preserve old data or resolve topology; allocation can fail between column assignments.
         *
         * @param[in] n Nonnegative inlet-usage count; no guard before conversion to size_t.
         */
        void resize(int n) {
            auto un = static_cast<std::size_t>(n);
            host_node.assign(un, -1);
            up_link.assign(un, -1);
            is_sag.assign(un, static_cast<uint8_t>(0));
            num_inlets.assign(un, 1);
            flow_periods.assign(un, 0);
            capture_periods.assign(un, 0);
            backflow_periods.assign(un, 0);
            peak_flow.assign(un, 0.0);
            peak_flow_capture.assign(un, 0.0);
            avg_flow_capture.assign(un, 0.0);
            bypass_freq.assign(un, 0.0);
        }

        /**
         * @brief Erase every inlet diagnostic column.
         *
         * Retains vector capacities and invalidates row references; inlet-usage definitions remain
         * unchanged.
         */
        void clear() {
            host_node.clear();
            up_link.clear();
            is_sag.clear();
            num_inlets.clear();
            flow_periods.clear();
            capture_periods.clear();
            backflow_periods.clear();
            peak_flow.clear();
            peak_flow_capture.clear();
            avg_flow_capture.clear();
            bypass_freq.clear();
        }
    } inlet_diag;

    // =========================================================================
    // Control action log — Gap #67
    // Populated by ControlEngine::applyPendingActions() when rpt_controls is on.
    // =========================================================================

    /// One entry per control rule action that changed a link setting. POD:
    /// the rule NAME is interned in control_rule_names (index rule_idx), so a
    /// deck that toggles a pump every routing step does not heap-allocate a
    /// string per action — this log is only drained at report time.
    struct ControlLogEntry {
        int link_idx;       ///< Index of the link whose setting changed
        int rule_idx;       ///< Index into control_rule_names; -1 = unknown ("Rule?")
        double new_setting; ///< The new target setting value (0-1)
        double date;        ///< OADate when the change occurred
    };

    /// Chronological log of the control actions taken during the simulation,
    /// capped at kMaxControlLog entries (see logControlAction).
    std::vector<ControlLogEntry> control_log;
    /// Rule names by rule index, interned by ControlEngine as actions are logged.
    std::vector<std::string> control_rule_names;
    /// Actions NOT logged because the cap was reached; the report says so once.
    std::size_t control_log_dropped = 0;
    static constexpr std::size_t kMaxControlLog = 1'000'000;

    /**
     * @brief Append a control action or count it as dropped at the log cap.
     *
     * At one million stored entries, only increments control_log_dropped. Otherwise push_back may
     * allocate and throw. Does not write reports or alter the referenced link setting.
     *
     * @param[in] e Entry copied into owned storage. Caller supplies valid link/rule indices, target
     *     setting and OADate; this helper does not validate them.
     */
    void logControlAction(const ControlLogEntry& e) {
        if (control_log.size() >= kMaxControlLog) {
            ++control_log_dropped;
            return;
        }
        control_log.push_back(e);
    }

    // =========================================================================
    // Input file path (for model write / hot start)
    // =========================================================================

    /**
     * @brief Path to the input .inp file (empty if not opened from a file).
     * @see Legacy: InpFile in globals.h
     */
    std::string inp_file_path;

    /**
     * @brief Folder holding the input-file copies a model container restored on open
     *        (external_inputs::restore); empty for a model read from an .inp file.
     * @details The .inp writer copies the files in it beside a new .inp, so the .inp does not
     *          depend on the container.
     */
    std::string container_inputs_dir;

    /**
     * @brief Temporary folder a container's files were unpacked into because the folder beside
     *        it cannot be written (container_folder::unpackInto); null otherwise.
     * @details Copies of the context share it; the folder is removed with the last of them.
     */
    std::shared_ptr<const std::filesystem::path> container_temp_dir;

    /**
     * @brief Identifier of this execution, set by SWMMEngine::open() (see newRunId()).
     *
     * Result, report and restart writers key what they store by it, so two runs into one file
     * never share rows. Empty for a context that was not opened by an engine.
     */
    std::string run_id;

    /// Who starts this execution (swmm_engine_set_run_actor); an empty author names no one.
    struct RunActor {
        std::string author;        ///< Person responsible for the run.
        std::string agent_session; ///< Script or AI agent session acting for them.
        std::string app;           ///< Client that started the run.
    } run_actor;

    /// What drives this execution (swmm_engine_set_run_controller); an empty name names nothing.
    struct RunController {
        std::string name;    ///< The controller's name.
        std::string version; ///< Its version.
        std::string digest;  ///< Its code digest, e.g. a Git commit or a file's SHA-256.
        std::string uri;     ///< Where it is found; may be empty.
    } run_controller;

    /// Receives what controls do during a run: attached by the plugin host to an output writer
    /// that keeps it with the run, for that run only; null otherwise, and then nothing is recorded.
    ControlRecordSink* control_sink = nullptr;
    /// Target setting last handed to control_sink, per link; NaN for none. Sized on first use.
    std::vector<double> control_kept;

    /**
     * @brief Hand a change of a link's target setting to control_sink, when one is attached.
     *
     * A modulated rule action (curve, time series, PID) is kept only when the model asks
     * (RECORD_MODULATED_CONTROLS) and only when it moved more than MODULATED_CONTROL_TOLERANCE
     * from the target setting last kept for the link.
     *
     * @param[in] record The change; its elapsed time is set here from its date.
     * @param[in] modulated True for a curve, time-series or PID rule action.
     */
    void recordTargetSetting(ControlActionRecord record, bool modulated) {
        if (!control_sink || record.link < 0 || record.link >= n_links())
            return;
        if (control_kept.size() != static_cast<std::size_t>(n_links()))
            control_kept.assign(static_cast<std::size_t>(n_links()),
                                std::numeric_limits<double>::quiet_NaN());
        double& kept = control_kept[static_cast<std::size_t>(record.link)];
        if (modulated && (!options.record_modulated_controls ||
                          (!std::isnan(kept) &&
                           std::fabs(record.after - kept) <= options.modulated_control_tolerance)))
            return;
        kept = record.after;
        recordControlAction(std::move(record));
    }

    /// A change of link @p link made through the API now: @p kind as ControlActionRecord::kind.
    ControlActionRecord apiChange(int link, const char* kind, double before, double after) const {
        ControlActionRecord record;
        record.date = current_date;
        record.link = link;
        record.source = "api";
        record.kind = kind;
        record.before = before;
        record.after = after;
        return record;
    }

    /// Hand any other change of a link (its actual setting, its open status) to control_sink.
    void recordControlAction(ControlActionRecord record) {
        if (!control_sink)
            return;
        record.elapsed = elapsedSecondsAt(record.date);
        control_sink->controlAction(std::move(record));
    }

    /// Seconds from the start date to @p date, to the millisecond the run's clock keeps.
    double elapsedSecondsAt(double date) const {
        return std::round((date - options.start_date) * constants::MSEC_PER_DAY) / 1000.0;
    }

    /// Hand a change of the rules made after the run started to control_sink.
    void recordRunEvent(std::string call, std::string rule, std::string before, std::string after) {
        if (!control_sink)
            return;
        RunEventRecord event;
        event.date = current_date;
        event.elapsed = elapsedSecondsAt(current_date);
        event.call = std::move(call);
        event.rule = std::move(rule);
        event.before = std::move(before);
        event.after = std::move(after);
        control_sink->runEvent(std::move(event));
    }

    // =========================================================================
    // Context-level operations
    // =========================================================================

    /**
     * @brief Insert a candidate into a fixed top-five array by absolute magnitude.
     *
     * Strict greater-than comparison keeps existing ties first; drops the final displaced candidate.
     * NaN magnitudes do not insert. No allocation or model access.
     *
     * @param[in,out] arr Non-null array of at least MAX_STATS entries already ordered by descending
     *     absolute value.
     * @param[in] obj_type Object category carried unchanged into an inserted entry (normally 0 node or
     *     1 link).
     * @param[in] idx Object index carried unchanged; no model-range validation.
     * @param[in] value Candidate statistic in the same units as existing values.
     */
    static void updateMaxStats(MaxStats arr[], int obj_type, int idx, double value) {
        MaxStats candidate;
        candidate.obj_type = obj_type;
        candidate.index = idx;
        candidate.value = value;
        for (int k = 0; k < MAX_STATS; ++k) {
            if (std::fabs(candidate.value) > std::fabs(arr[k].value)) {
                MaxStats tmp = arr[k];
                arr[k] = candidate;
                candidate = tmp;
            }
        }
    }

    /**
     * @brief Compute top-5 arrays for CFL-critical, flow turns, and non-convergence.
     * @details Called once at end of simulation before reporting (matching legacy
     *          stats_findMaxStats in stats.c).
     */
    void finalize_max_stats() {
        // legacy stats_findMaxStats (stats.c): the slots start at -1.0 (time-
        // step critical, flow turns) or 0.0 (non-convergence), so a value
        // must exceed that magnitude to enter.
        for (int k = 0; k < MAX_STATS; ++k) {
            max_courant_crit[k] = MaxStats{0, -1, -1.0};
            max_flow_turns[k] = MaxStats{1, -1, -1.0};
            max_non_converged[k] = MaxStats{0, -1, 0.0};
        }
        courant_crit_list.clear();
        flow_turns_list.clear();
        non_converged_list.clear();

        // Flow instability over the steps after the report start.
        if (routing_stats.report_steps > 2) {
            for (int j = 0; j < n_links(); ++j) {
                const double x = flow_instability_index(j);
                updateMaxStats(max_flow_turns, 1, j, x);
                addRanked(flow_turns_list, 1, j, x, 1.0);
            }
        }
        finishRanked(flow_turns_list);

        // The rest are over all routed (non-steady) steps.
        const long step_count = routing_stats.n_steps;
        const bool dw = options.routing_model == RoutingModel::DYNWAVE;
        if (dw) {
            for (int j = 0; j < n_nodes(); ++j) {
                const double x = static_cast<double>(
                                     nodes.stat_non_converged_count[static_cast<std::size_t>(j)]) /
                                 static_cast<double>(step_count);
                updateMaxStats(max_non_converged, 0, j, x);
                addRanked(non_converged_list, 0, j, x, 0.0);
            }
        }
        finishRanked(non_converged_list);
        if (!dw || options.variable_step == 0.0 || step_count == 0)
            return;
        const double inv_steps = 100.0 / static_cast<double>(step_count);
        for (int j = 0; j < n_nodes(); ++j) {
            const auto u = static_cast<std::size_t>(j);
            const double x = nodes.stat_time_courant_critical[u] * inv_steps;
            updateMaxStats(max_courant_crit, 0, j, x);
            addRanked(courant_crit_list, 0, j, x, 1.0);
            if (u < nodes.stat_time_pressure_critical.size() &&
                nodes.stat_time_pressure_critical[u] > 0.0) {
                const double xp = nodes.stat_time_pressure_critical[u] * inv_steps;
                updateMaxStats(max_courant_crit, 2, j, xp);
                addRanked(courant_crit_list, 2, j, xp, 1.0);
            }
        }
        for (int j = 0; j < n_links(); ++j) {
            const double x = courant_critical_percent(1, j);
            updateMaxStats(max_courant_crit, 1, j, x);
            addRanked(courant_crit_list, 1, j, x, 1.0);
        }
        finishRanked(courant_crit_list);
    }

    /// Percent of the routed steps at which node (obj_type 0) or link (1) @p idx was time-step
    /// critical (Courant or pressure-limited); 0 without a variable dynamic-wave step (#41; legacy
    /// stats_getCourantCritPercent). The Time-Step Critical Elements list ranks these values.
    double courant_critical_percent(int obj_type, int idx) const {
        const long step_count = routing_stats.n_steps;
        if (options.routing_model != RoutingModel::DYNWAVE || options.variable_step == 0.0 ||
            step_count == 0)
            return 0.0;
        const double inv_steps = 1.0 / static_cast<double>(step_count);
        const auto u = static_cast<std::size_t>(idx);
        double t = 0.0;
        if (obj_type == 0) {
            t = nodes.stat_time_courant_critical[u];
            if (u < nodes.stat_time_pressure_critical.size())
                t += nodes.stat_time_pressure_critical[u];
        } else {
            t = links.stat_time_courant_critical[u];
        }
        return 100.0 * (t * inv_steps);
    }

    /// Flow instability index of link @p j over the steps after the report start; 0 over fewer
    /// than three report steps (#41; legacy stats_getFlowInstability). The Highest Flow
    /// Instability Indexes list ranks this value.
    double flow_instability_index(int j) const {
        const long rpt_steps = routing_stats.report_steps;
        if (rpt_steps <= 2)
            return 0.0;
        const double z = 100.0 / (2.0 / 3.0 * static_cast<double>(rpt_steps - 2));
        return static_cast<double>(links.stat_flow_turns[static_cast<std::size_t>(j)]) * z;
    }

    /// Append a ranked-list candidate when its magnitude exceeds @p floor (a NaN never does).
    static void addRanked(std::vector<MaxStats>& list, int obj_type, int idx, double value,
                          double floor) {
        if (std::fabs(value) > floor)
            list.push_back(MaxStats{obj_type, idx, value});
    }

    /// Rank a list as SWMM 5's insertion did (largest magnitude first, earlier first on a tie)
    /// and cut it to options.rpt_stats_count (0 = ALL).
    void finishRanked(std::vector<MaxStats>& list) const {
        std::stable_sort(list.begin(), list.end(), [](const MaxStats& a, const MaxStats& b) {
            return std::fabs(a.value) > std::fabs(b.value);
        });
        if (options.rpt_stats_count > 0 &&
            list.size() > static_cast<std::size_t>(options.rpt_stats_count))
            list.resize(static_cast<std::size_t>(options.rpt_stats_count));
    }

    /**
     * @brief Fully reset the context to a CREATED state: a fresh load.
     *
     * @details Every member returns to its default, so a reopen of one engine handle reads the
     *          model afresh (a hand-kept list of stores to clear had drifted: the second open
     *          kept the previous model's land uses, inflows, patterns, LIDs, [FILES], options and
     *          more, and refused its own named objects as duplicates). Two members survive:
     *          twod_io, the wiring into the engine's 2D router set by its constructor, and
     *          xsect_generation, which the engine's cross-section cache compares against and so
     *          must keep rising (a reopen with as many links would otherwise reuse the previous
     *          model's sections). Called by SWMMEngine::open before every load.
     */
    void reset() {
        const TwoDModelIO io = twod_io;
        const std::uint64_t generation = xsect_generation;
        *this = SimulationContext{};
        twod_io = io;
        xsect_generation = generation;
    }

    /**
     * @brief Snapshot current state into old-step arrays before solving.
     *
     * @details Must be called at the start of each timestep, before the
     *          hydraulic and quality solvers update the state.
     */
    void save_state() noexcept {
        nodes.save_state();
        links.save_state();
        // (SWMMEngine::step rolls the two halves separately — see
        // save_lat_qual_state / save_hyd_state.)
        // NOTE: subcatches.save_state() is intentionally NOT called here.
        // Subcatchment old-state (old_runoff/old_runon/conc_old) is the
        // runoff-step snapshot used to linearly interpolate lateral inflow
        // between runoff evaluations (legacy subcatch_setOldState, called
        // ONLY inside runoff_execute — i.e. per WET/DRY step, not per routing
        // step). Saving it here, every routing step, clobbered old_runoff with
        // the current value so old==new and the lateral inflow jumped to the
        // full new runoff instantly instead of ramping. It is now saved in the
        // runoff-advance loop in SWMMEngine::stepRunoff().
    }

    /**
     * @brief Roll node lateral inflows and node/link quality to their old-step arrays.
     *
     * Called every routing step, including skipped steady-state steps, before inflow/quality assembly.
     * Does not snapshot hydraulic or subcatchment runoff state; owned data arrays must already be
     * allocated/aligned.
     */
    void save_lat_qual_state() noexcept {
        nodes.save_lat_qual_state();
        links.save_qual_state();
    }

    /**
     * @brief Roll node and link hydraulic values to old-step arrays.
     *
     * Called only for an actually routed step; skip when steady routing is bypassed so old hydraulic
     * values are preserved. Does not roll quality/lateral inflow or subcatchment runoff.
     */
    void save_hyd_state() noexcept {
        nodes.save_hyd_state();
        links.save_hyd_state();
    }

    /**
     * @brief Reset all state variables to initial conditions (cold start).
     *
     * @details Sets all current and old-step arrays to zero. Invert elevations
     *          and static properties are NOT changed.
     */
    void reset_state() noexcept {
        runtime_coupling_used = false;
        nodes.reset_state();
        links.reset_state();
        subcatches.reset_state();
        gages.reset_state();
        tables.reset_cursors();
        current_time = 0.0;
        current_date = options.start_date;
        dt_controls_remaining = 0.0;
        elapsed_ms = 0.0;
        old_elapsed_ms = 0.0;
        // Legacy swmm5.c:721 — ReportTime = 1000 * ReportStep (ms from SIM start)
        next_report_ms = 1000.0 * options.report_step;
    }

    /**
     * @brief Allocate all object arrays after input parsing is complete.
     *
     * @details Called by InputReader after all [JUNCTIONS], [CONDUITS], etc.
     *          sections have been parsed and the final object counts are known.
     *          Resizes SoA arrays and pollutant quality matrices.
     *
     * @note Name indices must already be populated (resize() uses node_names.size(),
     *       etc. to determine array length).
     */
    void allocate_objects() {
        nodes.resize(node_names.size());
        links.resize(link_names.size());
        subcatches.resize(subcatch_names.size());
        gages.resize(gage_names.size());
        pollutants.resize_pollutants(pollutant_names.size());
        int np = static_cast<int>(pollutant_names.size());
        nodes.resize_quality(np);
        links.resize_quality(np);
        subcatches.resize_quality(np);

        // Resize spatial coordinate arrays
        spatial.node_x.assign(static_cast<std::size_t>(node_names.size()), 0.0);
        spatial.node_y.assign(static_cast<std::size_t>(node_names.size()), 0.0);
        spatial.node_has_xy.assign(static_cast<std::size_t>(node_names.size()), 0); // G-X2
        spatial.link_x.assign(static_cast<std::size_t>(link_names.size()), 0.0);
        spatial.link_y.assign(static_cast<std::size_t>(link_names.size()), 0.0);
        spatial.subcatch_x.assign(static_cast<std::size_t>(subcatch_names.size()), 0.0);
        spatial.subcatch_y.assign(static_cast<std::size_t>(subcatch_names.size()), 0.0);

        // Resize link vertex and subcatchment polygon arrays
        spatial.link_vertices_x.resize(static_cast<std::size_t>(link_names.size()));
        spatial.link_vertices_y.resize(static_cast<std::size_t>(link_names.size()));
        spatial.subcatch_polygon_x.resize(static_cast<std::size_t>(subcatch_names.size()));
        spatial.subcatch_polygon_y.resize(static_cast<std::size_t>(subcatch_names.size()));

        // Resize gage coordinates
        spatial.gage_x.assign(static_cast<std::size_t>(gage_names.size()), 0.0);
        spatial.gage_y.assign(static_cast<std::size_t>(gage_names.size()), 0.0);
    }

    /**
     * @brief Release excess vector capacity on all owned SoA data stores.
     *
     * @details Called once after parsing and final sizing are complete.
     *          During incremental parsing, vectors grow via geometric capacity
     *          doubling. This method reclaims that excess by calling
     *          shrink_to_fit() on every data store.
     */
    void shrink_all_to_fit() {
        nodes.shrink_to_fit();
        links.shrink_to_fit();
        subcatches.shrink_to_fit();
        gages.shrink_to_fit();
        pollutants.shrink_to_fit();
        landuses.shrink_to_fit();
        buildup.shrink_to_fit();
        washoff.shrink_to_fit();
        treatment.shrink_to_fit();
        spatial.shrink_to_fit();
    }

    // =========================================================================
    // Convenience accessors
    // =========================================================================

    /** @brief Number of nodes. */
    int n_nodes() const noexcept { return node_names.size(); }

    /** @brief Number of links. */
    int n_links() const noexcept { return link_names.size(); }

    /** @brief Number of subcatchments. */
    int n_subcatches() const noexcept { return subcatch_names.size(); }

    /** @brief Number of rain gages. */
    int n_gages() const noexcept { return gage_names.size(); }

    /** @brief Number of pollutants. */
    int n_pollutants() const noexcept { return pollutant_names.size(); }
    /**
     * @brief Count registered land-use names.
     * @return Land-use name-index size; does not check associated store allocation or alignment.
     */
    int n_landuses() const noexcept { return landuse_names.size(); }

    /** @brief Number of tables (time series + curves). */
    int n_tables() const noexcept { return static_cast<int>(tables.count()); }

    // =========================================================================
    // Kind-aware table lookups (case-insensitive, legacy hash.c parity).
    // Legacy keeps TSERIES and CURVE in separate hash tables, so the same
    // name may denote both a curve and a timeseries; every consumer knows
    // which kind it wants.
    // =========================================================================

    /**
     * @brief Find the lowest-index matching time-series table.
     *
     * Uses the TableData name index; caller keeps that index synchronized after edits.
     *
     * @param[in] name Borrowed case-insensitive table name, looked up without copying.
     * @return Matching table index or -1; only time-series rows qualify.
     */
    int find_timeseries(std::string_view name) const noexcept {
        return tables.find_by_kind(name, /*want_timeseries=*/true);
    }

    /**
     * @brief Find the lowest-index matching curve table.
     *
     * Uses the TableData name index; caller keeps it synchronized after edits.
     *
     * @param[in] name Borrowed case-insensitive table name.
     * @return Matching curve index or -1; time-series rows do not qualify.
     */
    int find_curve(std::string_view name) const noexcept {
        return tables.find_by_kind(name, /*want_timeseries=*/false);
    }

    /**
     * @brief Find a named table with time-series precedence.
     *
     * For callers without kind context; a same-named time series wins regardless of curve row order.
     * Caller keeps TableData indexes coherent.
     *
     * @param[in] name Borrowed case-insensitive table name.
     * @return Lowest matching time-series index, otherwise lowest matching curve index, otherwise -1.
     */
    int find_table_any(std::string_view name) const noexcept {
        const int ts = find_timeseries(name);
        if (ts >= 0)
            return ts;
        return find_curve(name);
    }
};

} /* namespace openswmm */

#endif /* OPENSWMM_ENGINE_SIMULATION_CONTEXT_HPP */
