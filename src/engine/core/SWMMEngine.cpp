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
 * @file      SWMMEngine.cpp
 * @brief     Implementation of the SWMMEngine lifecycle manager.
 *
 * @see SWMMEngine.hpp
 * @ingroup engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Constants.hpp"
#include "SWMMEngine.hpp"
#include "RunId.hpp"
#include <version.h>
#include "../quality/PeerPassiveStorageExchange.hpp"
#include "../transport/InitialQualitySeeds.hpp"
#include "../hydrology/surface/NativeSnow.hpp"
#include "../../../include/openswmm/engine/openswmm_snow.h"
#include "../hydraulics/SurfaceExchange.hpp"
#include "../hydrology/LidNode.hpp"
#include <fstream>
#include <map>
#ifdef OPENSWMM_HAS_2D
#include "../uncertainty/GridMappingWeights.hpp"
#endif
#include "DateTime.hpp"
#include "FileIO.hpp" // issue #7: UTF-8 paths on Windows
#include "SimulationContext.hpp"
#include "PerfTimers.hpp"
#include "ProcessPerf.hpp"
#include "RunoffProfile.hpp"
#include "UnitConversion.hpp"
#include "../quality/SurfaceSpeciesKernel.hpp"
#include "../quality/MsxSurfaceQuality.hpp"
#include "../quality/MsxLidReactions.hpp" // BW-MSX: species buildup / washoff
#include "../hydrology/Gage.hpp"
#include "../hydrology/surface/SnowCheckpoint.hpp"
#include "../hydraulics/Link.hpp"
#include "../hydraulics/XSectBatch.hpp"
#include "../hydraulics/Outfall.hpp"
#include "../hydraulics/Node.hpp"
#include "../hydraulics/ForceMain.hpp"
#include <cmath>
#include <algorithm>
#include <limits>
#include <cassert>
#include <vector>
#include "../hydraulics/TimestepController.hpp"
#include "../hydraulics/TopoSort.hpp"
#include "../input/InputReader.hpp"
#include "../input/PostParseResolver.hpp"
#ifdef OPENSWMM_HAS_2D
#include "../2d/gw/GwTransportSections.hpp"        // U4
#include "../2d/subsurface/SubsurfaceSections.hpp" // G1
#include "../2d/subsurface/GroundwaterConcentration.hpp"
#include "../2d/heat/LidNodeHeat.hpp"
#endif
#include "../transport/components/HeatFluxModules/HeatOverrides.hpp" // PE2
#include "../transport/components/HeatFluxModules/BedExchange.hpp"
#include "../transport/components/HeatFluxModules/SurfaceExchange.hpp" // dew point -> RH
#include "../plugins/DefaultInputPlugin.hpp"
#include "../plugins/ProcessComponentRegistry.hpp"
#include "../transport/components/EulerianArdComponent/ArdConfig.hpp"
#include "../transport/components/ReactionModule/ReactionLegacyBinding.hpp"
#include "../transport/components/ReactionModule/MsxLegacyTransport.hpp"
#include "../transport/components/ReactionModule/ReactionsComponent.hpp"
#include "../transport/components/HeatModule/HeatComponent.hpp"
#include "../transport/components/WaterAgeModule/WaterAgeComponent.hpp"
#include "../transport/components/HeatModule/HeatLid.hpp"
#include "../transport/components/HeatModule/HeatWatershed.hpp"
#include "../transport/components/WaterAgeModule/WaterAgeWatershed.hpp"
#include "../transport/components/WaterAgeModule/WaterAgeLid.hpp"
#include "../plugins/DefaultStateIOPlugin.hpp"
#include "HotStartManager.hpp"
#include "../../../include/openswmm/plugin_sdk/IPluginComponentInfo.hpp"
#include "../plugins/DefaultOutputPlugin.hpp"
#include "../plugins/DefaultReportPlugin.hpp"

#ifdef OPENSWMM_HAS_2D
#include "../2d/input/SectionHandlers2D.hpp"
#include "../uncertainty/QualityUncertaintyHandler.hpp"
#include "../uncertainty/RomDiagTrust.hpp"
#include "../uncertainty/RomStorePorts.hpp"
#include "../uncertainty/RomPortGraphDump.hpp"
#include "../2d/subsurface/CommonSourceStage.hpp"
#include "../2d/subsurface/EngineSourceResultHistory.hpp"
#include "../2d/subsurface/EngineSourceResultStream.hpp"
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
#include "../2d/output/Default2DOutputPlugin.hpp"
#endif
#endif
#include <filesystem> // 2D mesh file + [PROCESS_COMPONENTS] path resolution

#include <cstring>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <exception>
#include <mutex> // call_once: process-global one-time init, see open()
#include "ErrorCodes.hpp"
#include "ThreadInfo.hpp"

// OpenMP support — graceful degradation when not available
#if defined(SWMM_USE_OPENMP)
#include <omp.h>
#else
/**
 * @brief Provide the serial-build OpenMP maximum-thread fallback.
 * @return One; no runtime thread-pool query.
 */
static inline int omp_get_max_threads() {
    return 1;
}
/**
 * @brief Accept an ignored requested thread count in a build without OpenMP.
 *
 * The unnamed integer argument is intentionally unused; this fallback cannot alter concurrency.
 */
static inline void omp_set_num_threads(int) {}
#endif

// Error codes — these are returned across the C ABI and decoded by
// swmm_error_message(), so their VALUES must match the public
// SWMM_ErrorCode enum in openswmm_engine.h exactly.  They previously did
// not: WRONG_STATE was 3 (public RPTFILE) and PARSE was 4 (public OUTFILE),
// so a parse error surfaced to callers as "Cannot open output file" and a
// lifecycle error as "Cannot open report file".  Values corrected below to
// the public enum; the local names are kept to avoid churn at call sites.
static constexpr int SWMM_ERR_MEMORY = 1;         // public SWMM_ERR_NOMEM
static constexpr int SWMM_ERR_FILE_NOT_FOUND = 2; // public SWMM_ERR_INPFILE
static constexpr int SWMM_ERR_WRONG_STATE = 6;    // public SWMM_ERR_LIFECYCLE

namespace openswmm {

static std::string plugin_io_error(const PluginFactory& plugins, const char* fallback) {
    auto detail = [](const auto& instances) -> std::string {
        for (const auto* instance : instances) {
            const char* message = instance->last_error_message();
            if (message && *message)
                return message;
        }
        return {};
    };
    for (const auto& message : {detail(plugins.output_plugins()), detail(plugins.report_plugins()),
                                detail(plugins.state_io_plugins())})
        if (!message.empty())
            return std::string(fallback) + ": " + message;
    return fallback;
}

// A3 parity tracing: routing-step serial (updated by the RSTEP trace in
// stepRouting) so the per-link term trace in DynamicWave.cpp can be gated on
// a step number (SWMM_TRACE_LSTEP) instead of an invocation count — bypassed
// links make invocation counts hard to predict. Mirrors SwmmTraceRstepSn in
// the legacy engine (dwflow.c / routing.c).
long g_trace_rstep_sn = 0;

// ============================================================================
// Constructor / Destructor
// ============================================================================

SWMMEngine::SWMMEngine()
    : io_thread_(plugins_) // IOThread needs a PluginFactory& at construction
{
    // API-created configuration must be serializable before the first open.
    // Shared registry installation remains once per process and thread safe.
    static std::once_flag process_components_registered;
    std::call_once(process_components_registered, [] {
        transport::registerReactionsComponent();
        transport::registerArdComponent();
        transport::registerWaterAgeComponent();
        transport::registerHeatComponent();
    });
    ctx_.state = EngineState::CREATED;
#ifdef OPENSWMM_HAS_2D
    wire2DModelIO();
#else
    ctx_.twod_io.options = &options_2d_;
#endif
}

#ifdef OPENSWMM_HAS_2D
void SWMMEngine::wire2DModelIO() noexcept {
    ctx_.twod_io.mesh = &surface_router_.mesh();
    ctx_.twod_io.options = &surface_router_.options();
    ctx_.twod_io.boundary = &surface_router_.boundary();
    ctx_.twod_io.pending_bc = &surface_router_.pendingBCRows();
    ctx_.twod_io.pending_ec = &surface_router_.pendingEdgeConveyanceRows();
    ctx_.twod_io.pending_iq = &surface_router_.pendingInitialQualityRows();
    ctx_.twod_io.pending_ibq = &surface_router_.pendingInitialBedQualityRows();
    ctx_.twod_io.pending_bq = &surface_router_.pendingBoundaryQualityRows();
    ctx_.twod_io.infil = &surface_router_.infil();
    ctx_.twod_io.gw = &surface_router_.gwTransport();                 // U4
    ctx_.twod_io.surface_quality = &surface_router_.surfaceQuality(); // S7
    ctx_.twod_io.aquifer = &surface_router_.aquiferConfig();          // G1
    ctx_.twod_io.aquifer_nodes = &surface_router_.aquiferNodeNames(); // G1
    ctx_.twod_io.aquifer_links = &surface_router_.aquiferLinkNames(); // G-X4
    ctx_.twod_io.surface_router = &surface_router_;
    ctx_.twod_io.aquifer_state = &surface_router_.subsurface().state();         // G1
    ctx_.twod_io.aquifer_transport = &surface_router_.subsurface().transport(); // T7.5
}
#endif

#ifdef OPENSWMM_HAS_2D
void SWMMEngine::checkLivePassiveExchange(bool preflight_history) const {
    if (live_passive_exchange_ && live_passive_exchange_->failed())
        throw std::runtime_error(live_passive_exchange_->error());
    if ((preflight_history ||
         (live_passive_exchange_ && live_passive_exchange_->preflightsHistory())) &&
        (callbacks_.on_progress || callbacks_.on_warning || callbacks_.on_step_begin ||
         callbacks_.on_step_end || callbacks_.on_phase))
        throw std::invalid_argument(
            "Live history preflight excludes callbacks that can mutate the accepted boundary.");
    const bool paired =
        surface_router_.joint_hydraulic_ == &router_ && surface_router_.source_context_ == &ctx_;
    if (split_ || process_component_host_ || !ctx_.events.empty() ||
        (checkpoint_enabled_ && !paired) || runtime_water_driver_ || runtime_pipeline_ ||
        source_delivery_ || source_stage_ || engine_source_stream_ || engine_source_history_ ||
        exchange_target_ >= 0 || !pending_hotstart_checkpoint_.empty() ||
        !ctx_.files.hotstart_saves.empty())
        throw std::invalid_argument(
            "Live passive exchange excludes split, source, runtime and checkpoint sessions.");
    if (auto error = surface_router_.livePassiveProfile(); !error.empty())
        throw std::invalid_argument(error);
    if (live_passive_exchange_ && live_passive_exchange_->receipts().changingVolume())
        if (auto error = surface_router_.changingVolumeProfile(ctx_, surface_router_.state_);
            !error.empty())
            throw std::invalid_argument(error);
    for (const auto& point : surface_router_.node_coupling_points_)
        if (std::size_t(point.node_idx) >= ctx_.forcing.node_head_boundary_mode.size() ||
            ctx_.forcing.node_head_boundary_mode[point.node_idx] != ForcingMode::NONE)
            throw std::invalid_argument(
                "Live passive exchange excludes mapped node head overrides.");
}
std::string SWMMEngine::attachLivePassiveExchange(std::size_t capacity) {
    return attachLivePassiveExchange(quality::PassiveStorageArithmetic::EXACT, capacity);
}
std::string SWMMEngine::attachLiveChangingVolumeExchange(std::size_t capacity) {
    return attachLiveChangingVolumeExchange(capacity, false);
}
std::string SWMMEngine::attachLiveChangingVolumeExchange(std::size_t capacity,
                                                         bool preflight_history) {
    return attachLiveChangingVolumeExchange(quality::PassiveStorageWaterArithmetic::EXACT, capacity,
                                            preflight_history);
}
std::string
SWMMEngine::attachLiveChangingVolumeExchange(quality::PassiveStorageWaterArithmetic water,
                                             std::size_t capacity, bool preflight_history) {
    try {
        if (live_passive_exchange_ || step_active_ || ctx_.state != EngineState::RUNNING ||
            ctx_.error_code != SWMM_OK || !do_routing_ || ctx_.elapsed_ms != 0 ||
            surface_router_.pending_dt_ != 0)
            return "Attach changing-volume exchange at an initial running boundary with no prior owner.";
        checkLivePassiveExchange(preflight_history);
        if (auto error = surface_router_.changingVolumeProfile(ctx_, surface_router_.state_);
            !error.empty())
            return error;
        auto owner = std::make_unique<quality::LivePassiveStorageExchange>(
            ctx_, surface_router_.state_, surface_router_.node_coupling_points_,
            surface_router_.options_.flow_2d_to_1d, capacity,
            quality::PassiveStorageArithmetic::RETAIN_EXACT_HALVES, preflight_history,
            quality::PassiveStorageLaw::CHANGING_VOLUME, water);
        surface_router_.live_passive_exchange_ = owner.get();
        ctx_.nodes.coupling_gross = false; // the passive exchange owns the coupling mass
        live_passive_exchange_ = std::move(owner);
        return {};
    } catch (const std::exception& error) {
        return error.what();
    }
}
std::string SWMMEngine::attachLiveChangingVolumeSlicedExchange(std::size_t capacity,
                                                               bool preflight_history) {
    try {
        if (live_passive_exchange_ || step_active_ || ctx_.state != EngineState::RUNNING ||
            ctx_.error_code != SWMM_OK || !do_routing_ || ctx_.elapsed_ms != 0 ||
            surface_router_.pending_dt_ != 0)
            return "Attach changing-volume exchange at an initial running boundary with no prior owner.";
        checkLivePassiveExchange(preflight_history);
        if (auto error = surface_router_.changingVolumeProfile(ctx_, surface_router_.state_);
            !error.empty())
            return error;
        auto owner = std::make_unique<quality::LivePassiveStorageExchange>(
            ctx_, surface_router_.state_, surface_router_.node_coupling_points_,
            surface_router_.options_.flow_2d_to_1d, capacity,
            quality::PassiveStorageArithmetic::RETAIN_EXACT_SLICES, preflight_history,
            quality::PassiveStorageLaw::CHANGING_VOLUME,
            quality::PassiveStorageWaterArithmetic::RETAIN_AGGREGATES);
        surface_router_.live_passive_exchange_ = owner.get();
        ctx_.nodes.coupling_gross = false; // the passive exchange owns the coupling mass
        live_passive_exchange_ = std::move(owner);
        return {};
    } catch (const std::exception& error) {
        return error.what();
    }
}
std::string SWMMEngine::attachLivePassiveExchange(quality::PassiveStorageArithmetic arithmetic,
                                                  std::size_t capacity) {
    return attachLivePassiveExchange(arithmetic, capacity, false);
}
std::string SWMMEngine::attachLivePassiveExchange(quality::PassiveStorageArithmetic arithmetic,
                                                  std::size_t capacity, bool preflight_history) {
    try {
        if (live_passive_exchange_ || step_active_ || ctx_.state != EngineState::RUNNING ||
            ctx_.error_code != SWMM_OK || !do_routing_ || surface_router_.pending_dt_ != 0)
            return "Attach live passive exchange at a running settled boundary with no prior owner.";
        checkLivePassiveExchange(preflight_history);
        auto owner = std::make_unique<quality::LivePassiveStorageExchange>(
            ctx_, surface_router_.state_, surface_router_.node_coupling_points_,
            surface_router_.options_.flow_2d_to_1d, capacity, arithmetic, preflight_history);
        surface_router_.live_passive_exchange_ = owner.get();
        ctx_.nodes.coupling_gross = false; // the passive exchange owns the coupling mass
        live_passive_exchange_ = std::move(owner);
        return {};
    } catch (const std::exception& error) {
        return error.what();
    }
}
#endif

SWMMEngine::~SWMMEngine() {
    detachMaterialPeer();
    if (ctx_.state == EngineState::RUNNING || ctx_.state == EngineState::ENDED) {
        close();
    }
    perf::end_process_model(this, false);
}

// ============================================================================
// Selected result and report writers
// ============================================================================

bool SWMMEngine::addSelectedWriter(bool report, const std::string& id, std::string target,
                                   const std::string& inp_path) {
    auto* info = plugins_.find_component(id);
    if (!info || (report ? !info->has_report() : !info->has_output()))
        return false;
    std::string extension;
    for (const auto& filter : info->file_filters()) {
        if (filter.role != (report ? PluginRole::REPORT_WRITE : PluginRole::OUTPUT_WRITE))
            continue;
        if (!filter.patterns.empty()) {
            extension = filter.patterns.front();
            if (extension.starts_with("*"))
                extension.erase(0, 1);
            break;
        }
    }
    auto input = io::utf8_path(inp_path);
    if (target.empty()) {
        auto dest = input;
        dest.replace_extension(extension);
        target = io::path_utf8(dest);
    } else if (io::utf8_path(target).is_relative())
        target = io::path_utf8(input.parent_path() / io::utf8_path(target));
    // A native deck must never be overwritten by a plugin selected for results.
    if (io::utf8_path(target).lexically_normal() == input.lexically_normal() &&
        input.extension() != extension)
        return false;
    if (report) {
        auto* writer = info->create_report_plugin();
        if (!writer)
            return false;
        plugins_.add_report_plugin(writer, {target}, info);
    } else {
        auto* writer = info->create_output_plugin();
        if (!writer)
            return false;
        plugins_.add_output_plugin(writer, {target}, info);
    }
    selected_writer_[report ? 1 : 0] = true;
    return true;
}

int SWMMEngine::setRunWriters(const char* output_writer, const char* report_writer,
                              const char* path) noexcept {
    if ((ctx_.state != EngineState::OPENED && ctx_.state != EngineState::INITIALIZED) ||
        metadata_only_)
        return SWMM_ERR_LIFECYCLE;
    // A refusal leaves the engine as it was, so the run can go on without these writers; the
    // reason is still read through swmm_get_last_error_msg().
    const auto refuse = [this](const std::string& why) {
        ctx_.error_message = why;
        return SWMM_ERR_PLUGIN;
    };
    try {
        const std::string target = path ? path : "";
        const char* ids[2] = {output_writer, report_writer};
        for (int role = 0; role < 2; ++role) {
            if (!ids[role] || !ids[role][0])
                continue;
            auto* info = plugins_.find_component(ids[role]);
            if (!info || (role == 1 ? !info->has_report() : !info->has_output()))
                return refuse(std::string(ids[role]) + " is not a " +
                              (role == 1 ? "report" : "results") + " writer");
        }
        for (int role = 0; role < 2; ++role) {
            // A role the model, or an earlier call, gave a writer keeps it.
            if (!ids[role] || !ids[role][0] || selected_writer_[role])
                continue;
            if (!addSelectedWriter(role == 1, ids[role], target, ctx_.inp_file_path))
                return refuse("The selected output/report writer or destination is unavailable");
        }
        return SWMM_OK;
    } catch (const std::exception& e) {
        return refuse(e.what());
    }
}

// ============================================================================
// open()
// ============================================================================

int SWMMEngine::open(const char* inp_path, const char* rpt_path, const char* out_path,
                     const char* input_plugin_lib, bool metadata_only, bool skip_2d_mesh) noexcept {
    if (ctx_.state != EngineState::CREATED && ctx_.state != EngineState::CLOSED) {
        set_error(SWMM_ERR_WRONG_STATE,
                  "swmm_engine_open: engine is not in CREATED or CLOSED state");
        return SWMM_ERR_WRONG_STATE;
    }

    // Reset context for a fresh run
#ifdef OPENSWMM_HAS_2D
    surface_router_.live_passive_exchange_ = nullptr;
    live_passive_exchange_.reset();
#endif
    ctx_.reset();
    ctx_.run_id = newRunId();
    selected_writer_[0] = selected_writer_[1] = false;
    metadata_only_ = metadata_only;
#ifdef OPENSWMM_HAS_2D
    // Router-owned mesh/options/rows outlive ctx_.reset(). Replace the whole
    // owner on a fresh open; otherwise a prior quad makes the next model's
    // first triangle look like an out-of-order append. Member addresses used
    // by ctx_.twod_io stay stable across move assignment.
    surface_router_ = twoD::SurfaceRouter2D{};
    uncertainty_config_ = uncertainty::UncertaintyConfig{};
    wq_unc_active_ = false;
    wq_pollut_indices_.clear();
    wq_pollut_perturbations_.clear();
    wq_pollut_dists_.clear();
    wq_conc_prev_.clear();
    if (wq_csv_.is_open()) wq_csv_.close();
#else
    options_2d_ = twoD::SolverOptions2D{};
#endif

    // Zero the load-phase accumulators so a process that opens several models
    // reports each one separately (see core/PerfTimers.hpp).
    if (perf::enabled()) {
        perf::reset_load();
        perf::reset_fv();
    }

    // Stamp the report wall clock before any parsing work. Legacy takes this
    // timestamp in report_writeLogo(), which swmm_open() calls before
    // project_readInput(), so its "Total elapsed time" covers parse +
    // validate + init. Stamping here keeps the reported elapsed time
    // comparable with legacy/PCSWMM instead of excluding the (potentially
    // very long, on large models) initialization window.
    std::time(&ctx_.wall_start);

    rpt_path_ = rpt_path ? rpt_path : "";
    out_path_ = out_path ? out_path : "";

    // Resolve input plugin: path, id:version, or fall back to default
    if (plugins_.input_plugins().empty()) {
        if (input_plugin_lib && input_plugin_lib[0] != '\0') {
            auto warn_cb = [this](const std::string& msg) {
                emit_warning(SWMM_ERR_PLUGIN, msg.c_str());
            };
            IPluginComponentInfo* info = plugins_.find_component(input_plugin_lib, warn_cb);
            if (info && info->has_input()) {
                IInputPlugin* ip = info->create_input_plugin();
                if (ip) {
                    ip->initialize({}, info);
                    plugins_.add_input_plugin(ip);
                }
            }
        }
        // Fall back to built-in .inp reader
        if (plugins_.input_plugins().empty()) {
            auto* ip = new DefaultInputPlugin();
            ip->initialize({}, nullptr);
            plugins_.add_input_plugin(ip);
        }
    }

    auto* input_plugin = plugins_.input_plugins().front();

#ifdef OPENSWMM_HAS_2D
    // Register 2D section handlers before reading so the parser can populate
    // surface_router_ mesh and options directly.
    if (auto* dip = dynamic_cast<DefaultInputPlugin*>(input_plugin)) {
        twoD::register2DSections(surface_router_.mesh(), surface_router_.options(),
                                 surface_router_.pendingBCRows(),
                                 surface_router_.pendingEdgeConveyanceRows(),
                                 surface_router_.pendingInitialQualityRows(),
                                 surface_router_.pendingInitialBedQualityRows(),
                                 surface_router_.pendingBoundaryQualityRows(),
                                 dip->registry(), &uncertainty_config_);
        // U4 (2026-09-07): the [GW_*] subsurface-transport authoring
        // sections. Parsed, validated and round-tripped; inert at run until
        // the integrated groundwater kernel lands (one warning, below).
        twoD::registerGwTransportSections(surface_router_.gwTransport(), dip->registry());
        // S7 (2026-09-19): [2D_COVERAGES] / [2D_LOADINGS] / [2D_CURB_LENGTH]
        // — cell buildup / washoff / sweeping by the land-use convention.
        twoD::registerSurfaceQualitySections(surface_router_.surfaceQuality(), dip->registry());
        // G1: the [2D_AQUIFER*] sections — the two-zone groundwater kernel's
        // own parameters. Unlike the [GW_*] transport rows above, these are
        // NOT inert: a resolved row runs the kernel.
        twoD::registerSubsurfaceSections(surface_router_.aquiferConfig(),
                                         surface_router_.aquiferNodeNames(),
                                         surface_router_.aquiferLinkNames(), // G-X4
                                         dip->registry());

        // [SOFT_RAINFALL_GRID] (SR-2b): records grid source specs into
        // uncertainty_config_.grid_sources. Only the deterministic 2D
        // /location path (SR-2c, wired into SurfaceRouter2D below) consumes
        // them on this base — RUNOFF/INFLOWS targets and the soft-forcing
        // (/spread) half are recorded but not yet acted on. NOT
        // registerQualityUncertaintySection: that handler's own
        // "UNCERTAINTY" registration is superseded by register2DSections'
        // general LAYER-aware one above (this file never calls it).
        uncertainty::registerSoftRainfallGridSection(uncertainty_config_,
                                                     dip->registry());

        // [SOFT_RAINGAGES] (SR-1a): gage-level soft rainfall -> ctx_.soft_rain.
        // Consumed by initSoftRain1D() (SP1) to feed the 1D ROM's soft-forcing
        // channel. Needs [RAINGAGES] to appear earlier in the file (gage names
        // are resolved at parse time), same as the pre-port line.
        uncertainty::registerSoftRaingagesSection(dip->registry());
    }

    // Scan the inline .inp for `;; UNITS: SI (m)` so SurfaceRouter2D::initialize
    // can skip its FLOW_UNITS-based mesh scaling when the producer declared
    // the mesh is already SI. The external-mesh path runs its own prescan
    // below and overrides this if both files carry the header. The built-in
    // reader checks each line as it reads it (one pass over the file, not
    // two); another input plugin gets the separate scan. The observer, and
    // the simulation-period open's skip list, are dropped when open() returns.
    auto* units_reader = dynamic_cast<DefaultInputPlugin*>(input_plugin);
    struct DropLineObserver {
        DefaultInputPlugin* plugin;
        ~DropLineObserver() {
            if (plugin) {
                plugin->set_line_observer({});
                plugin->set_sections_to_skip({});
            }
        }
    } drop_line_observer{units_reader};
    if (units_reader) {
        units_reader->set_line_observer([&opts = surface_router_.options()](std::string_view line) {
            twoD::note2DUnitsMarker(line, opts);
        });
        // The simulation-period open (swmm_engine_open_simulation_period)
        // leaves out the mesh and every row that addresses its cells.
        if (skip_2d_mesh)
            units_reader->set_sections_to_skip(twoD::meshSectionTags());
    } else if (inp_path && inp_path[0] != '\0') {
        perf::ScopedTimer _pt(perf::sec_open_prescan2d);
        twoD::prescan2DUnitsHeader(inp_path, surface_router_.options());
    }
#else
    // Without the 2D module the reader still takes [2D_OPTIONS] into options_2d_ (#318).
    if (auto* dip = dynamic_cast<DefaultInputPlugin*>(input_plugin))
        dip->registerContextSections(ctx_);
#endif

    {
        perf::ScopedTimer _pt(perf::sec_open_read);
        if (input_plugin->read(inp_path ? inp_path : "", ctx_) != 0) {
            // A refused 2D mesh row fails the read, lenient or not (owner, 2026-12-14): the
            // report lists every row the read refused at its line, as a failing open does below
            // (benchmarks #10 P9b). A file that cannot be read has no such rows.
            if (!ctx_.errors.empty()) {
                input::InputReader::locate_row_errors(ctx_, inp_path ? inp_path : "");
                input::InputReader::read_error_rows(ctx_, inp_path ? inp_path : "");
                write_open_failure_report();
            }
            // A container reader keeps its reason to itself; the .inp reader has set it.
            if (ctx_.error_message.empty())
                ctx_.error_message = input_plugin->last_error_message();
            return ctx_.error_code != 0 ? ctx_.error_code : SWMM_ERR_PARSE;
        }
    }
    const std::size_t n_read_errors = ctx_.errors.size();

#ifdef OPENSWMM_HAS_2D
    // If [2D_MESH_FILE] was present, load the external mesh file now.
    {
        const std::string& mf = surface_router_.options().mesh_file;
        if (!mf.empty() && !skip_2d_mesh) { // the period open leaves it unread
            perf::ScopedTimer _pt(perf::sec_open_mesh2d);
            std::string base_dir;
            if (inp_path && inp_path[0] != '\0')
                base_dir = openswmm::io::path_utf8(openswmm::io::utf8_path(inp_path).parent_path());
            // The mesh file writes [2D_OPTIONS] values and the `;; UNITS`
            // flag as it goes; a lenient failure puts them back (below).
            const bool lenient = lenient_open_ && !metadata_only_;
            const twoD::SolverOptions2D options_before =
                lenient ? surface_router_.options() : twoD::SolverOptions2D{};
            std::vector<std::string> errs = twoD::load2DMeshExternalFile(
                surface_router_.mesh(), surface_router_.options(), surface_router_.pendingBCRows(),
                surface_router_.pendingEdgeConveyanceRows(), &surface_router_.infil(), mf, base_dir,
                &ctx_.warnings, &surface_router_.pendingInitialQualityRows(),
                &surface_router_.pendingInitialBedQualityRows(),
                &surface_router_.pendingBoundaryQualityRows(), &ctx_);
            if (!errs.empty()) {
                if (lenient) {
                    // A missing/unreadable external mesh must not make the
                    // whole model unopenable in an editor — discard any
                    // partially-read mesh state, record the diagnostic, and
                    // continue 1D-only. Running still uses a strict open.
                    // Every row that addresses mesh cells goes with the mesh,
                    // and the options return to what the .inp alone gave.
                    surface_router_.mesh() = {};
                    surface_router_.pendingBCRows().clear();
                    surface_router_.pendingEdgeConveyanceRows().clear();
                    surface_router_.pendingInitialQualityRows().clear();
                    surface_router_.pendingInitialBedQualityRows().clear();
                    surface_router_.pendingBoundaryQualityRows().clear();
                    surface_router_.options() = options_before;
                    ctx_.errors.insert(ctx_.errors.end(), errs.begin(), errs.end());
                } else {
                    ctx_.error_code = SWMM_ERR_PARSE;
                    ctx_.error_message = errs.front();
                    ctx_.errors.insert(ctx_.errors.end(), errs.begin(), errs.end());
                    write_open_failure_report();
                    return SWMM_ERR_PARSE;
                }
            }
        }
    }
    // E2: [2D_OPTIONS] INFIL_STEP is an alias of [2D_INFILTRATION_OPTIONS]
    // INFIL_STEP. Infil2D::options().infil_step is the single source of
    // truth (the C API and the writer read it); fold the alias in now that
    // both the .inp and any sidecar have been read. The alias wins when both
    // were spelled.
    {
        auto& o2d = surface_router_.options();
        if (o2d.infil_step > 0.0) {
            surface_router_.infil().options().infil_step = o2d.infil_step;
            o2d.infil_step = 0.0;
        }
        // U5: [2D_OPTIONS] GW_ET is the same kind of alias, for
        // [2D_AQUIFER_OPTIONS] GW_ET. GwOptions::gw_et is the single source of
        // truth (the kernel reads it, the writer emits it); fold the alias in
        // and clear it so the setting is never stored in two places. The alias
        // wins when both were spelled, and it counts as authoring the section
        // so a deck that only says GW_ET still reaches the kernel.
        if (!o2d.gw_et.empty()) {
            auto& gw = surface_router_.aquiferConfig();
            gw.options.gw_et = o2d.gw_et;
            gw.options.authored = true;
            o2d.gw_et.clear();
        }
    }
#endif

    // Species registry (master plan §4.1, phase T0a): pollutants occupy the
    // first slots, index-aligned with the legacy pollutant index. MSX
    // species (reactions component, below) and reserved species (age A1,
    // temperature H1) append after. Rebuilt on every open.
    ctx_.species_registry.clear();
    for (int p = 0; p < ctx_.n_pollutants(); ++p)
        ctx_.species_registry.add(ctx_.pollutant_names.name_of(p), SpeciesKind::POLLUTANT,
                                  std::string{});

    // Resolve [PROCESS_COMPONENTS] registrations (Unified Transport suite
    // D-UT8, phase IO1): look up each id, read its external config file
    // (relative to the .inp, [2D_MESH_FILE] path rules), and deliver the
    // parsed sections to the component's apply hook. Mirrors the external
    // 2D mesh handling directly above: fatal on strict open, recorded and
    // survivable on lenient (editor) open. Implemented components register
    // first (idempotent — overwrites the planned-id placeholder).
    //
    // ONCE per process, not once per open(). ProcessComponentRegistry is a
    // singleton whose header states it is not thread-safe for registration
    // ("register at startup only"), and register_component() move-assigns a
    // heap-allocated std::string description over the existing map node. Two
    // engines opening on different threads therefore both freed the same
    // string buffer — the `malloc(): unaligned tcache chunk detected` abort in
    // ConcurrentEngines.TwoInstancesDeterministic. Registration is idempotent
    // (same four ids, same data every time), so hoisting it to a one-time init
    // is behaviour-preserving for a single engine and removes the race.
    // Constructor registration also covers API-created models saved before open().
    {
        std::string base_dir;
        if (inp_path && inp_path[0] != '\0')
            base_dir = openswmm::io::path_utf8(openswmm::io::utf8_path(inp_path).parent_path());

        std::vector<std::string> errs;
        if (!ctx_.process_component_specs.empty())
            errs = components::resolve_process_components(ctx_, base_dir);

        // Embedded [REACTION_*] fallback (D-UT8): honored with a style
        // warning when no external reactions component is registered; the
        // external file wins wholesale otherwise.
        bool reactions_registered = false;
        for (const auto& spec : ctx_.process_component_specs)
            if (spec.id == "org.hydrocouple.openswmm.reactions")
                reactions_registered = true;
        // An embedded row's error is reported at its .inp row (benchmarks #10 P9b slice d2):
        // (section, line) of each error in errs, index-parallel (missing: no row).
        std::vector<std::pair<std::string, int>> err_rows;
        transport::applyEmbeddedReactionSections(ctx_, reactions_registered, errs, &err_rows);

        // E5a: [TRANSPORT_BOUNDARIES]/[TRANSPORT_SOURCES] rows reference MSX
        // species by NAME, and the reactions component may apply before OR
        // after transport.ard in file order — so the rows are stored raw at
        // apply and resolved HERE, after every component (and the embedded
        // fallback) has run. Resolution failures are fatal like any other
        // component config error.
        transport::resolveArdTransportRows(ctx_, errs);

        // PE2: per-element heat attributes resolve here for the SAME reason
        // — the rows name links, nodes and tags, and every component plus
        // the full .inp parse must be complete before a name can be
        // resolved or reported as unknown (D-RQ1 timing, D-PE5 fatality).
        {
            // The period open has no mesh: rows scoped to its cells go with it.
            if (skip_2d_mesh)
                std::erase_if(ctx_.heat_config.overrides.rows, [](const auto& r) {
                    return r.scope == HeatScope::CELL2D || r.scope == HeatScope::MESH_TAG;
                });
            auto pe = transport::heat::resolveHeatOverrides(ctx_);
            for (auto& e : pe)
                errs.push_back(std::move(e));
        }

        if (!errs.empty()) {
            err_rows.resize(errs.size());
            for (std::size_t i = 0; i < errs.size(); ++i)
                ctx_.push_error_at(errs[i], err_rows[i].first, err_rows[i].second);
            if (!lenient_open_ || metadata_only_) {
                ctx_.error_code = SWMM_ERR_PARSE;
                ctx_.error_message = errs.front();
                // The report gives each located error its row, as the final gate does.
                input::InputReader::locate_row_errors(ctx_, inp_path ? inp_path : "");
                input::InputReader::read_error_rows(ctx_, inp_path ? inp_path : "");
                write_open_failure_report();
                return SWMM_ERR_PARSE;
            }
        }

        // A configured reactions component that no engine will run is a
        // silent no-result run unless we say so (R4).
        transport::warnIfLegacyBindingBypassed(ctx_);
        // The mirror case for E3: dispersion spelled the FV way while the
        // ARD engine reads it from model.ard.
        transport::warnIfFvDispersionKeyIgnored(ctx_);

        // X2: pollutant transport under LARD is live. X4: water age is
        // live too (segment age row + node stores). What still does not
        // run under this dispatch: temperature (H7), the reactions
        // component (deferred L3) and treatment expressions. Each
        // remaining bypass warns by name at open (silent no-result runs
        // are never allowed — the E1-era rule; enumerate silent-bypass
        // configurations, R4 lesson 5). All stay inside stepRouting's
        // !ignore_quality condition: under IGNORE_QUALITY the stage is
        // skipped before the solver choice is consulted, and that
        // configuration's own warning family covers it.
        // P2.3 (2026-09-01): treatment interop under LARD landed — the
        // legacy evaluator runs on the published node concentrations after
        // lard_.step, which ARE the LARD node stores (nodes.conc), so no
        // absorb step exists the way ARD needs one. The LAST LARD bypass
        // warning is GONE, not narrowed; this engine now runs every
        // configured quality feature or refuses at parse.
        // H6b bed bindings (2026-09-01): ALL THREE engines now carry the
        // bed — LEGACY on links, ARD per cell (1:1 slices, the reference's
        // own element mapping), LARD per link against the segment mean with
        // uniform increments. The "binds to LEGACY only" warning that stood
        // here is gone WITH its condition, not narrowed.

        // H6b: the ground temperature is usually the LARGEST term acting on
        // a buried pipe, and it has a default. An unstated one is therefore
        // warned, not refused — the `SolarConfig::has_timezone` precedent,
        // not the `has_latitude` one.
        if (ctx_.heat_config.sediment_exchange && !ctx_.heat_config.sediment.has_ground_temp) {
            ctx_.warnings.push_back("[SEDIMENT_EXCHANGE] GROUND_TEMPERATURE is not set; the "
                                    "default 12 degC is in force. For a buried conduit this term "
                                    "is often the largest one in the energy balance, so the "
                                    "default is unlikely to be what you meant.");
        }

        // X3a: the LARD stepping keys are consumed by no other engine —
        // the inverse bypass direction (E3 lesson 10: config spelled for
        // one engine while another runs).
        if (ctx_.options.quality_solver != QualitySolverKind::LAGRANGIAN &&
            !ctx_.options.ignore_quality) {
            if (ctx_.options.quality_step > 0.0)
                ctx_.warnings.push_back("[OPTIONS] QUALITY_STEP is set but QUALITY_SOLVER is "
                                        "not LAGRANGIAN — only the LARD engine substeps on "
                                        "this key; it has no effect this simulation.");
            if (ctx_.options.max_segments_per_link != 100)
                ctx_.warnings.push_back("[OPTIONS] MAX_SEGMENTS_PER_LINK is set but "
                                        "QUALITY_SOLVER is not LAGRANGIAN — only the LARD "
                                        "engine holds segments; it has no effect this "
                                        "simulation.");
            if (ctx_.options.lard_rwpt)
                ctx_.warnings.push_back("[OPTIONS] DISPERSION RWPT is set but QUALITY_SOLVER "
                                        "is not LAGRANGIAN — RWPT is the LARD engine's "
                                        "dispersion; the ARD engine reads dispersion from the "
                                        "transport.ard component instead. No dispersion is "
                                        "applied from this key this simulation.");
        }
        // D-NS1 (X6): a configured negative quality inflow is EXTRACTION —
        // legal, warned per row at open (subplan §3.1 rule 2). Runtime
        // clamps + the end-of-run summary are the other two warnings of
        // the contract. Only the configured BASELINE is scanned here; a
        // timeseries that goes negative at runtime is caught by the clamp
        // warning instead.
        for (int i = 0; i < ctx_.ext_inflows.count(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (ctx_.ext_inflows.inflow_type[ui] == "FLOW")
                continue;
            if (ctx_.ext_inflows.baseline[ui] >= 0.0)
                continue;
            ctx_.warnings.push_back("[INFLOWS] node '" + ctx_.ext_inflows.node_name[ui] +
                                    "' pollutant '" + ctx_.ext_inflows.constituent[ui] +
                                    "': the baseline is negative — this row EXTRACTS mass "
                                    "(D-NS1). Extraction clamps per step to the mass the "
                                    "element holds.");
        }

        // A1a/A1b: the reserved species registers so downstream consumers
        // see the registry truth. Age now tracks under BOTH engines (ARD
        // mesh row / LEGACY CSTR mirror) — the A1b bypass warning is
        // retired; IGNORE_QUALITY remains the only bypass and warns via
        // the waterage component.
        // A2b: the REPORTED species list — pollutants, then the age
        // pseudo-column. Built once here so the snapshot's pollut_names
        // pointer stays valid for the whole run.
        ctx_.reported_species_names.clear();
        for (int p = 0; p < ctx_.n_pollutants(); ++p)
            ctx_.reported_species_names.push_back(ctx_.pollutant_names.name_of(p));

        if (ctx_.options.water_age) {
            ctx_.species_registry.add("__WATER_AGE__", SpeciesKind::RESERVED_AGE, "hours");
            ctx_.reported_species_names.push_back("__WATER_AGE__");
            if (ctx_.options.ignore_quality)
                ctx_.warnings.push_back("[OPTIONS] WATER_AGE ON but IGNORE_QUALITY is YES — the "
                                        "quality stage does not run, so no age is tracked this "
                                        "simulation.");
        }

        // H1: temperature is the LAST reported column — after age — so a
        // deck that adds heat to an existing water-age model does not move
        // the age column a consumer already keys on by index. The NAME is
        // the contract either way (lesson 40), which is what
        // swmm_output_get_pollut_id exists to expose.
        if (ctx_.options.heat_transport) {
            ctx_.species_registry.add("__TEMPERATURE__", SpeciesKind::RESERVED_TEMPERATURE, "degC");
            ctx_.reported_species_names.push_back("__TEMPERATURE__");
            if (ctx_.options.ignore_quality)
                ctx_.warnings.push_back("[OPTIONS] HEAT_TRANSPORT ON but IGNORE_QUALITY is YES — "
                                        "the quality stage does not run, so no temperature is "
                                        "tracked this simulation.");
            // H4 retired H1's "ARD tracks no temperature" warning: the
            // reserved row now rides the mesh under EULERIAN_ARD, with
            // advection, dispersion, node mixing and per-cell surface
            // fluxes. Retiring a deferral means flipping its gate in the
            // same changeset (lesson 21) — see
            // test_heat_transport.cpp's ARD gate, now inverted.
        }

        // E1 (2026-10-14): reactions-component species report as ordinary
        // pollutant columns, TRAILING the reserved rows so no existing index
        // consumer moves (the H1 rule again). Both BULK and WALL species are
        // listed; the name is the contract, as for the reserved rows. Order
        // is the [REACTION_SPECIES] order (ctx_.reactions index m), which
        // is also the msx_*_conc stride the snapshot reads below.
        ctx_.refreshReportedSpecies();
    }

    // Warn about unknown/skipped sections. Route through push_report_warning so
    // the warning reaches the .rpt (legacy report_writeWarningMsg), not just the
    // API callback. Wording matches legacy input.c: legacy reads the file twice
    // (object count, then data) and warns for every unknown header on each
    // pass, each warning after a blank line (report_writeLine of "\n  WARNING").
    // The count pass runs before any [OPTIONS] keyword warning, so its copies
    // go to the front. Plugins without source lines fall back to the tag alone.
    if (!ctx_.unknown_section_headers.empty()) {
        std::vector<std::string> msgs;
        for (const auto& [tok, line] : ctx_.unknown_section_headers)
            msgs.push_back("\n  WARNING: Unknown section '" + tok + "' at line " +
                           std::to_string(line) + " will be skipped.");
        ctx_.warnings.insert(ctx_.warnings.begin(), msgs.begin(), msgs.end());
        for (const auto& m : msgs)
            emit_warning(100, m.c_str());
        for (const auto& m : msgs)
            push_report_warning(m, 100);
    } else {
        for (const auto& tag : input_plugin->skipped_sections()) {
            push_report_warning("WARNING: Unknown section '[" + tag + "]' will be skipped.", 100);
        }
    }

    // Resolve cross-references (forward refs, final array sizing, head init)
    {
        perf::ScopedTimer _pt(perf::sec_open_resolve);
        input::resolve_cross_references(ctx_);
    }
    // BW-MSX: bind the [BUILDUP]/[WASHOFF]/[LOADINGS] rows that name a
    // reactions-component species — the component is applied above, the
    // name tables are final here. Unresolvable names warn, never fail.
    for (auto& w : msxsurf::resolve(ctx_))
        ctx_.warnings.push_back(std::move(w));

#ifdef OPENSWMM_HAS_2D
    // U4: validate the [GW_*] authoring rows now that the mesh, the species
    // registry and the timeseries are all final — same timing (and same
    // fatality) as the other cross-reference resolution above. The single
    // "authored but inert" warning is emitted here so it reaches the report
    // whether or not the run proceeds.
    {
        // The period open has no mesh to check the rows' cells and tags against. A bad name in
        // a row initialize() reads is listed here at its row, as legacy reads them (benchmarks
        // #10 P9b c-names).
        if (!skip_2d_mesh) {
            twoD::resolveGwTransport(ctx_, surface_router_.mesh(), surface_router_.gwTransport());
            surface_router_.checkRowNames(ctx_);
        }
        // [2D_SUBCATCHMENT_CELL_MAP]: subcatchments delivering straight to cells, and the `*`
        // outlet each of them needs. The period open skips the mesh sections, rows included.
        if (!skip_2d_mesh)
            for (auto& e : twoD::SubcatchCells::validate(ctx_, surface_router_.mesh()))
                ctx_.errors.push_back(std::move(e));
        // T7.1: the rows are inert only where there is no kernel to
        // configure. With a resolved [2D_AQUIFER] they now drive the
        // transported tuple, and the warning would be false. The kernel
        // resolves in surface_router_.initialize(), which runs AFTER this
        // point, so the question asked here is the authored one: are there
        // [2D_AQUIFER] rows for these [GW_*] rows to configure at all.
        if (surface_router_.aquiferConfig().empty()) {
            const std::string inert = twoD::gwTransportInertWarning(surface_router_.gwTransport());
            if (!inert.empty())
                push_report_warning(inert, 0);
        }
        // U5 (rewired 2026-09-07): GROUNDWATER is a real process enable now
        // that the G1 two-zone kernel runs it. YES on a deck with no
        // [2D_AQUIFER*] rows is a deck that expects groundwater and has
        // none — the same "asked for it, got nothing" case INFILTRATION YES
        // reports. NO and AUTO are silent: AUTO is the default, and NO is a
        // deliberate switch-off whose rows are still saved.
        const auto& o2d = surface_router_.options();
        if (o2d.groundwater > 0 && surface_router_.aquiferConfig().empty())
            push_report_warning("[2D_OPTIONS] GROUNDWATER YES but no [2D_AQUIFER_OPTIONS] / "
                                "[2D_AQUIFER] row was authored — there is no subsurface to "
                                "run this simulation.",
                                0);
    }
#else
    // Without the 2D module an outlet of `*` ([2D_SUBCATCHMENT_CELL_MAP]) has nowhere to go.
    for (int s = 0; s < ctx_.n_subcatches(); ++s)
        if (static_cast<std::size_t>(s) < ctx_.subcatches.outlet_name.size() &&
            ctx_.subcatches.outlet_name[static_cast<std::size_t>(s)] == "*")
            ctx_.errors.push_back("Subcatchment " + ctx_.subcatch_names.name_of(s) +
                                  " has outlet *, which needs the 2D module.");
#endif

    // Legacy checks every [CONTROLS] line in its second pass and reports one error per bad
    // line, so the rules are checked here, with the other input (E3.3, benchmarks issue #7);
    // initialize() parses them again for the run.
    if (ctx_.control_rules.count() > 0) {
        controls::ControlEngine check;
        std::vector<controls::ParseError> bad;
        const auto& blocks = ctx_.control_rules.rule_text;
        const auto& block_lines = ctx_.control_rule_lines;
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            bad.clear();
            check.parseRuleText(blocks[b], ctx_, &bad);
            for (const auto& pe : bad) {
                int line = 0;
                if (b < block_lines.size() && pe.line >= 1 &&
                    static_cast<std::size_t>(pe.line) <= block_lines[b].size())
                    line = block_lines[b][static_cast<std::size_t>(pe.line) - 1];
                ctx_.error_locations.resize(ctx_.errors.size());
                ctx_.errors.push_back(
                    format_error(pe.code > 0 ? pe.code : ERR_CONTROL_RULE, pe.token));
                ctx_.error_locations.push_back({"CONTROLS", line, line > 0});
            }
        }
    }
    ctx_.control_rule_lines.clear();

    // Legacy stops after its first pass on a duplicate ID or an [OPTIONS] error, so
    // nothing found after it is reported (E3.3, benchmarks issue #7).
    if (ctx_.input_first_pass_failed)
        ctx_.errors.resize(n_read_errors);

    // Project-level sanity checks + step-clamp warnings (legacy project_validate:
    // WARNING 01/06/07). Must run before the fatal gate below so any warnings it
    // records reach the report. legacy swmm_open returns after input errors
    // without calling project_validate (swmm5.c:665-671), so neither do we.
    if (ctx_.errors.empty()) {
        perf::ScopedTimer _pt(perf::sec_open_validate);
        validate_project();
    } else {
        // Input errors are reported in file order, one per row (E3.3, benchmarks issue #7):
        // find the rows of the errors raised after reading.
        input::InputReader::locate_row_errors(ctx_, inp_path ? inp_path : "");
        input::InputReader::read_error_rows(ctx_, inp_path ? inp_path : "");
    }
    ctx_.validation_errors.clear();
    // Rain-file errors legacy raises at swmm_start (rain_open), so only once input and
    // validation are clean; a missing climate file (ERROR 337, validation) comes first.
    if (ctx_.errors.empty())
        ctx_.errors.insert(ctx_.errors.end(), ctx_.start_errors.begin(), ctx_.start_errors.end());
    ctx_.start_errors.clear();

    // Post-parse validation errors accumulated during resolution (e.g.
    // ERR_TRANSECT_MANNING 227 for a zero channel Manning's n) are fatal:
    // surface the first one and fail the open. Without this check the
    // errors were silently swallowed and the model opened "successfully"
    // with broken derived state.
    if (!ctx_.errors.empty()) {
        // Write the accumulated errors/warnings to the report file, matching
        // legacy where a failed open still produces a .rpt containing the error
        // (report_writeErrorMsg). Without this the diagnostics would only reach
        // stderr and the .rpt would be absent.
        write_open_failure_report();
        if (!lenient_open_ || metadata_only_) {
            set_error(SWMM_ERR_PARSE, ctx_.errors.front().c_str());
            return SWMM_ERR_PARSE;
        }
        // Lenient open: keep the errors in ctx_.errors (queryable by the caller)
        // but do NOT fail — fall through so the engine reaches OPENED with all
        // parsed objects intact and editable. An editor/GUI can then load as
        // much of the model as parsed and surface the errors as diagnostics.
        // Running the model still requires a fresh, strict open.
    }

    // Metadata discovery stops before runtime plugin factories and all output
    // registration. Parsed authoring remains available through the public API.
    if (metadata_only_) {
        ctx_.state = EngineState::OPENED;
        perf::begin_process_model(this);
        return SWMM_OK;
    }

    // Phase 4: load plugins listed in [PLUGINS]
    if (!ctx_.plugin_specs.empty()) {
        plugins_.load_plugins(
            ctx_.plugin_specs,
            [this](const std::string& msg) { emit_warning(SWMM_ERR_PLUGIN, msg.c_str()); }, &ctx_);
    }

    // Explicit per-role writer choices are independent of the plugin catalogue.
    auto ioOption = [&](const char* key) -> std::string {
        auto it = ctx_.options.ext_options.find(key);
        return it == ctx_.options.ext_options.end() ? "" : it->second;
    };
    auto pluginChoice = [&](const char* key) {
        const auto id = ioOption(key);
        return !id.empty() && id != "BUILTIN";
    };
    const bool single = ioOption("IO_SINGLE_CONTAINER") == "YES";
    auto selectedWriter = [&](bool report) -> bool {
        const auto id = ioOption(report ? "IO_REPORT_WRITER" : "IO_OUTPUT_WRITER");
        if (id.empty() || id == "BUILTIN")
            return true;
        std::string target = ioOption(report ? "IO_REPORT_PATH" : "IO_OUTPUT_PATH");
        if (single) {
            target = ioOption("IO_OUTPUT_PATH");
            if (target.empty())
                target = ioOption("IO_REPORT_PATH");
        }
        return addSelectedWriter(report, id, target, inp_path ? inp_path : "");
    };
    if (!selectedWriter(false) || !selectedWriter(true)) {
        set_error(SWMM_ERR_PLUGIN,
                  "The selected output/report writer or destination is unavailable");
        return SWMM_ERR_PLUGIN;
    }
    // Native companions support the GUI's existing results and report readers.
    // Selected plugins use the authored destinations above, never these files.
    if (pluginChoice("IO_OUTPUT_WRITER") && !out_path_.empty()) {
        auto companion = io::utf8_path(inp_path ? inp_path : "");
        companion.replace_extension(".out");
        out_path_ = io::path_utf8(companion);
    }
    if (pluginChoice("IO_REPORT_WRITER") && !rpt_path_.empty()) {
        auto companion = io::utf8_path(inp_path ? inp_path : "");
        companion.replace_extension(".rpt");
        rpt_path_ = io::path_utf8(companion);
    }

    // Inject built-in output/report plugins when paths are configured.
    // These are registered AFTER user-defined [PLUGINS] so that user plugins
    // have the opportunity to override default output.
    if (!out_path_.empty()) {
        auto* op = new DefaultOutputPlugin(out_path_);
        op->initialize({}, nullptr);
        op->validate(ctx_);
        plugins_.add_output_plugin(op);
        binary_output_plugin_ = op;
    }
    if (!rpt_path_.empty()) {
        auto* rp = new DefaultReportPlugin(rpt_path_);
        rp->initialize({}, nullptr);
        rp->validate(ctx_);
        plugins_.add_report_plugin(rp);
    }

#ifdef OPENSWMM_HAS_2D
    // Inject built-in 2D HDF5 output plugin when [2D_OPTIONS] OUTPUT_FILE is set.
    // Mesh prep is deferred to start() because the mesh topology is not built
    // until SurfaceRouter2D::initialize() runs (called from SWMMEngine::initialize).
    {
        const std::string& of = surface_router_.options().output_file;
#ifndef OPENSWMM_HAS_2D_HDF5_OUTPUT
        // Built without the HDF5 results writer (OPENSWMM_2D_HDF5_OUTPUT=OFF,
        // e.g. WebAssembly): the run proceeds and 2D results stay readable
        // through the swmm_2d_* API.
        if (!of.empty()) {
            push_report_warning("[2D_OPTIONS] OUTPUT_FILE " + of +
                                    " ignored: this engine was "
                                    "built without the 2D HDF5 results writer; read 2D results "
                                    "through the swmm_2d_* API",
                                0);
        }
#else
        if (!of.empty()) {
            std::string resolved = of;
            // utf8_path/path_utf8, not fs::path(std::string)/.string(): the
            // [2D_OPTIONS] token and inp_path are UTF-8, and the narrow forms
            // decode/encode in the ANSI code page instead (issue #7).
            std::filesystem::path p = openswmm::io::utf8_path(of);
            if (p.is_relative() && inp_path && inp_path[0] != '\0') {
                resolved =
                    openswmm::io::path_utf8(openswmm::io::utf8_path(inp_path).parent_path() / p);
            }
            auto* op = new twoD::Default2DOutputPlugin(resolved);
            op->initialize({}, nullptr);
            op->validate(ctx_);
            plugins_.add_output_plugin(op);
            surface_output_plugin_ = op;
        }
#endif
    }
#endif

    // Wire solver-neutral state accessors so state-IO plugins can read/write
    // infiltration and groundwater state through SimulationContext alone.
    {
        runoff::RunoffSolver* runoff_ptr = &runoff_;
        groundwater::GWSolver* gw_ptr = &groundwater_;

        ctx_.state_accessors.get_channel_thermal_regions = [this]() {
            if (ctx_.options.quality_solver == QualitySolverKind::EULERIAN_ARD &&
                ard_.initialized())
                return ard_.thermalRegions();
            if (ctx_.options.quality_solver == QualitySolverKind::LAGRANGIAN && lard_.initialized())
                return lard_.thermalRegions(ctx_);
            std::vector<ChannelThermalRegion> out;
            if (!ctx_.options.heat_transport)
                return out;
            for (int link = 0; link < ctx_.n_links(); ++link)
                if (std::size_t(link) < ctx_.heat_state.link_temp.size() &&
                    ctx_.links.volume[link] > 0) {
                    out.push_back({link, 0, 0, 1, ctx_.links.volume[link] * .028316846592,
                                   ctx_.heat_state.link_temp[link]});
                    transport::heat::fillChannelThermalGeometry(ctx_, out.back());
                }
            return out;
        };
        ctx_.state_accessors.apply_channel_thermal_increments =
            [this](const std::vector<ChannelThermalIncrement>& updates) -> std::string {
            if (ctx_.options.quality_solver == QualitySolverKind::EULERIAN_ARD &&
                ard_.initialized())
                return ard_.applyThermalIncrements(ctx_, updates);
            if (ctx_.options.quality_solver == QualitySolverKind::LAGRANGIAN && lard_.initialized())
                return lard_.applyThermalIncrements(ctx_, updates);
            for (const auto& u : updates)
                if (u.link < 0 || std::size_t(u.link) >= ctx_.heat_state.link_temp.size() ||
                    u.region != 0 || !std::isfinite(u.celsius) ||
                    !std::isfinite(ctx_.heat_state.link_temp[u.link] + u.celsius))
                    return "Legacy thermal increment has an invalid channel region.";
            for (const auto& u : updates)
                ctx_.heat_state.link_temp[u.link] += u.celsius;
            return {};
        };
        ctx_.state_accessors.get_channel_species_regions = [this]() {
            if (ctx_.options.quality_solver == QualitySolverKind::EULERIAN_ARD &&
                ard_.initialized())
                return ard_.speciesRegions(ctx_);
            if (ctx_.options.quality_solver == QualitySolverKind::LAGRANGIAN && lard_.initialized())
                return lard_.speciesRegions(ctx_);
            std::vector<ChannelSpeciesRegion> out;
            if (!ctx_.options.heat_transport)
                return out;
            const int np = ctx_.n_pollutants(), age = ctx_.options.water_age ? np : -1,
                      temp = np + (age >= 0 ? 1 : 0);
            for (const auto& thermal : ctx_.state_accessors.get_channel_thermal_regions()) {
                ChannelSpeciesRegion region;
                region.link = thermal.link;
                region.region = thermal.region;
                region.begin = thermal.begin;
                region.end = thermal.end;
                region.volume = thermal.volume;
                region.concentration.assign(temp + 1, 0);
                for (int p = 0; p < np; ++p)
                    region.row_names.push_back(ctx_.pollutant_names.name_of(p));
                if (age >= 0)
                    region.row_names.emplace_back("__WATER_AGE__");
                region.row_names.emplace_back("__TEMPERATURE__");
                for (int p = 0; p < np; ++p) {
                    const auto k = std::size_t(thermal.link) * np + p;
                    if (k < ctx_.links.conc.size())
                        region.concentration[p] = ctx_.links.conc[k];
                }
                if (age >= 0 && std::size_t(thermal.link) < ctx_.water_age_state.link_age.size())
                    region.concentration[age] = ctx_.water_age_state.link_age[thermal.link];
                if (std::size_t(thermal.link) < ctx_.heat_state.link_temp.size())
                    region.concentration[temp] = ctx_.heat_state.link_temp[thermal.link];
                out.push_back(std::move(region));
            }
            return out;
        };
        ctx_.state_accessors.apply_channel_species_increments =
            [this](const std::vector<ChannelSpeciesIncrement>& updates) -> std::string {
            if (ctx_.options.quality_solver == QualitySolverKind::EULERIAN_ARD &&
                ard_.initialized())
                return ard_.applySpeciesIncrements(ctx_, updates);
            if (ctx_.options.quality_solver == QualitySolverKind::LAGRANGIAN && lard_.initialized())
                return lard_.applySpeciesIncrements(ctx_, updates);
            const int np = ctx_.n_pollutants(), age = ctx_.options.water_age ? np : -1,
                      temp = np + (age >= 0 ? 1 : 0), ns = temp + 1;
            for (const auto& u : updates) {
                if (u.link < 0 || u.link >= ctx_.n_links() || u.region != 0 ||
                    u.concentration_delta.size() != std::size_t(ns))
                    return "Legacy species increment has an invalid channel region or row count.";
                if (u.concentration_delta[temp] != 0)
                    return "Legacy species update cannot modify the temperature row.";
                for (int p = 0; p < np; ++p) {
                    const auto k = std::size_t(u.link) * np + p;
                    if (!std::isfinite(u.concentration_delta[p]) || k >= ctx_.links.conc.size() ||
                        !std::isfinite(ctx_.links.conc[k] + u.concentration_delta[p]) ||
                        ctx_.links.conc[k] + u.concentration_delta[p] < 0)
                        return "Legacy species increment is invalid or makes a pollutant mass negative.";
                }
                if (age >= 0) {
                    if (std::size_t(u.link) >= ctx_.water_age_state.link_age.size() ||
                        !std::isfinite(u.concentration_delta[age]) ||
                        !std::isfinite(ctx_.water_age_state.link_age[u.link] +
                                       u.concentration_delta[age]) ||
                        ctx_.water_age_state.link_age[u.link] + u.concentration_delta[age] < 0)
                        return "Legacy water-age increment is invalid.";
                }
            }
            for (const auto& u : updates) {
                for (int p = 0; p < np; ++p)
                    ctx_.links.conc[std::size_t(u.link) * np + p] += u.concentration_delta[p];
                if (age >= 0)
                    ctx_.water_age_state.link_age[u.link] += u.concentration_delta[age];
            }
            return {};
        };

        ctx_.state_accessors.has_fv_retained_dry_mass = [this]() {
            return quality_.hasFvRetainedDryMass();
        };
        ctx_.state_accessors.get_fv_dry_state = [this]() {
            return quality_.fvDryRestartState(ctx_);
        };
        ctx_.state_accessors.set_fv_dry_state = [this](const std::string& blob, bool apply) {
            const auto error = quality_.restoreFvDryRestart(ctx_, blob, apply);
            if (error.empty() && apply)
                router_.restoreFvClassicState(ctx_);
            return error;
        };
        ctx_.state_accessors.get_fv_retained_pollutant_mass = [this]() {
            return quality_.fvRetainedPollutantMass(ctx_);
        };
        ctx_.state_accessors.get_fv_retained_species_mass = [this]() {
            return quality_.fvRetainedSpeciesMass(ctx_);
        };
        ctx_.state_accessors.get_surface_state = [this]() { return nativeSurfaceState(); };
        ctx_.state_accessors.set_surface_state = [this](const std::string& blob, bool apply) {
            return applyNativeSurfaceState(blob, apply);
        };
        ctx_.state_accessors.get_snow_state = [this]() {
#ifdef OPENSWMM_HAS_2D
            const auto* mesh = surface_router_.isActive() ? &surface_router_.state().snow : nullptr;
#else
            const surface::MeshSnow* mesh = nullptr;
#endif
#ifdef OPENSWMM_HAS_2D
            if (const auto* source = completedSourceDriver(); source && source->snow().active()) {
                auto context = ctx_;
                auto snow = snow_.state();
                source->snow().exportAccepted(source->context(), context, snow);
                return surface::saveCombinedSnowCheckpoint(context, snow, mesh);
            }
#endif
            return surface::saveCombinedSnowCheckpoint(ctx_, snow_.state(), mesh);
        };
        ctx_.state_accessors.set_snow_state = [this](const std::string& bytes, bool apply) {
#ifdef OPENSWMM_HAS_2D
            auto* mesh = surface_router_.isActive() ? &surface_router_.state().snow : nullptr;
#else
            surface::MeshSnow* mesh = nullptr;
#endif
            return surface::restoreCombinedSnowCheckpoint(ctx_, snow_.state(), mesh, bytes, apply,
                                                          true);
        };
        ctx_.state_accessors.get_infil_state = [runoff_ptr](int i, int& model,
                                                            double* infil) -> bool {
            runoff_ptr->infil_get_state(i, model, infil);
            return true;
        };
        ctx_.state_accessors.set_infil_state = [runoff_ptr](int i, int model,
                                                            const double* infil) -> bool {
            runoff_ptr->infil_set_state(i, model, infil);
            return true;
        };
        ctx_.state_accessors.get_gw_state = [gw_ptr](int i, double& theta,
                                                     double& lower_depth) -> bool {
            const auto& gwa = gw_ptr->state();
            const auto ui = static_cast<std::size_t>(i);
            if (ui >= gwa.theta.size())
                return false;
            theta = gwa.theta[ui];
            lower_depth = ui < gwa.lower_depth.size() ? gwa.lower_depth[ui] : 0.0;
            return true;
        };
        ctx_.state_accessors.set_gw_state = [gw_ptr](int i, double theta,
                                                     double lower_depth) -> bool {
            auto& gwa = gw_ptr->state();
            const auto ui = static_cast<std::size_t>(i);
            if (ui >= gwa.theta.size())
                return false;
            gwa.theta[ui] = theta;
            if (ui < gwa.lower_depth.size())
                gwa.lower_depth[ui] = lower_depth;
            return true;
        };
    }

    // Inject the default state-IO plugin if no external one resolved during
    // [PLUGINS] processing. Coexist-with-fallback: external state plugins
    // win on read via can_read() in the C-API dispatch; the default handles
    // legacy formats and any unclaimed paths.
    {
        bool has_default_state_io = false;
        for (auto* sp : plugins_.state_io_plugins()) {
            if (dynamic_cast<DefaultStateIOPlugin*>(sp)) {
                has_default_state_io = true;
                break;
            }
        }
        if (!has_default_state_io) {
            auto* sp = new DefaultStateIOPlugin();
            sp->initialize({}, nullptr);
            sp->validate(ctx_);
            plugins_.add_state_io_plugin(sp);
        }
    }

    ctx_.state = EngineState::OPENED;
    try {
        if (std::any_of(ctx_.process_component_specs.begin(), ctx_.process_component_specs.end(),
                        components::foreign_component))
            process_component_host_ = std::make_unique<components::ProcessComponentHost>(
                this, ctx_, plugins_,
                io::path_utf8(io::utf8_path(inp_path ? inp_path : "").parent_path()));
    } catch (const std::exception& error) {
        set_error(SWMM_ERR_PLUGIN, error.what());
        return SWMM_ERR_PLUGIN;
    }
    perf::begin_process_model(this);
    return SWMM_OK;
}

// ============================================================================
// initialize()
// ============================================================================

#ifdef OPENSWMM_HAS_2D
int SWMMEngine::setSurfaceResultsFile(const char* path) noexcept {
    if (metadata_only_ || ctx_.state != EngineState::OPENED)
        return SWMM_ERR_WRONG_STATE;
    if (split_ && split_->role == SWMM_SPLIT_NETWORK)
        return SWMM_ERR_LIFECYCLE;
    if (!path || !path[0])
        return SWMM_ERR_BADPARAM;
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    try {
        if (!io::utf8_path(path).is_absolute())
            return SWMM_ERR_BADPARAM;
        std::string destination(path);
        if (!surface_output_plugin_) {
            auto writer = std::make_unique<twoD::Default2DOutputPlugin>(destination);
            writer->initialize({}, nullptr);
            writer->validate(ctx_);
            plugins_.add_output_plugin(writer.get());
            surface_output_plugin_ = writer.release();
        }
        surface_router_.options().output_file = destination;
        surface_output_plugin_->h5_path_ = std::move(destination);
        surface_output_plugin_->checkpoint_fresh_ =
            true; // exclusive creation, also for ordinary runs
        return SWMM_OK;
    } catch (const std::bad_alloc&) {
        return SWMM_ERR_MEMORY;
    } catch (const std::exception& error) {
        set_error(SWMM_ERR_BADPARAM, error.what());
        return SWMM_ERR_BADPARAM;
    }
#else
    return SWMM_ERR_PLUGIN;
#endif
}
#endif

int SWMMEngine::initialize() noexcept {
    if (metadata_only_) {
        set_error(
            SWMM_ERR_WRONG_STATE,
            "Metadata-only handles cannot initialize; close and open the model for simulation");
        return SWMM_ERR_WRONG_STATE;
    }
    // INITIALIZED is accepted so a caller can re-initialize before start()
    // (e.g. after adding control rules through the C API); every init_* step
    // rebuilds from ctx_ rather than appending, and ControlEngine::clearRules
    // guards the one known stacking hazard. Re-init after start()/end() still
    // requires a fresh open().
    if (ctx_.state != EngineState::OPENED && ctx_.state != EngineState::INITIALIZED) {
        set_error(SWMM_ERR_WRONG_STATE, "swmm_engine_initialize: must call open() first");
        return SWMM_ERR_WRONG_STATE;
    }
    // Programmatic finalize enters here without open(); file-based and repeated
    // initialization are already registered and this call is idempotent.
    perf::begin_process_model(this);
    if (!process_component_host_ &&
        std::any_of(ctx_.process_component_specs.begin(), ctx_.process_component_specs.end(),
                    components::foreign_component)) {
        set_error(SWMM_ERR_PLUGIN,
                  "Hosted process rows added after open require saving and reopening the model");
        return SWMM_ERR_PLUGIN;
    }

#ifndef OPENSWMM_HAS_2D
    if (!ctx_.reactions.subsurface_laws.empty()) {
        set_error(SWMM_ERR_PLUGIN, "REACTION_SUBSURFACE requires a 2D-enabled groundwater engine.");
        return SWMM_ERR_PLUGIN;
    }
    if (ctx_.options.heat_transport && ctx_.heat_config.sediment_exchange)
        for (int link = 0; link < ctx_.n_links(); ++link)
            if (transport::heat::sedimentFor(ctx_, HeatElement::link(link)).mesh_ground) {
                set_error(CFFI_ERR_BADPARAM,
                          "MESH_CONTACTS channel heat requires an engine with 2D routing support.");
                return CFFI_ERR_BADPARAM;
            }
#endif

    if (ctx_.options.quality_solver == QualitySolverKind::LAGRANGIAN &&
        std::any_of(ctx_.reactions.species_is_wall.begin(), ctx_.reactions.species_is_wall.end(),
                    [](uint8_t wall) { return wall != 0; })) {
        set_error(
            SWMM_ERR_BADPARAM,
            "LAGRANGIAN reaction transport does not support attached WALL species; use QUALITY_SOLVER LEGACY.");
        return SWMM_ERR_BADPARAM;
    }
    if (ctx_.reactions.has_subcatch_reactions() && ctx_.lid_usage.count() > 0 &&
        ctx_.reactions.lid_controls.empty()) {
        set_error(
            SWMM_ERR_BADPARAM,
            "[REACTION_SUBCATCHMENTS] wet-pool reactions require non-LID subcatchments; porous LID reaction transport is unsupported.");
        return SWMM_ERR_BADPARAM;
    }
    ctx_.refreshReportedSpecies();

    // Everything from here to init_modules() is the "state seeding" phase —
    // per-node/per-link loops over ctx_. Closed out just before init_modules(),
    // which is broken into its own four legs.
    const auto _pt_state0 = perf::now();

    // An edit in an opened model never reverses a conduit it makes adverse, and an editing host
    // may have undone the open's reversals: reverse them now, as the open of the saved model
    // would, so the run routes the model the file describes (#358). Before the link state is
    // seeded from each conduit's (reversed) initial flow and the solvers read the conduit ends;
    // nothing on a model as opened.
    input::reverse_adverse_conduits(ctx_);

    // Apply initial depths/flows from input (all defaults already in NodeData etc.)
    // reset_state() applies init_depth to depth/old_depth/head but volumes need
    // separate computation using node geometry tables.
    ctx_.reset_state();
    // These clocks belong to the engine rather than the context. A fresh
    // open/re-initialize must begin booking rain at elapsed time zero.
    old_runoff_time_ = new_runoff_time_ = 0.0;
    old_runoff_ms_ = new_runoff_ms_ = new_rule_time_ms_ = 0.0;
    prev_runoff_step_sec_ = 0.0;
    has_runoff_ = has_snow_ = false;

    // MIN_SURFAREA is a project OPTION, and the junction storage convention was
    // not reading it. Legacy keeps no junction storage at all (node_getVolume
    // returns fullVolume*(d/fd), and fullVolume is 0 for a plain junction);
    // this engine books it deliberately (plan §7B.6) at MIN_SURFAREA*fullDepth,
    // but took the 12.566 ft² COMPILE-TIME constant rather than the option. So
    // a deck asking for a smaller manhole got it honoured in the dynamic wave's
    // surface-area floor (DynamicWave.cpp:391) and nowhere else — and the FV
    // solver, whose node area IS this volume divided by full depth, could not
    // see the option at all: MIN_SURFAREA 0.01 and 12.566 produced byte-
    // identical FV output. On the SWASHES 1D chains, where the nodes are an
    // artifact of discretizing a continuous channel and the decks ask for 0.01,
    // that is 1257x the intended storage at every node.
    //
    // Setting full_volume here means node::getVolume takes its fullVolume > 0
    // branch everywhere, so the mass balance, the dynamic wave and the FV mesh
    // all read ONE number. Default is unchanged: min_surf_area defaults to 0,
    // meaning "use the constant".
    {
        const double ucf_len =
            ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units))];
        const double min_sa = (ctx_.options.min_surf_area > 0.0)
                                  ? ctx_.options.min_surf_area / (ucf_len * ucf_len)
                                  : constants::MIN_SURFAREA;
        for (int i = 0; i < ctx_.n_nodes(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (!std::isfinite(ctx_.nodes.storage_area[ui]) || ctx_.nodes.storage_area[ui] < 0.0 ||
                !std::isfinite(ctx_.nodes.storage_area[ui] * ctx_.nodes.full_depth[ui])) {
                set_error(
                    SWMM_ERR_BADPARAM,
                    "Junction StorageArea and chamber capacity must be finite and nonnegative");
                return SWMM_ERR_BADPARAM;
            }
            if (ctx_.nodes.storage_area[ui] > 0.0) {
                if (ctx_.nodes.type[ui] != NodeType::JUNCTION || ctx_.nodes.is_virtual[ui] ||
                    ctx_.nodes.is_inlet[ui] ||
                    ctx_.options.routing_model == RoutingModel::KINWAVE ||
                    ctx_.options.routing_model == RoutingModel::STEADY) {
                    set_error(
                        SWMM_ERR_BADPARAM,
                        "Junction StorageArea requires an ordinary junction and DYNWAVE or supported FV routing");
                    return SWMM_ERR_BADPARAM;
                }
                if (ctx_.options.routing_model == RoutingModel::DYNWAVE &&
                    ctx_.options.surcharge_method ==
                        static_cast<int>(dynwave::SurchargeMethod::DYNAMIC_SLOT)) {
                    set_error(
                        SWMM_ERR_BADPARAM,
                        "Junction StorageArea is not qualified with DYNAMIC_SLOT; use EXTRAN or SLOT");
                    return SWMM_ERR_BADPARAM;
                }
                if (ctx_.options.routing_model == RoutingModel::FV &&
                    ctx_.nodes.sur_depth[ui] > 0.0) {
                    set_error(
                        SWMM_ERR_BADPARAM,
                        "FV junction StorageArea does not support above-rim pressure allowance; use DYNWAVE or set SurDepth to zero");
                    return SWMM_ERR_BADPARAM;
                }
                ctx_.nodes.full_volume[ui] =
                    ctx_.nodes.storage_area[ui] * ctx_.nodes.full_depth[ui];
                continue;
            }
            if (ctx_.nodes.type[ui] == NodeType::STORAGE)
                continue;
            const double fd = ctx_.nodes.full_depth[ui];
            if (fd > 0.0 && !(ctx_.nodes.full_volume[ui] > 0.0))
                ctx_.nodes.full_volume[ui] = min_sa * fd;
        }
    }

    lidnode::validate(ctx_);
    if (!ctx_.errors.empty()) {
        set_error(CFFI_ERR_BADPARAM, ctx_.errors.back().c_str());
        return CFFI_ERR_BADPARAM;
    }
    lidnode::initialize(ctx_);
    if (!ctx_.errors.empty()) {
        set_error(CFFI_ERR_BADPARAM, ctx_.errors.back().c_str());
        return CFFI_ERR_BADPARAM;
    }

    // Compute initial volumes from init_depth (matching legacy node_initState)
    for (int i = 0; i < ctx_.n_nodes(); ++i) {
        auto ui = static_cast<std::size_t>(i);
        double d = ctx_.nodes.init_depth[ui];
        if (lidnode::active(ctx_, i)) {
            d = std::max(
                d, node::getDepth(ctx_.nodes, i, ctx_.nodes.volume[ui], &ctx_.tables,
                                  ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units)),
                                  &ctx_.node_subtypes));
            ctx_.nodes.depth[ui] = ctx_.nodes.old_depth[ui] = d;
            ctx_.nodes.head[ui] = ctx_.nodes.invert_elev[ui] + d;
        }
        if (d > 0.0) {
            double vol = node::getVolume(
                ctx_.nodes, i, d, &ctx_.tables,
                ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units)), &ctx_.node_subtypes);
            ctx_.nodes.volume[ui] = vol;
            ctx_.nodes.old_volume[ui] = vol;
        }
        // Compute full volume for surcharge detection
        double fd = ctx_.nodes.full_depth[ui];
        if (fd > 0.0) {
            ctx_.nodes.full_volume[ui] = node::getVolume(
                ctx_.nodes, i, fd, &ctx_.tables,
                ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units)), &ctx_.node_subtypes);
        }
        // Code review CON-01: a storage unit that starts above its full depth
        // booked the storage-curve volume at that depth, which no later step
        // keeps once full_volume caps node::getVolume. Legacy node_initState
        // books the full volume. With ALLOW_PONDING the curve above the rim
        // stands for the unit's pond, and the 2D-coupled exchange tanks rely on
        // that reading, so the cap applies to a closed unit only.
        if (ctx_.nodes.type[ui] == NodeType::STORAGE && !ctx_.options.allow_ponding && fd > 0.0 &&
            d > fd && ctx_.nodes.full_volume[ui] > 0.0) {
            ctx_.nodes.volume[ui] = ctx_.nodes.full_volume[ui];
            ctx_.nodes.old_volume[ui] = ctx_.nodes.full_volume[ui];
        }
    }

    // Legacy-convention full volume (NodeData::rpt_full_volume, legacy
    // Node.fullVolume): 0 for plain junctions/outfalls/dividers, the curve
    // volume for storage, pump wet-well xMax set in the loop below. The
    // dynamic wave books node volume in this convention; full_volume keeps
    // MIN_SURFAREA*fullDepth for the FV mesh's node area.
    for (int i = 0; i < ctx_.n_nodes(); ++i) {
        auto ui = static_cast<std::size_t>(i);
        ctx_.nodes.rpt_full_volume[ui] =
            (ctx_.nodes.type[ui] == NodeType::STORAGE || ctx_.nodes.storage_area[ui] > 0.0)
                ? ctx_.nodes.full_volume[ui]
                : 0.0;
    }

    // Type-1 (volume-controlled) pumps: the inlet junction acts as a wet well
    // whose full volume is the pump curve's maximum volume. Legacy pump_validate
    // (link.c) overrides the inlet node's fullVolume with the curve's xMax; the
    // refactored engine otherwise leaves it at MIN_SURFAREA*fullDepth, which
    // undersizes the volume->flow lookup and makes the pump run on a lower curve
    // segment (e.g. extran6 pump 90011 ran at 10 cfs instead of 20). Run AFTER
    // the full_volume loop above so the max() override survives.
    {
        const int us = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
        const double ucf_vol = ucf::Ucf[ucf::VOLUME][us];
        for (int j = 0; j < ctx_.n_links(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx_.links.type[uj] != LinkType::PUMP)
                continue;
            const int pr = ctx_.link_subtypes.pump_row(j);
            int ci = (pr >= 0) ? ctx_.link_subtypes.pumps.curve[static_cast<std::size_t>(pr)] : -1;
            if (ci < 0 || ci >= static_cast<int>(ctx_.tables.tables.size()))
                continue;
            const auto& tbl = ctx_.tables.tables[static_cast<std::size_t>(ci)];
            if (tbl.type != TableType::CURVE_PUMP1)
                continue;
            int n1 = ctx_.links.node1[uj];
            if (n1 < 0)
                continue;
            auto un1 = static_cast<std::size_t>(n1);
            if (ctx_.nodes.type[un1] == NodeType::STORAGE || ctx_.nodes.storage_area[un1] > 0.0)
                continue;
            // xMax = largest volume on the pump curve (legacy Pump.xMax). The
            // file-backed x_max field is unset for inline [CURVES], so read the
            // in-memory x points directly.
            double xmax = tbl.x_max;
            if (xmax <= 0.0 && !tbl.x.empty())
                xmax = *std::max_element(tbl.x.begin(), tbl.x.end());
            double xmax_internal = xmax / ucf_vol;
            ctx_.nodes.full_volume[un1] = std::max(ctx_.nodes.full_volume[un1], xmax_internal);
            // Legacy reports the pump wet-well's volume from this xMax.
            ctx_.nodes.rpt_full_volume[un1] =
                std::max(ctx_.nodes.rpt_full_volume[un1], xmax_internal);
            // The initial volume/old_volume loop above ran BEFORE this xMax
            // override, so it sized the wet well with the MIN_SURFAREA fallback
            // (full_volume was still 0). Legacy sets fullVolume in pump_validate
            // BEFORE node_initState computes oldVolume, so recompute the inlet's
            // initial volume here with the corrected full_volume — otherwise the
            // Type-1 pump's getMaxOutflow cap (inflow + oldVolume/dt) uses an
            // undersized oldVolume and under-pumps at startup (extran6: cap 1.34
            // vs legacy 3.0), seeding a wet-well surcharge instability.
            double d0 = ctx_.nodes.init_depth[un1];
            if (d0 > 0.0) {
                double v0 =
                    node::getVolume(ctx_.nodes, n1, d0, &ctx_.tables, us, &ctx_.node_subtypes);
                ctx_.nodes.volume[un1] = v0;
                ctx_.nodes.old_volume[un1] = v0;
            }
        }
    }

    // The dynamic wave books non-storage node volume in the legacy
    // convention (NodeData::rpt_full_volume), so seed its initial volume the
    // way legacy node_initState does: fullVolume * (initDepth / fullDepth) —
    // 0 for a plain junction, the wet-well share for a Type-1 pump inlet.
    // Kinematic wave and steady flow start the same way in legacy; the
    // MIN_SURFAREA volume a junction's InitDepth otherwise became changed its
    // outlet conduit's flow from the first step (benchmarks
    // 193-h-h-si-units-elements). FV keeps full_volume as its node area and
    // has no legacy start to follow.
    if (ctx_.options.routing_model != RoutingModel::FV) {
        for (int i = 0; i < ctx_.n_nodes(); ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ctx_.nodes.type[ui] == NodeType::STORAGE)
                continue;
            const double fd = ctx_.nodes.full_depth[ui];
            const double d0 = ctx_.nodes.init_depth[ui];
            const double v0 =
                (fd > 0.0 && d0 > 0.0) ? ctx_.nodes.rpt_full_volume[ui] * (d0 / fd) : 0.0;
            ctx_.nodes.volume[ui] = v0;
            ctx_.nodes.old_volume[ui] = v0;
        }
    }

    // Apply q0 to link flow and compute initial conduit depth (Gap #43)
    // Cache the translated batch cross-section code for every conduit BEFORE
    // the initial-state loops below. buildXSectParams()/getAofY() dispatch on
    // links.xsect_batch_shape, which is otherwise not populated until
    // routing_init() inside init_modules() — i.e. AFTER these loops. Without
    // this, getAofY() returned 0 (DUMMY shape) here, so the q0 (fix-#6) and
    // backwater (fix-#10) initial-volume calculations silently produced zero
    // storage (e.g. extran2's fixed-outfall backwater, extran8a's q0 conduits),
    // re-creating that water during step 1 as a false continuity error.
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx_.links.type[uj] != LinkType::CONDUIT)
            continue;
        ctx_.links.xsect_batch_shape[uj] = link::translateShape(ctx_.links.xsect_shape[uj]);
    }

    // Lengthen the conduits and re-derive their conveyance BEFORE the initial
    // state is built. Legacy does both in conduit_validate (link.c:1107-1140),
    // i.e. before link_initState solves each q0 conduit's normal depth — and a
    // lengthened conduit's beta carries the rounding of an algebraic identity,
    // PHI*sqrt(S/f)/(n/sqrt(f)), that is one ULP away from the unlengthened
    // PHI*sqrt(S)/n. Running it only in Router::init (inside init_modules,
    // after these loops) seeded 405-h-h-elements' junction 83 one ULP off and
    // split the network at its very first routing step. Router::init still
    // calls it; the routine is idempotent.
    {
        RouteModel rm0 = RouteModel::DYNWAVE;
        if (ctx_.options.routing_model == RoutingModel::KINWAVE)
            rm0 = RouteModel::KINWAVE;
        else if (ctx_.options.routing_model == RoutingModel::STEADY)
            rm0 = RouteModel::STEADY;
        else if (ctx_.options.routing_model == RoutingModel::FV)
            rm0 = RouteModel::FV;
        applyConduitLengthening(ctx_, rm0);
    }

    // Matches legacy link_initState / conduit_initState in link.c:
    //   Link[j].oldFlow = Link[j].newFlow = q0
    //   conduit: newDepth = oldDepth = link_getYnorm(j, q0/barrels)
    // legacy link_initState (link.c:529) seeds timeLastSet with StartDate —
    // the start DATE, midnight of the first day, not the start date-time.
    // v6 left it at 0.0 (the SWMM epoch), so a TIMEOPEN / TIMECLOSED premise
    // read ~32000 days at the first rule evaluation and fired immediately:
    // `timeoff`'s RULE PIDFORORIFICE closed conduit 1570E on the first step
    // instead of an hour in.
    const double start_date0 = std::floor(ctx_.options.start_date);
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        double q0 = ctx_.links.q0[uj];
        ctx_.links.flow[uj] = q0;
        ctx_.links.old_flow[uj] = q0;
        ctx_.links.time_last_set[uj] = start_date0;
        if (ctx_.links.type[uj] == LinkType::CONDUIT && q0 != 0.0) {
            const int cr = ctx_.link_subtypes.conduit_row(j);
            const auto& CD = ctx_.link_subtypes.conduits;
            XSectParams xs =
                link::buildXSectParams(ctx_.links, uj, &ctx_.transect_tables, &ctx_.cheb_sections);
            int barrels = (cr >= 0) ? CD.barrels[static_cast<std::size_t>(cr)] : 1;
            double q_per_barrel = std::fabs(q0) / std::max(barrels, 1);
            double beta = (cr >= 0) ? CD.beta[static_cast<std::size_t>(cr)] : 0.0;
            double q_max = (cr >= 0) ? CD.q_max[static_cast<std::size_t>(cr)] : -1.0;
            double y = link::getDepthFromFlow(xs, beta, q_per_barrel, q_max);
            ctx_.links.depth[uj] = y;
            ctx_.links.old_depth[uj] = y;
            // Initial conduit storage volume = area(y) * length * barrels,
            // matching legacy flowrout.c (Link.newVolume = Conduit.a1 * length
            // * barrels). Without this the routing mass-balance "Initial Stored
            // Volume" omitted conduits that start with flow (e.g. extran8a
            // q0=20), producing a large false continuity error (-22%).
            // legacy flowrout.c:507 books a conduit's initial volume over
            // link_getLength(i) — the ROUTING length (an IRREGULAR section's
            // flood-plain length, not its authored main-channel length).
            // Under IGNORE_ROUTING swmm_start never calls routing_open
            // (swmm5.c:743), so the conduit keeps link_initState's volume of
            // 0 beside its normal depth; booked here, the volume stayed in the
            // system storage at every report (benchmarks 3525-nodes, 12 ft3).
            if (!ctx_.options.ignore_routing) {
                double len = (cr >= 0) ? CD.true_length[static_cast<std::size_t>(cr)] : 0.0;
                double vol = xsect::getAofY(xs, y) * len * barrels;
                ctx_.links.volume[uj] = vol;
                ctx_.links.old_volume[uj] = vol;
            }
        }
    }

    // Legacy flowrout_init runs initNodeDepths (with the outfall depths) and
    // initLinkDepths for dynamic wave only; kinematic-wave and steady models
    // start with dry junctions and empty flowless conduits. Run for them, the
    // junction depth fed the first kinematic-wave step a volume drain legacy
    // does not have (benchmarks 193-h-h-si-units-elements). FV keeps the
    // DW-class start. Under IGNORE_ROUTING flowrout_init never runs, so no
    // junction or outfall depth is seeded from the links.
    const bool dw_class_init =
        !ctx_.options.ignore_routing && (ctx_.options.routing_model == RoutingModel::DYNWAVE ||
                                         ctx_.options.routing_model == RoutingModel::FV);

    // initNodeDepths (legacy flowrout.c): seed each non-storage / non-outfall
    // junction's initial depth from the AVERAGE of its connecting links' flow
    // depths (y = link.depth + offset1), so a node on a q0 conduit inherits that
    // conduit's normal depth. Without this the junction starts dry (at invert)
    // while the conduit starts with q0 flow, so there is zero head gradient and
    // the q0 flow COLLAPSES in the first routing step — extran8a's chain
    // 10081/10082 dropped 20→0 cfs and the inflow backed up and flooded
    // (continuity +23.8%). User-supplied initial depths and storage / outfall
    // boundary depths are preserved (set below). Must run AFTER the q0 loop
    // (which sets link depths) and BEFORE the q0=0 backwater fill (which reads
    // node depths).
    if (dw_class_init) {
        const int us = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
        const int nn = ctx_.n_nodes();
        std::vector<double> acc(static_cast<std::size_t>(nn), 0.0);
        std::vector<int> cnt(static_cast<std::size_t>(nn), 0);
        for (int j = 0; j < ctx_.n_links(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            double ld = ctx_.links.depth[uj];
            double y = (ld > constants::FUDGE) ? ld + ctx_.links.offset1[uj] : 0.0;
            int n1 = ctx_.links.node1[uj];
            int n2 = ctx_.links.node2[uj];
            if (n1 >= 0) {
                acc[static_cast<std::size_t>(n1)] += y;
                ++cnt[static_cast<std::size_t>(n1)];
            }
            if (n2 >= 0) {
                acc[static_cast<std::size_t>(n2)] += y;
                ++cnt[static_cast<std::size_t>(n2)];
            }
        }
        for (int i = 0; i < nn; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ctx_.nodes.type[ui] == NodeType::OUTFALL)
                continue;
            if (ctx_.nodes.type[ui] == NodeType::STORAGE)
                continue;
            if (ctx_.nodes.init_depth[ui] > 0.0)
                continue; // user-supplied depth
            if (cnt[ui] <= 0)
                continue;
            double y = acc[ui] / static_cast<double>(cnt[ui]);
            if (y <= 0.0)
                continue;
            ctx_.nodes.depth[ui] = y;
            ctx_.nodes.old_depth[ui] = y;
            ctx_.nodes.head[ui] = ctx_.nodes.invert_elev[ui] + y;
            // Legacy node_getVolume(i, newDepth): fullVolume * (depth /
            // fullDepth), 0 for a junction — the dynamic wave books volume
            // in that convention (rpt_full_volume); FV keeps its own.
            double vol;
            if (ctx_.options.routing_model == RoutingModel::DYNWAVE) {
                const double fd = ctx_.nodes.full_depth[ui];
                vol = (fd > 0.0) ? ctx_.nodes.rpt_full_volume[ui] * (y / fd) : 0.0;
            } else {
                vol = node::getVolume(ctx_.nodes, i, y, &ctx_.tables, us);
            }
            ctx_.nodes.volume[ui] = vol;
            ctx_.nodes.old_volume[ui] = vol;
        }
    }

    // Set outfall-node boundary depths (legacy link_setOutfallDepth), then
    // backfill each remaining conduit's initial depth to the average of its
    // end-node depths (legacy initLinkDepths in flowrout.c). Conduits sitting
    // below a fixed/tidal outfall stage thereby start with their standing
    // backwater counted as INITIAL stored volume, instead of that water being
    // created during the first routing step and showing up as a continuity
    // error (e.g. extran2's fixed 94.4 ft outfall backs ~1.57 ac-ft into the
    // downstream trapezoidal channels).
    // Every outfall type, as legacy link_setOutfallDepth at flowrout_init
    // does (NewRoutingTime = 0): FIXED at its stage, TIDAL at the curve's
    // first x, TIMESERIES at the start date, FREE / NORMAL from the q0
    // flow's normal / critical depth. Only the FIXED ones were seeded, so a
    // TIDAL outfall's conduit started at FUDGE depth instead of half the
    // tide's depth, and its aOld carried that into dq3 on the first step
    // (routing-outfall-tidal, routing-outfall-timeseries). Legacy calls it
    // per LINK, so only an outfall some link names in that per-link choice
    // of end gets a depth (buildOutfallLinkMap); the others stay at 0.
    if (dw_class_init) {
        outfall::buildOutfallLinkMap(ctx_);
        outfall::setAllOutfallDepths(ctx_, 0.0);
        // Virtual junctions take the surface between their real neighbors. The
        // post-parse pass saw every outfall dry (its stage is set just above),
        // so a chain ending at a FIXED outfall started as a wedge tapering to
        // the outfall invert; under INERTIAL_DAMPING NONE the stage landing on
        // that dry end flooded the SWASHES bend chain's first junction at
        // 718 CMS on a 2.5 CMS inflow (#227). Re-seed now, before the conduits
        // take their depths from the node depths below.
        input::seed_virtual_junction_heads(ctx_);
        for (int j = 0; j < ctx_.n_links(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx_.links.type[uj] != LinkType::CONDUIT)
                continue;
            if (ctx_.links.q0[uj] != 0.0)
                continue; // q0 conduits already at normal depth
            double yfull = ctx_.links.xsect_y_full[uj];
            int n1 = ctx_.links.node1[uj];
            int n2 = ctx_.links.node2[uj];
            if (n1 < 0 || n2 < 0)
                continue;
            // The end depths come from the heads the first dynamic-wave step reads
            // (computeDepthsAndWidths): a LID node's port head, not its reported
            // depth. A Richards node reports the depth of its stack while its port
            // sits in unsaturated media, so a conduit seeded from the reported
            // depth opened holding water the first step found absent, and the
            // LID node was credited the difference (issue #294).
            double y1 = std::clamp(lidnode::portDepth(ctx_, n1, ctx_.links.offset1[uj]) -
                                       ctx_.links.offset1[uj],
                                   0.0, yfull);
            double y2 = std::clamp(lidnode::portDepth(ctx_, n2, ctx_.links.offset2[uj]) -
                                       ctx_.links.offset2[uj],
                                   0.0, yfull);
            double y = std::max(0.5 * (y1 + y2), constants::FUDGE);
            ctx_.links.depth[uj] = y;
            ctx_.links.old_depth[uj] = y;
            XSectParams xs =
                link::buildXSectParams(ctx_.links, uj, &ctx_.transect_tables, &ctx_.cheb_sections);
            const int cr = ctx_.link_subtypes.conduit_row(j);
            const auto& CD = ctx_.link_subtypes.conduits;
            int barrels = std::max((cr >= 0) ? CD.barrels[static_cast<std::size_t>(cr)] : 1, 1);
            double len = (cr >= 0) ? CD.true_length[static_cast<std::size_t>(cr)] : 0.0;
            double vol = xsect::getAofY(xs, y) * len * barrels;
            ctx_.links.volume[uj] = vol;
            ctx_.links.old_volume[uj] = vol;
        }
    }

    // ── USE HOTSTART: load saved routing state from a hot-start file ──
    // Legacy SWMM applies the hotstart in routing_open(), OVERRIDING the q0 /
    // initLinkDepths initial state with the saved node depths and link flows.
    // The refactored CLI previously never consumed ctx.files.hotstart_use_path
    // at all, so a continuation run (extran8b USEing the file extran8a SAVEd)
    // started cold from q0 (Initial Stored Volume 0.993) instead of the
    // hot-started state legacy loads (1.396). Apply it here — AFTER the q0 /
    // backwater init loops (which it overrides) and BEFORE init_modules() so the
    // DW solver seeds area_mid_ from the hot-started link depths, and before the
    // old_net_inflow seeding below (which reads the hot-started link flows).
    bool hotstart_loaded = false;
    const std::string& hs_path = !ctx_.files.hotstart_use_path.absolute.empty()
                                     ? ctx_.files.hotstart_use_path.absolute
                                     : ctx_.files.hotstart_use_path.original;
    const bool lid_restart =
        std::any_of(ctx_.node_subtypes.storages.lid.begin(), ctx_.node_subtypes.storages.lid.end(),
                    [](const auto& c) { return c.control >= 0; });
    // [RESTART] SOURCE_FILE: a record holds native hot start bytes, so it takes
    // the native USE HOTSTART path below with the decoded file.
    if (const auto error = validateRestartSpec(); !error.empty()) {
        set_error(CFFI_ERR_HOTSTART, error.c_str());
        return CFFI_ERR_HOTSTART;
    }
    std::unique_ptr<HotStartFile> restart_hs;
    if (!ctx_.restart.source_file.empty()) {
        if (const auto error = restoreRestartSource(restart_hs); !error.empty()) {
            set_error(CFFI_ERR_HOTSTART, error.c_str());
            return CFFI_ERR_HOTSTART;
        }
    }
    // A USE HOTSTART file that cannot be opened is legacy's ERROR 331 (iface.c
    // openHotstartFile1), in the report as well as through the API.
    if (!restart_hs && !ctx_.files.hotstart_use_path.empty()) {
        if (std::FILE* probe = openswmm::io::fopen_utf8(hs_path, "rb"))
            std::fclose(probe);
        else {
            set_error(CFFI_ERR_HOTSTART,
                      format_error(ERR_HOTSTART_FILE, hs_path, "(USE HOTSTART)").c_str());
            return CFFI_ERR_HOTSTART;
        }
    }
    const bool hs_native = restart_hs || (!ctx_.files.hotstart_use_path.empty() &&
                                          HotStartManager::is_native_file(hs_path));
    std::unique_ptr<HotStartFile> deferred_hotstart;
    bool full_engine_restore = false;
    hotstart_deferred_ = false;
    if (restart_hs || !ctx_.files.hotstart_use_path.empty()) {
        int rc = 0;
        if (hs_native) {
            std::unique_ptr<HotStartFile> hs(restart_hs ? restart_hs.release()
                                                        : HotStartManager::open(hs_path));
            if (!hs) {
                rc = 1;
            } else if (!hs->engine_checkpoint.empty()) {
                if (!pending_hotstart_checkpoint_.empty()) {
                    set_error(CFFI_ERR_HOTSTART,
                              "USE HOTSTART: more than one full engine checkpoint was supplied");
                    return CFFI_ERR_HOTSTART;
                }
                pending_hotstart_checkpoint_ = hs->engine_checkpoint;
                full_engine_restore = true;
            } else {
                // Node LIDs too: their cells exist since lidnode::initialize
                // and init_modules() leaves them alone, while the 2D router,
                // the aquifer, infiltration and groundwater are only built
                // there (an earlier apply dropped them without a word).
                deferred_hotstart = std::move(hs);
                hotstart_deferred_ = true;
            }
        } else {
            if (lid_restart)
                ctx_.warnings.push_back("USE HOTSTART: '" + hs_path +
                                        "' is a legacy SWMM5 file, which carries no LID state; "
                                        "LID units start from their initial conditions.");
            // The runoff section is held until init_modules() has built the
            // hydrology and quality state it restores (legacy readRunoff runs
            // after subcatch_initState for the same reason).
            rc = HotStartManager::apply_legacy_routing(
                hs_path, ctx_, [this](const std::string& m) { ctx_.warnings.push_back(m); },
                &hotstart_runoff_, &hotstart_species_);
        }
        if (rc != 0) {
            // A legacy file whose header the model cannot use is legacy's
            // ERROR 333 (hotstart.c initializeFromHotstartFile), and one whose
            // records end early is ERROR 335 (readDouble), in the report as
            // well as through the API; the reader's reason follows the code.
            const std::string why = HotStartManager::last_io_error();
            const std::string detail = "(USE HOTSTART: " + why + ")";
            const std::string msg = rc == 3   ? format_error(ERR_HOTSTART_COMPAT, "", detail)
                                    : rc == 4 ? format_error(ERR_HOTSTART_READ, "", detail)
                                              : "USE HOTSTART: " + why;
            set_error(CFFI_ERR_HOTSTART, msg.c_str());
            return CFFI_ERR_HOTSTART;
        }
        hotstart_loaded = !deferred_hotstart;
        if (!full_engine_restore && !deferred_hotstart) {
            // Recompute derived state from the applied depths/flows so continuity,
            // the area_mid_ seeding in init_modules(), and the old_net_inflow seeding
            // below all start from the hot-started state (legacy initNodes / initLinks).
            // Node volume follows legacy initNodes in the convention the
            // tree routers and the dynamic wave book it in (as the fresh start
            // above does): ponded water above full depth, else fullVolume *
            // (depth / fullDepth) — 0 for a plain junction or outfall. The
            // MIN_SURFAREA volume an outfall's restored depth otherwise became
            // was never drained, so the outfall reported it as flooding every
            // step and quality routing lost it (benchmarks wq-extran1). FV
            // keeps full_volume as its node area.
            const int us_hs = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
            const bool legacy_volume = ctx_.options.routing_model != RoutingModel::FV;
            for (int i = 0; i < ctx_.n_nodes(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                double y = ctx_.nodes.depth[ui];
                ctx_.nodes.old_depth[ui] = y;
                ctx_.nodes.head[ui] = ctx_.nodes.invert_elev[ui] + y;
                const double fd = ctx_.nodes.full_depth[ui];
                double vol;
                if (legacy_volume && ctx_.options.allow_ponding &&
                    ctx_.nodes.ponded_area[ui] > 0.0 && y > fd)
                    vol = ctx_.nodes.rpt_full_volume[ui] + (y - fd) * ctx_.nodes.ponded_area[ui];
                else if (legacy_volume && ctx_.nodes.type[ui] != NodeType::STORAGE &&
                         ctx_.nodes.storage_area[ui] <= 0.0)
                    vol = (fd > 0.0) ? ctx_.nodes.rpt_full_volume[ui] * (y / fd) : 0.0;
                else
                    vol =
                        node::getVolume(ctx_.nodes, i, y, &ctx_.tables, us_hs, &ctx_.node_subtypes);
                ctx_.nodes.volume[ui] = vol;
                ctx_.nodes.old_volume[ui] = vol;
            }
            for (int j = 0; j < ctx_.n_links(); ++j) {
                auto uj = static_cast<std::size_t>(j);
                ctx_.links.old_flow[uj] = ctx_.links.flow[uj];
                if (ctx_.links.type[uj] == LinkType::CONDUIT) {
                    double y = ctx_.links.depth[uj];
                    ctx_.links.old_depth[uj] = y;
                    XSectParams xs = link::buildXSectParams(ctx_.links, uj, &ctx_.transect_tables,
                                                            &ctx_.cheb_sections);
                    const int cr = ctx_.link_subtypes.conduit_row(j);
                    const auto& CD = ctx_.link_subtypes.conduits;
                    int barrels =
                        std::max((cr >= 0) ? CD.barrels[static_cast<std::size_t>(cr)] : 1, 1);
                    double len = (cr >= 0) ? CD.true_length[static_cast<std::size_t>(cr)] : 0.0;
                    double vol = xsect::getAofY(xs, y) * len * barrels;
                    ctx_.links.volume[uj] = vol;
                    ctx_.links.old_volume[uj] = vol;
                }
            }
        }
    }
    // Initialize output timer + legacy-parity ms clocks
    ctx_.current_date = ctx_.options.start_date;
    ctx_.current_time = 0.0;
    ctx_.elapsed_ms = 0.0; // legacy NewRoutingTime (swmm5.c:720)
    ctx_.old_elapsed_ms = 0.0;
    // Legacy swmm5.c:721 — ReportTime = 1000 * (double)ReportStep
    ctx_.next_report_ms = 1000.0 * ctx_.options.report_step;
    new_rule_time_ms_ = 0.0; // legacy NewRuleTime (routing.c:131)

    if (perf::enabled())
        perf::sec_init_state += perf::since(_pt_state0);

    // Initialize all computational modules (batch SoA setup)
    init_modules();

#ifdef OPENSWMM_HAS_2D
    if (surface_router_.isActive() &&
        std::any_of(ctx_.reactions.lid.subcatchments.begin(),
                    ctx_.reactions.lid.subcatchments.end(), [](auto v) { return v != 0; }))
        ctx_.errors.push_back(
            "Reactive conventional LIDs require ordinary runoff ownership; 2D source-owner species receipts are not implemented.");
#endif
    // A mesh the finite-volume solver cannot build is a fatal model error, not
    // a warning: there is no fallback routing, so continuing would produce a
    // plausible-looking report describing a network that never moved water.
    if (!ctx_.errors.empty()) {
        set_error(SWMM_ERR_PARSE, ctx_.errors.front().c_str());
        return SWMM_ERR_PARSE;
    }

    // Seed node inflow/outflow from the initial link flows so the FIRST
    // routing step's trapezoidal node-continuity term reads the correct
    // old_net_inflow. The per-step save_state() (called before the first
    // stepRouting) records old_net_inflow = inflow - outflow; legacy gets the
    // matching value because initNodes (flowrout.c:461-473) distributes each
    // link's initial flow to its end nodes and node_setOldHydState then stores
    // oldNetInflow = inflow - outflow. Without this a node draining a conduit
    // that starts with flow (q0 != 0, e.g. extran8a node 30081 with 20 cfs out
    // via conduit 10081) began step 0 with old_net_inflow = 0 instead of -20,
    // biasing dV = 0.5*(old_net_inflow + dQ)*dt and the first-step depth by
    // ~0.01 ft, seeding a slowly-decaying ~0.09 cfs startup transient. The DW
    // per-step initNodeStates zeroes inflow before re-accumulating, so this
    // seed is consumed only by the step-0 save_state and never double-counted.
    // Faithful port of legacy initNodes (flowrout.c:440-473): each node's
    // initial inflow is SEEDED with its lateral flow (line 443
    // `Node[i].inflow = Node[i].newLatFlow`) before the link flows are
    // distributed. For a cold start nodes.lat_flow is still 0 here (lateral
    // inflows are not assembled until stepping), so this term vanishes and the
    // result is identical to the link-only seeding. For a USE HOTSTART run,
    // apply_legacy_routing loaded the saved newLatFlow into nodes.lat_flow
    // (e.g. extran8b node 30081 = +20 cfs, balancing its q0=20 drain conduit
    // 10081), exactly as legacy readRouting sets Node[].newLatFlow before
    // initNodes folds it in. Omitting it left node 30081 at
    // old_net_inflow = (link in 0.022 − link out 19.99) = −19.97 instead of the
    // legacy (+20 + 0.022 − 19.99) = +0.029 — a 20-cfs step-0 seed error that
    // this fold removes so the trapezoidal dV = 0.5*(old_net_inflow + dQ)*dt
    // bit-matches legacy at step 0. (It does NOT close extran8b's remaining
    // ~0.5 cfs headline flowΔ: a fine-resolution diff shows the first
    // divergence is ~1.7e-4 on the 0.025-cfs flow in conduit 10006 at t=200s —
    // i.e. at the float32 floor of the SAVEd hot-start state — which then
    // amplifies through the stiff rising storm-wave, the same network seed-
    // amplification class as user2/user5/user3, not a local arithmetic bug.)
    (void)hotstart_loaded;
    for (int i = 0; i < ctx_.n_nodes(); ++i) {
        auto ui = static_cast<std::size_t>(i);
        ctx_.nodes.inflow[ui] += ctx_.nodes.lat_flow[ui];
    }
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        double q = ctx_.links.flow[uj];
        int n1 = ctx_.links.node1[uj];
        int n2 = ctx_.links.node2[uj];
        if (q >= 0.0) {
            if (n1 >= 0)
                ctx_.nodes.outflow[static_cast<std::size_t>(n1)] += q;
            if (n2 >= 0)
                ctx_.nodes.inflow[static_cast<std::size_t>(n2)] += q;
        } else {
            if (n1 >= 0)
                ctx_.nodes.inflow[static_cast<std::size_t>(n1)] -= q;
            if (n2 >= 0)
                ctx_.nodes.outflow[static_cast<std::size_t>(n2)] -= q;
        }
    }

    // [FILES] USE HOTSTART, native file without a full engine checkpoint
    // (see the dispatch above): the same call swmm_hotstart_apply() makes,
    // at the same point.
    // As on the [FILES] path above, any shortfall is an error.
    if (deferred_hotstart) {
        const int rc =
            HotStartManager::apply(*deferred_hotstart, ctx_, &runoff_solver(), &gw_solver(),
                                   [this](const std::string& m) { ctx_.warnings.push_back(m); });
        if (rc != 0) {
            std::string why = HotStartManager::last_io_error();
            if (why.empty() && !deferred_hotstart->warnings.empty())
                why = deferred_hotstart->warnings.front();
            const std::string from =
                ctx_.restart_receipt.record_id.empty()
                    ? std::string("USE HOTSTART: ")
                    : "[RESTART] record " + ctx_.restart_receipt.record_id + ": ";
            set_error(CFFI_ERR_HOTSTART, (from + why).c_str());
            return CFFI_ERR_HOTSTART;
        }
        reopenMassBalance();
    }

    // SP3 (2026-10-03): a hard error raised during module init (set_error ->
    // ERROR_STATE inside init_modules: the CORR_LEN x mixed-families refusal,
    // the 2D-init failure path, initHydrology/initQuality error pushes) used to
    // be overwritten by INITIALIZED here and swallowed -- initialize() returned
    // SWMM_OK, start() saw INITIALIZED, and the run proceeded with whatever
    // partial state the failing step left behind. Honour it instead.
    if (ctx_.state == EngineState::ERROR_STATE)
        return (ctx_.error_code != 0) ? ctx_.error_code : SWMM_ERR_PARSE;

    ctx_.state = EngineState::INITIALIZED;
    try {
        initializeSplitSources();
    } catch (const std::exception& error) {
        set_error(SWMM_ERR_PLUGIN, error.what());
        return SWMM_ERR_PLUGIN;
    }
    return SWMM_OK;
}

// ============================================================================
// start()
// ============================================================================

// ============================================================================
// F8 — snow cover volume, the ledger term the engine never had
// ============================================================================
//
// Legacy `snow_getSnowCover` (snow.c:587):
//
//     for (i = SNOW_PLOWABLE; i <= SNOW_PERV; i++)
//         snowCover += (wsnow[i] + fw[i]) * fArea[i];
//     return snowCover * (Subcatch[j].area - Subcatch[j].lidArea);
//
// Two details are load-bearing and easy to drop:
//   * `fw` is IN. The free-water store is water the pack is holding, not
//     water that has left it. Counting only `wsnow` understates the term by
//     up to `fwfrac` of every pack and would leave a residual that looks
//     like a leak -- which is exactly the shape of the residual F8's first
//     write-up chased and had to retract.
//   * LID area is OUT, matching the plow-removal volume (Gap #60) and legacy
//     Build 5.2.0. Water in a LID unit is already counted by
//     `lid_.storedVolume()` in init/final STORAGE; counting it here as well
//     would double it.
/**
 * @brief Sum non-LID snowpack frozen and retained free-water storage.
 *
 * Uses only assigned/enabled snowpacks; sums (wsnow+fw)*subarea fraction and multiplies by
 * max(project area converted to ft2 minus LID ft2,0). No ledger/state mutation; does not substitute
 * UEB snow owners.
 *
 * @param[in] ctx Borrowed aligned snowpack references and project-area columns; optional LID areas
 *     are internal ft2.
 * @param[in] soa Borrowed initialized snow state with aligned enabled, wsnow, fw and fArea arrays.
 * @return Total stored water-equivalent volume in ft3.
 */
static double snowCoverVolumeFt3(const openswmm::SimulationContext& ctx,
                                 const openswmm::snow::SnowSoA& soa) {
    double total = 0.0;
    for (int i = 0; i < ctx.n_subcatches(); ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (ctx.subcatches.snowpack[ui] < 0)
            continue;
        if (!soa.enabled[ui])
            continue;
        double depth = 0.0;
        for (int k = 0; k < openswmm::snow::N_SUBAREAS; ++k) {
            auto idx = static_cast<std::size_t>(i * openswmm::snow::N_SUBAREAS + k);
            if (idx >= soa.wsnow.size())
                break;
            depth += (soa.wsnow[idx] + soa.fw[idx]) * soa.fArea[idx];
        }
        const double lid_ft2 = (ui < ctx.subcatches.total_lid_area_ft2.size())
                                   ? ctx.subcatches.total_lid_area_ft2[ui]
                                   : 0.0;
        // `subcatches.area` is in PROJECT LAND-AREA UNITS (acres in US,
        // hectares in SI); `total_lid_area_ft2` is in ft². Subtracting one
        // from the other without converting is the defect the comment at
        // the rainfall-volume site warns about — it was 2.471x wrong on SI
        // there, and would be here.
        double area_ft2 = ctx.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx.options) - lid_ft2;
        if (area_ft2 < 0.0)
            area_ft2 = 0.0;
        total += depth * area_ft2;
    }
    return total;
}

int SWMMEngine::start(int save_results) noexcept {
    if (ctx_.state != EngineState::INITIALIZED) {
        set_error(SWMM_ERR_WRONG_STATE, "swmm_engine_start: must call initialize() first");
        return SWMM_ERR_WRONG_STATE;
    }

    save_results_ = save_results;
    if (split_ && split_->role == SWMM_SPLIT_SURFACE && (!split_->geometry || save_results != 0)) {
        set_error(SWMM_ERR_LIFECYCLE, "Split surface requires validated geometry before start");
        return SWMM_ERR_LIFECYCLE;
    }
    if (split_ && split_->role == SWMM_SPLIT_NETWORK && (!split_->geometry || !split_->callback)) {
        set_error(SWMM_ERR_LIFECYCLE,
                  "Split network requires matching geometry and a phase callback before start");
        return SWMM_ERR_LIFECYCLE;
    }
    // A continued run writes binary results exactly when its record carries them. A run
    // without an output file writes none, whatever start() was asked.
    const bool binary_results = save_results_ != 0 && !out_path_.empty();
    if (ctx_.restart_receipt.mode == "CONTINUE" &&
        ctx_.restart_receipt.binary_output != binary_results) {
        set_error(CFFI_ERR_HOTSTART,
                  ctx_.restart_receipt.binary_output
                      ? ("[RESTART] record " + ctx_.restart_receipt.record_id +
                         " carries the binary results written so far; continue it in a run that "
                         "saves binary results (an .out file)")
                            .c_str()
                      : ("[RESTART] record " + ctx_.restart_receipt.record_id +
                         " was recorded without binary results; continue it in a run that saves "
                         "none (no .out file)")
                            .c_str());
        return CFFI_ERR_HOTSTART;
    }
    // [RESTART] continuation with binary results: as in a managed session, the
    // engine checkpoint then carries the output written so far, so a continued
    // run writes the same binary file as an uninterrupted one. Prepared before
    // the writers open, with a new output destination.
    if (binary_results && !checkpoint_output_ && restartNeedsCheckpoint()) {
        if (const auto error = prepareOutputCheckpointing(); !error.empty()) {
            set_error(CFFI_ERR_HOTSTART,
                      ("[RESTART] continuing with binary results: " + error +
                       (out_path_.empty() ? std::string{} : " Output file: '" + out_path_ + "'."))
                          .c_str());
            return CFFI_ERR_HOTSTART;
        }
    }

    // Short runs still need one reporting period (legacy project_validate).
    // Do this at start so options changed through the API after open/init
    // also reach both the report clock and the output-file header.
    const double duration = ctx_.options.totalDurationMs() / 1000.0;
    if (duration > 0.0 && ctx_.options.report_step > duration) {
        ctx_.options.report_step = duration;
        ctx_.next_report_ms = 1000.0 * duration;
    }

    // Legacy DoRouting (swmm5.c:748): DoRouting = (Nobjects[NODE] > 0 &&
    // !IgnoreRouting). Routing execution, statistics, mass balance, the
    // routing-step-size coarsening, and the outfall interface write are all
    // gated on this in step()/postOutputSnapshot().
    do_routing_ = (ctx_.n_nodes() > 0 && !ctx_.options.ignore_routing);
#ifdef OPENSWMM_HAS_2D
    // Surface-only engines still need the routing clock and surface advance.
    do_routing_ = do_routing_ || (surface_router_.isActive() && !ctx_.options.ignore_routing);
#endif

    // Everything up to prepare_all() is interface-file work ([FILES] inflows /
    // outflows / hotstart / RDII / rainfall).
    const auto _pt_iface0 = perf::now();

    // Open routing interface files ([FILES] USE INFLOWS / SAVE OUTFLOWS) and
    // process headers eagerly — matching legacy routing_open() →
    // iface_openRoutingFiles(). Without this the InterfaceManager stays
    // closed and the readInflows()/writeOutfallResults() calls in the step
    // loop silently no-op.
    if (!ctx_.files.inflows_path.empty() || !ctx_.files.outflows_path.empty()) {
        // Prefer the resolved absolute path (IO-3) and fall back to the
        // verbatim token — same policy as the USE HOTSTART open above.
        const std::string& in_path = !ctx_.files.inflows_path.absolute.empty()
                                         ? ctx_.files.inflows_path.absolute
                                         : ctx_.files.inflows_path.original;
        const std::string& out_path = !ctx_.files.outflows_path.absolute.empty()
                                          ? ctx_.files.outflows_path.absolute
                                          : ctx_.files.outflows_path.original;

        const int rc = iface_.openFiles(in_path, out_path);
        if (rc == -1) {
            ctx_.errors.push_back(format_error(ERR_ROUTING_IFACE_SAME, ""));
            set_error(SWMM_ERR_IO, "swmm_engine_start: inflows and outflows "
                                   "routing interface files have the same name");
            return SWMM_ERR_IO;
        }
        if (rc == -2) {
            ctx_.errors.push_back(format_error(ERR_ROUTING_IFACE, out_path));
            set_error(SWMM_ERR_IO, "swmm_engine_start: cannot open routing "
                                   "interface file for writing");
            return SWMM_ERR_IO;
        }
        if (rc == -3) {
            iface_.closeFiles();
            ctx_.errors.push_back(format_error(ERR_ROUTING_IFACE, in_path));
            set_error(SWMM_ERR_IO, "swmm_engine_start: cannot open routing "
                                   "interface file for reading");
            return SWMM_ERR_IO;
        }
        if (!in_path.empty() && iface_.readFileHeader(ctx_) != 0) {
            iface_.closeFiles();
            ctx_.errors.push_back(format_error(ERR_ROUTING_IFACE_FORMAT, in_path));
            set_error(SWMM_ERR_IO, "swmm_engine_start: invalid format for "
                                   "routing interface file");
            return SWMM_ERR_IO;
        }
        if (!out_path.empty()) {
            iface_.writeFileHeader(ctx_);
            // Legacy follows the header with the outlets' state at the report
            // start (iface.c:392, ReportStart = max(REPORT_START, START)), so
            // the file holds one record more than there are report steps.
            iface_.writeOutfallResults(
                ctx_, std::max(ctx_.options.report_start, ctx_.options.start_date));
        }
    }

    // [FILES] SAVE/USE RUNOFF — auto-open the runoff interface file
    // (legacy runoff_open() → openRunoffFile()). If the C API already
    // opened one explicitly (swmm_runoff_iface_open_*), the slot defers.
    if (ctx_.n_subcatches() > 0 && ctx_.files.runoff_mode != FileMode::NONE &&
        !ctx_.files.runoff_path.empty() && !(runoff_iface_file_ && runoff_iface_file_->isOpen())) {
        const std::string& rp = !ctx_.files.runoff_path.absolute.empty()
                                    ? ctx_.files.runoff_path.absolute
                                    : ctx_.files.runoff_path.original;
        const int rc = (ctx_.files.runoff_mode == FileMode::SAVE) ? openRunoffIfaceWrite(rp)
                                                                  : openRunoffIfaceRead(rp);
        if (rc != 0) {
            ctx_.errors.push_back(
                format_error((rc == -3) ? ERR_RUNOFF_IFACE_COMPAT : ERR_RUNOFF_IFACE, rp));
            set_error(SWMM_ERR_IO, "swmm_engine_start: cannot open runoff "
                                   "interface file");
            return SWMM_ERR_IO;
        }
    }

    // [FILES] USE/SAVE RDII — open the RDII interface file. USE bypasses
    // the internal unit-hydrograph computation entirely (legacy
    // rdii_openRdii() skips createRdiiFile() when Frdii.mode == USE_FILE).
    if (ctx_.files.rdii_mode != FileMode::NONE && !ctx_.files.rdii_path.empty() &&
        !ctx_.options.ignore_rdii &&
        !ctx_.options.ignore_rainfall) { // legacy: rain_open() gates rdii_openRdii() (swmm5.c:735)
        const std::string& dp = !ctx_.files.rdii_path.absolute.empty()
                                    ? ctx_.files.rdii_path.absolute
                                    : ctx_.files.rdii_path.original;
        if (ctx_.files.rdii_mode == FileMode::USE) {
            const int rc = rdii_iface_file_.openForRead(ctx_, dp);
            if (rc != 0) {
                ctx_.errors.push_back(
                    format_error((rc == -2) ? ERR_RDII_IFACE_FORMAT : ERR_RDII_IFACE, dp));
                set_error(SWMM_ERR_IO, "swmm_engine_start: cannot open RDII "
                                       "interface file");
                return SWMM_ERR_IO;
            }
        } else { // SAVE
            const std::vector<int> rdii_nodes = rdii_.rdiiNodeList();
            const int rc = rdii_iface_file_.openForWrite(
                dp, static_cast<int>(ctx_.options.wet_step), rdii_nodes);
            if (rc == -1) {
                ctx_.errors.push_back(format_error(ERR_RDII_IFACE, dp));
                set_error(SWMM_ERR_IO, "swmm_engine_start: cannot open RDII "
                                       "interface file for writing");
                return SWMM_ERR_IO;
            }
            // rc == -2: model has no RDII inflows — nothing to save;
            // legacy leaves the slot inert in that case too.
            if (rc == 0)
                rdii_.setSaveFile(&rdii_iface_file_); // records written per RDII tick
        }
    }

    // [FILES] USE/SAVE RAINFALL — the collated binary rainfall interface
    // file is not implemented in the refactored engine (gage data files are
    // read directly). Warn instead of silently ignoring; see
    // plans/FILES_INTERFACE_GAP_CLOSURE_PLAN_2026-07-02.md Phase 3.
    if (ctx_.files.rainfall_mode != FileMode::NONE && !ctx_.files.rainfall_path.empty()) {
        const char* what =
            (ctx_.files.rainfall_mode == FileMode::USE) ? "USE RAINFALL" : "SAVE RAINFALL";
        ctx_.warnings.push_back(format_warning(WARN_FILES_SLOT_UNSUPPORTED, what));
        emit_warning(SWMM_ERR_IO, "[FILES] RAINFALL interface file is not "
                                  "supported by this engine and was ignored");
    }

    if (perf::enabled())
        perf::sec_start_iface += perf::since(_pt_iface0);

    // Phase 4: call prepare() on all plugins (opens output files/headers)
    if (!plugins_.empty()) {
        perf::ScopedTimer _pt(perf::sec_start_plugins);
        plugins_prepare_attempted_ = true;
        if (plugins_.initialize_all(ctx_) != 0 || plugins_.validate_all(ctx_) != 0) {
            set_error(
                SWMM_ERR_PLUGIN,
                plugin_io_error(plugins_, "Selected plugin initialization or validation failed")
                    .c_str());
            return SWMM_ERR_PLUGIN;
        }
        const int rc = plugins_.prepare_all(ctx_);
        if (rc != 0) {
            set_error(
                SWMM_ERR_PLUGIN,
                plugin_io_error(plugins_, "swmm_engine_start: plugin prepare() failed").c_str());
            return SWMM_ERR_PLUGIN;
        }
    }

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    // After plugin->prepare() created the HDF5 file (root attrs only), write
    // the static mesh topology and create the time-varying datasets. This is
    // a separate step because the IOutputPlugin contract has no mesh access
    // through SimulationContext — SurfaceRouter2D owns the mesh privately.
    if (surface_output_plugin_ && surface_router_.isActive()) {
        // The mesh coordinates about to be written were scaled to SI by
        // SurfaceRouter2D::initialize(); hand the plugin the factor so the
        // file's /crs variable can state how they relate to the model CRS's
        // own linear unit (issue #155). The CRS itself arrived via prepare().
        surface_output_plugin_->setMeshCoordinateScale(surface_router_.options().mesh_to_si_factor);
        // Results-file size controls ([2D_OPTIONS] OUTPUT_PRECISION /
        // OUTPUT_COMPRESSION / REPORT_2D_VARIABLES / REPORT_2D_SPECIES /
        // REPORT_2D_STEP) — applied before the datasets are created.
        {
            const std::string cfg_err = surface_output_plugin_->configureOutput(
                surface_router_.options(), ctx_.options.report_step);
            if (!cfg_err.empty())
                push_report_warning(cfg_err, 0);
        }
        surface_output_plugin_->prepareMeshAndDatasets(surface_router_.mesh());
        if (surface_output_plugin_->state() == PluginState::ERROR) {
            set_error(SWMM_ERR_PLUGIN, surface_output_plugin_->last_error_message());
            return SWMM_ERR_PLUGIN;
        }
    }
#endif

    // Phase 5: start the IO writer thread
    io_thread_.start();

    // Initialize averaging accumulators if rpt_averages is enabled
    if (ctx_.options.rpt_averages) {
        avg_.resize(ctx_.n_nodes(), ctx_.n_links());
    }

    // legacy massbal_open: NodeInflow starts at each node's stored volume.
    for (int j = 0; j < ctx_.n_nodes(); ++j)
        ctx_.nodes.stat_total_inflow_vol[static_cast<std::size_t>(j)] =
            ctx_.nodes.volume[static_cast<std::size_t>(j)];

#ifdef OPENSWMM_HAS_2D
    surface_hotstart_ = surface_router_.isActive();
#endif
    for (const auto& entry : ctx_.files.hotstart_saves) {
        if (entry.format == HotstartFormat::LEGACY &&
            (ctx_.options.water_age || ctx_.options.heat_transport || ctx_.runtime_coupling_used)) {
            set_error(
                CFFI_ERR_HOTSTART,
                "LEGACY SAVE HOTSTART cannot preserve age, heat or runtime coupling; use NATIVE.");
            return CFFI_ERR_HOTSTART;
        }
#ifdef OPENSWMM_HAS_2D
        // A SWMM 5 file cannot hold the 2D surface. save_legacy_routing refuses it, but the
        // end-of-run row used to be written after teardown had made the surface inactive, where
        // that refusal no longer saw it, so an explicit LEGACY row is refused here, before the
        // run. A row without a keyword is native on a 2D model and holds the surface (V20).
        if (surface_router_.isActive() && hotstartSaveIsLegacy(entry)) {
            const std::string& path =
                !entry.path.absolute.empty() ? entry.path.absolute : entry.path.original;
            set_error(CFFI_ERR_HOTSTART,
                      ("SAVE HOTSTART \"" + path +
                       "\" asks for the EPA SWMM 5 (LEGACY) format, which cannot preserve the "
                       "active 2D surface; remove LEGACY (a row without a keyword, or NATIVE, "
                       "saves the surface in the native file).")
                          .c_str());
            return CFFI_ERR_HOTSTART;
        }
#endif
        if (ctx_.options.quality_solver != QualitySolverKind::LEGACY &&
            (ctx_.options.water_age || ctx_.options.heat_transport || ctx_.n_pollutants() > 0 ||
             ctx_.reactions.configured)) {
            set_error(
                CFFI_ERR_HOTSTART,
                "SAVE HOTSTART does not yet preserve ARD/LAGRANGIAN solver inventories; use a supported engine checkpoint session.");
            return CFFI_ERR_HOTSTART;
        }
        // Legacy opens every SAVE HOTSTART file in swmm_start (hotstart_open) and stops with
        // ERROR 331 when it cannot. This engine writes the file at its save time or at the end
        // of the run, so a path that could not be written ran the whole simulation and then
        // lost its report to the error. Test the destination here, before routing, and leave
        // nothing behind: a new file is removed, an existing hot start file is opened for
        // append and not changed.
        const std::string& save_path =
            !entry.path.absolute.empty() ? entry.path.absolute : entry.path.original;
        if (!save_path.empty()) {
            if (!HotStartManager::may_write_hotstart(save_path)) {
                set_error(CFFI_ERR_HOTSTART,
                          ("SAVE HOTSTART: " + HotStartManager::last_io_error()).c_str());
                return CFFI_ERR_HOTSTART;
            }
            bool writable = false;
            try {
                std::error_code ec;
                const auto target = openswmm::io::utf8_path(save_path);
                const bool existed = std::filesystem::exists(target, ec);
                if (std::FILE* probe = openswmm::io::fopen_path(target, "ab")) {
                    std::fclose(probe);
                    writable = true;
                    if (!existed)
                        std::filesystem::remove(target, ec);
                }
            } catch (...) {
                writable = false;
            }
            if (!writable) {
                set_error(CFFI_ERR_HOTSTART,
                          format_error(ERR_HOTSTART_FILE, save_path, "(SAVE HOTSTART)").c_str());
                return CFFI_ERR_HOTSTART;
            }
        }
    }

    // No dated SAVE HOTSTART row has been written in this run yet.
    hotstart_save_done_.assign(ctx_.files.hotstart_saves.size(), 0);
    end_checkpoint_saves_done_ = false;

    ctx_.state = EngineState::RUNNING;
    if (process_component_host_) {
        try {
            process_component_host_->start();
        } catch (const std::exception& error) {
            set_error(SWMM_ERR_PLUGIN, error.what());
            return SWMM_ERR_PLUGIN;
        }
    }
    bool date_native_snapshot = ctx_.options.heat_transport || !ctx_.frozen_ground.rows.empty();
#ifdef OPENSWMM_HAS_2D
    date_native_snapshot |= surface_router_.subsurface().independentClock();
#endif
    // A record that can CONTINUE carries the engine checkpoint, so recording
    // one needs checkpointing on, as a native SAVE HOTSTART of heat does.
    const bool restart_checkpoints = !ctx_.restart.record_file.empty() &&
                                     (ctx_.restart.record_continuation || date_native_snapshot);
    const bool wants_native_hotstart = !pending_hotstart_checkpoint_.empty() ||
                                       restart_checkpoints ||
                                       (date_native_snapshot && !ctx_.files.hotstart_saves.empty());

    if (wants_native_hotstart) {
        hotstart_checkpoint_error_ = prepareNativeHotstartCheckpointing();
        if (!hotstart_checkpoint_error_.empty()) {
            set_error(CFFI_ERR_HOTSTART,
                      ("SAVE/USE HOTSTART cannot preserve the complete active state: " +
                       hotstart_checkpoint_error_)
                          .c_str());
            return CFFI_ERR_HOTSTART;
        } else if (!pending_hotstart_checkpoint_.empty()) {
            auto snapshot = std::move(pending_hotstart_checkpoint_);
            const auto error = loadCheckpointBytes(std::move(snapshot));
            if (!error.empty()) {
                set_error(CFFI_ERR_HOTSTART, error.c_str());
                return CFFI_ERR_HOTSTART;
            }
            // The run resumes at the saved time: a dated row due by then was
            // the saving run's to write, so it does not fire again.
            for (std::size_t k = 0; k < hotstart_save_done_.size(); ++k) {
                const auto& entry = ctx_.files.hotstart_saves[k];
                hotstart_save_done_[k] =
                    entry.datetime != 0.0 &&
                    ctx_.elapsed_ms + 1.0 >=
                        (entry.datetime - ctx_.options.start_date) * constants::MSEC_PER_DAY;
            }
            // Continuing needs time left to run after the restored step.
            const double total_ms =
                (ctx_.options.end_date - ctx_.options.start_date) * constants::MSEC_PER_DAY;
            if (!ctx_.restart_receipt.run_id.empty() && ctx_.elapsed_ms + 1.0 >= total_ms) {
                set_error(CFFI_ERR_HOTSTART,
                          ("[RESTART] the run ends at or before restored record " +
                           ctx_.restart_receipt.record_id + "; set an end date after it")
                              .c_str());
                return CFFI_ERR_HOTSTART;
            }
        }
    }
    if (const auto error = beginRestartRecording(); !error.empty()) {
        set_error(CFFI_ERR_HOTSTART, error.c_str());
        return CFFI_ERR_HOTSTART;
    }
    return SWMM_OK;
}

// ============================================================================
// step()
// ============================================================================

namespace {
/**
 * @brief Republish node temperature and age overrides after transport recomputation.
 *
 * Only enabled heat/water-age modules with exact node-count state shape are visited. OVERRIDE
 * writes temperature unchanged in native Celsius and converts authored age hours to stored seconds;
 * other modes remain. Does not change transported inventories or link state; no finite checks.
 * Caller serializes with stepping/forcing edits.
 *
 * @param[in,out] ctx Borrowed model with aligned forcing mode/value vectors and native node state.
 */
void reassertNodeStateOverrides(SimulationContext& ctx) noexcept {
    const auto& f = ctx.forcing;
    const auto nn = static_cast<std::size_t>(ctx.n_nodes());
    if (ctx.options.heat_transport && ctx.heat_state.node_temp.size() == nn)
        for (std::size_t u = 0; u < nn && u < f.node_temperature_mode.size(); ++u)
            if (f.node_temperature_mode[u] == ForcingMode::OVERRIDE)
                ctx.heat_state.node_temp[u] = f.node_temperature_value[u];
    if (ctx.options.water_age && ctx.water_age_state.node_age.size() == nn)
        for (std::size_t u = 0; u < nn && u < f.node_age_mode.size(); ++u)
            if (f.node_age_mode[u] == ForcingMode::OVERRIDE)
                ctx.water_age_state.node_age[u] = f.node_age_value[u] * 3600.0;
}
} // namespace

double SWMMEngine::runtimeCouplingTime() const noexcept {
#ifdef OPENSWMM_HAS_2D
    // Private source and delivery clocks use accepted elapsed seconds. Keep
    // their target/expiry arithmetic on that clock instead of the ms recurrence.
    if (source_stage_ && source_stage_->runtimeCatchmentForcingEnabled())
        return ctx_.current_time;
#endif
    return ctx_.elapsed_ms / 1000.0;
}

int SWMMEngine::advanceTo(double seconds, double* actual) noexcept {
    if (!actual || !std::isfinite(seconds))
        return CFFI_ERR_BADPARAM;
    *actual = runtimeCouplingTime();
    if (split_)
        return CFFI_ERR_LIFECYCLE;
    if (step_active_ || ctx_.state != EngineState::RUNNING)
        return CFFI_ERR_LIFECYCLE;
    if (seconds < *actual || seconds > ctx_.options.totalDurationMs() / 1000.0)
        return CFFI_ERR_BADPARAM;
#ifdef OPENSWMM_HAS_2D
    if (runtime_water_driver_ && runtime_water_driver_->nextUpdateSeconds() >= 0 &&
        runtime_water_driver_->nextUpdateSeconds() <= *actual)
        return CFFI_ERR_LIFECYCLE;
    if (engine_source_history_ && seconds == *actual && surface_router_.pending_dt_ > 0)
        return CFFI_ERR_LIFECYCLE;
#endif
    try {
        exchange_target_ = seconds;
        int rc = SWMM_OK;
        while (runtimeCouplingTime() < seconds) {
            const double before = ctx_.elapsed_ms;
            double days;
            rc = step(&days);
            if (rc != SWMM_OK || ctx_.elapsed_ms <= before)
                break;
        }
        exchange_target_ = -1.0;
#ifdef OPENSWMM_HAS_2D
        if (rc == SWMM_OK)
            flushRuntimeCouplingBoundary();
#endif
        *actual = runtimeCouplingTime();
        return rc;
    } catch (const std::exception& e) {
        exchange_target_ = -1.0;
        *actual = runtimeCouplingTime();
        set_error(SWMM_ERR_WRONG_STATE, e.what());
        return SWMM_ERR_WRONG_STATE;
    }
}

int SWMMEngine::step(double* elapsed_time) noexcept {
    if (cancel_requested_.exchange(false, std::memory_order_relaxed))
        return SWMM_ERR_CANCELLED;
    if (split_ && split_->material_pair && split_->material_pair->transporting)
        return SWMM_ERR_LIFECYCLE;
#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_) {
        if (live_passive_exchange_->failed())
            return ctx_.error_code != SWMM_OK ? ctx_.error_code : SWMM_ERR_WRONG_STATE;
        try {
            checkLivePassiveExchange();
        } catch (const std::exception& error) {
            live_passive_exchange_->fail("Live passive exchange session profile changed.");
            set_error(SWMM_ERR_WRONG_STATE, error.what());
            return SWMM_ERR_WRONG_STATE;
        }
    }
#endif
    if (split_ && split_->failed)
        return ctx_.error_code != SWMM_OK ? ctx_.error_code : SWMM_ERR_LIFECYCLE;
    if (split_ && split_->role == SWMM_SPLIT_SURFACE && !(split_->requested_dt > 0))
        return SWMM_ERR_LIFECYCLE;
#ifdef OPENSWMM_HAS_2D
    if (split_ && split_->material) {
        if (!split_->material_pair || !split_->material_pair->network ||
            !split_->material_pair->surface ||
            (split_->material_issuer && split_->material_issuer->failed()) ||
            (split_->material_producer && split_->material_producer->failed()))
            return SWMM_ERR_LIFECYCLE;
        try {
            quality::PeerPassiveStorageFunding::validateProfile(ctx_);
            for (auto mode : ctx_.forcing.node_head_boundary_mode)
                if (mode != ForcingMode::NONE)
                    throw std::invalid_argument("Material role excludes node head overrides");
            if (checkpoint_enabled_ || process_component_host_ || runtime_water_driver_ ||
                source_delivery_ || engine_source_stream_ || engine_source_history_)
                throw std::invalid_argument("Material role excludes competing runtime owners");
        } catch (const std::exception& error) {
            ctx_.error_message = error.what();
            split_->failed = true;
            return SWMM_ERR_LIFECYCLE;
        }
    }
#endif
    if (step_active_)
        return CFFI_ERR_LIFECYCLE;
    if (materialCheckpointNetwork()) {
        const auto& p = split_->material_pair;
        if (!p || !p->checkpoint_accepted || p->active || p->transporting || !p->surface ||
            !p->surface->split_ || p->surface->step_active_ || p->surface->runtime_pipeline_ ||
            p->surface->split_->material_acceptance_pending || p->surface->split_->failed ||
            p->surface->split_->sequence != split_->sequence ||
            p->surface->ctx_.elapsed_ms != ctx_.elapsed_ms) {
            ctx_.error_message =
                "Material checkpoint requires its acknowledged native pair boundary.";
            return SWMM_ERR_WRONG_STATE;
        }
    }
#ifdef OPENSWMM_HAS_2D
    // A due driver update is a caller-owned transaction. Refuse before changing
    // readiness, stores or outputs; the caller may send it and retry the step.
    if (runtime_water_driver_ && runtime_water_driver_->nextUpdateSeconds() >= 0 &&
        runtime_water_driver_->nextUpdateSeconds() <= runtimeCouplingTime())
        return CFFI_ERR_LIFECYCLE;
#endif
#ifdef OPENSWMM_HAS_2D
    if (engine_source_stream_) {
        try {
            engine_source_stream_->preflight();
            if (engine_source_stream_->pending_capture_ ||
                engine_source_stream_->engine_end_ != ctx_.current_time)
                return CFFI_ERR_LIFECYCLE;
        } catch (const std::exception& e) {
            engine_source_stream_->error_ = e.what();
            return SWMM_ERR_WRONG_STATE;
        }
    }
#endif
    step_active_ = true;
    struct StepGuard {
        bool& active;
        bool& pipeline;
        ~StepGuard() {
            active = false;
            pipeline = false;
        }
    } step_guard{step_active_, runtime_pipeline_};
    if (ctx_.state != EngineState::RUNNING) {
        if (elapsed_time)
            *elapsed_time = 0.0;
        // Retain the root cause when a failed run is stepped again, as end()
        // and report() already do on their unconditional teardown paths.
        if (ctx_.state == EngineState::ERROR_STATE)
            return ctx_.error_code != SWMM_OK ? ctx_.error_code : SWMM_ERR_WRONG_STATE;
        set_error(SWMM_ERR_WRONG_STATE, "swmm_engine_step: engine is not running");
        return SWMM_ERR_WRONG_STATE;
    }

    // Check if simulation is complete
    if (hydraulics::TimestepController::simulation_complete(ctx_)) {
        if (elapsed_time)
            *elapsed_time = 0.0;
        // End-of-run saves that need the engine checkpoint are written while
        // the engine still runs: the checkpoint can be taken only from a
        // running engine, and end() follows this ENDED step.
        if (const auto error = writeEndOfRunCheckpointSaves(); !error.empty()) {
            set_error(CFFI_ERR_HOTSTART, error.c_str());
            return CFFI_ERR_HOTSTART;
        }
        ctx_.state = EngineState::ENDED;
        return SWMM_OK;
    }

#ifdef OPENSWMM_HAS_2D
    // Recoverable archive-capacity refusal before readiness, callbacks, clocks or physics change.
    if (live_passive_exchange_ && live_passive_exchange_->preflightsHistory() &&
        !live_passive_exchange_->preflightHistory(ctx_, true))
        return SWMM_ERR_WRONG_STATE;
#endif

    // Compute next explicit timestep using CFL-based adaptive stepping
    try {
        if (materialCheckpointNetwork()) {
            split_->material_pair->checkpoint_accepted = false;
        }
        if (checkpoint_enabled_) {
            checkCheckpointBoundary();
            checkpoint_ready_ = false; // also covers adaptive-step preparation failures
        }
        double dt_next;
        if (!do_routing_) {
            // IGNORE_ROUTING (legacy DoRouting == false, swmm5.c:963): with routing
            // off there is no CFL constraint — the clock advances at
            // MIN(WetStep, ReportStep), bounded only by the remaining simulation
            // duration. The CFL/RouteStep clamp and control-rule alignment inside
            // TimestepController::compute_next must NOT apply here, so mirror only
            // its total-duration clamp (compute_next steps 2; TimestepController.cpp:54).
            double dt = std::min(ctx_.options.wet_step, ctx_.options.report_step);
            const double total_msec = ctx_.options.totalDurationMs();
            if (ctx_.elapsed_ms + 1000.0 * dt > total_msec) {
                dt = (total_msec - ctx_.elapsed_ms) / 1000.0;
                dt = std::max(dt, 0.001); // legacy floor: 1 msec
            }
            dt_next = dt;
        } else {
            // legacy routing_getRoutingStep (routing.c): BETWEEN routing events
            // (the BetweenEvents flag the previous routing_execute set) the
            // step jumps to MIN(NewRunoffTime, ReportTime) when that instant is
            // ahead and before the next event's start, else takes the fixed
            // step when it stays before the event — the CFL step is never
            // formed (its 1 ms first value put session64-custom-shapes, whose
            // event window lies outside the run, on a 1 ms / 20.001 s grid
            // where legacy steps 20 s, and the reports blended the never-routed
            // old/new pairs at f = 0.99995 instead of 1).
            double dt_between = 0.0;
            if (!ctx_.events.empty() && between_events_ &&
                next_event_ < static_cast<int>(ctx_.events.size())) {
                const double fixed = ctx_.options.routing_step;
                const double ev_start = ctx_.events[static_cast<std::size_t>(next_event_)].start;
                const double next_ms = std::min(new_runoff_ms_, ctx_.next_report_ms);
                const double date1 =
                    datetime::addSeconds(ctx_.options.start_date, (ctx_.elapsed_ms + 1.0) / 1000.0);
                const double date2 =
                    datetime::addSeconds(ctx_.options.start_date, (next_ms + 1.0) / 1000.0);
                if (date2 > date1 && date2 < ev_start) {
                    dt_between = (next_ms - ctx_.elapsed_ms) / 1000.0;
                } else {
                    const double d1 = datetime::addSeconds(
                        ctx_.options.start_date, (ctx_.elapsed_ms + 1000.0 * fixed + 1.0) / 1000.0);
                    if (d1 < ev_start)
                        dt_between = fixed;
                }
            }
            double dt_cfl = ctx_.options.routing_step;
            if (dt_between > 0.0) {
                dt_cfl = dt_between;
            } else if (ctx_.options.variable_step > 0.0) {
                dt_cfl = router_.getAdaptiveStep(ctx_, ctx_.options.routing_step,
                                                 ctx_.options.variable_step);
                // Track max Courant number: ratio of fixed step to CFL-limited step
                if (dt_cfl > 0.0 && dt_cfl < ctx_.options.routing_step) {
                    double courant = ctx_.options.routing_step / dt_cfl;
                    ctx_.routing_stats.max_courant =
                        std::max(ctx_.routing_stats.max_courant, courant);
                }
            }
            // Control-rule grid alignment (legacy routing.c:196-204): when
            // RULE_STEP > 0 the routing step is snapped so it lands exactly on
            // the next rule-evaluation boundary. Recomputed from the ABSOLUTE
            // rule grid each step (advance()'s decrement would drift); the
            // clamp itself lives in TimestepController::compute_next step 3.
            if (ctx_.options.rule_step > 0.0) {
                ctx_.dt_controls_remaining =
                    (new_rule_time_ms_ + 1000.0 * ctx_.options.rule_step - ctx_.elapsed_ms) /
                    1000.0;
            }
            // No 2D constraint on the 1D step: the marcher owns 2D stability
            // through its internal CFL subcycling, and exchange stability is owned
            // by per-substep evaluation + limiter + the node conductance.
            dt_next = hydraulics::TimestepController::compute_next(ctx_, dt_cfl);
            // The between-events jump is not bounded by the routing step
            // (compute_next's min); only the duration and rule-grid clamps apply.
            if (dt_between > ctx_.options.routing_step) {
                dt_next = dt_between;
                const double total_msec = ctx_.options.totalDurationMs();
                if (ctx_.elapsed_ms + 1000.0 * dt_next > total_msec)
                    dt_next = std::max((total_msec - ctx_.elapsed_ms) / 1000.0, 0.001);
                if (ctx_.dt_controls_remaining > 0.0 && ctx_.dt_controls_remaining < dt_next)
                    dt_next = ctx_.dt_controls_remaining;
            }
        }

        // A continuation record ends a step at its time, as a run that ends there does.
        if (const double record_ms = nextContinuationRecordMs();
            ctx_.elapsed_ms + 1000.0 * dt_next > record_ms)
            dt_next = std::max((record_ms - ctx_.elapsed_ms) / 1000.0, 0.001);
        const auto bound_runtime_step = [&]() {
            const double now = runtimeCouplingTime();
            if (process_component_host_)
                dt_next = std::min(dt_next, process_component_host_->nextBoundary() - now);
            if (exchange_target_ >= 0.0)
                dt_next = std::min(dt_next, exchange_target_ - now);
#ifdef OPENSWMM_HAS_2D
            dt_next = std::min(dt_next, surface_router_.nextRuntimeTime(now) - now);
            if (runtime_water_driver_ && runtime_water_driver_->nextUpdateSeconds() >= 0)
                dt_next = std::min(dt_next, runtime_water_driver_->nextUpdateSeconds() - now);
#endif
        };
        bound_runtime_step();
        if (split_ && split_->role == SWMM_SPLIT_SURFACE)
            dt_next = split_->requested_dt;
        // Fire step-begin callback
        emit_progress();
        if (callbacks_.on_step_begin) {
            callbacks_.on_step_begin(static_cast<void*>(this), ctx_.current_date, dt_next,
                                     callbacks_.step_begin_ud);
        }

        // A begin callback may install a source expiring during this step.
        bound_runtime_step();
        runtime_pipeline_ = true;
        const double phase_start = runtimeCouplingTime();
        tracePhase(SWMM_PHASE_STEP_BEGIN, phase_start, dt_next);

        // Snapshot the every-step old state (legacy initSystemInflows'
        // oldLatFlow and the quality old state). The HYDRAULIC old state rolls
        // in stepRouting once the step is known to be routed (legacy routeFlow's
        // node/link _setOldHydState): a SKIP_STEADY_STATE step keeps the last
        // routed step's old/new pair, which its reports interpolate and its
        // steady test (oldFlowInflow vs inflow) compares.
        if (checkpoint_enabled_ || materialCheckpointNetwork())
            router_.beginCheckpointStep(ctx_, dt_next);
        ctx_.save_lat_qual_state();

        // Reset mass balance accumulators (matching legacy massbal_initTimeStepTotals)
        resetStepMassBalance();

        // ---- Apply user-injected runtime forcings ----
#ifdef OPENSWMM_HAS_2D
        stageSoftGridForcings();   // SP4: RUNOFF/INFLOWS grid /location -> ctx_.forcing (RESET)
#endif
        applyForcings(dt_next);

        // ---- Full simulation pipeline (matching legacy swmm_step order) ----
        // Reference: swmm5.c::execRouting() → runoff_execute() + routing_execute()

#ifdef OPENSWMM_HAS_2D
        if (split_ && split_->role == SWMM_SPLIT_NETWORK && split_->spatial_sources)
            splitExchange(SWMM_SPLIT_SOURCE_PREPARE, dt_next);
        if (source_delivery_ && !(split_ && split_->spatial_sources)) {
            const auto error =
                source_delivery_->stage(ctx_.current_time, ctx_.current_time + dt_next);
            if (!error.empty())
                throw std::runtime_error(error);
            tracePhase(SWMM_PHASE_SOURCE_DELIVERY_STAGED, phase_start, dt_next);
        }
#endif
        // A split surface consumes the network owner's native weather journal;
        // watershed and conventional LID clocks advance only in that owner.
        if (!split_ || split_->role != SWMM_SPLIT_SURFACE || !split_->source_count)
            stepRunoff(dt_next);
        tracePhase(SWMM_PHASE_RUNOFF_PASS_COMPLETE, phase_start, dt_next);
#ifdef OPENSWMM_HAS_2D
        if (hasSourceDelivery())
            for (int n = 0; n < ctx_.n_nodes(); ++n)
                ctx_.nodes.runoff_inflow[n] += sourceDeliveryRate(n);
#endif
        // IGNORE_ROUTING (legacy `if (DoRouting) routing_execute()`, swmm5.c:997,
        // and massbal.c:299): skip the routing step and its statistics / routing
        // mass-balance accumulation. Runoff and its final-storage bookkeeping still
        // run every step.
        if (do_routing_) {
            // FV publishes accepted-window mean fluxes. Integrate those once
            // over their own interval; legacy DW rates retain half-step totals.
            const bool fv_window_totals = ctx_.options.routing_model == RoutingModel::FV;
            if (!fv_window_totals)
                accumulateNodeRoutingTotals(dt_next / 2.0); // routing.c:227
#ifdef OPENSWMM_HAS_2D
            // Held source receipts contribute their full accepted volume to node
            // ordinary-node statistics as well as storage and wet-weather continuity.
            // Node LID total inflow records mobile hydraulic water after capture;
            // preserve that convention and expose whole admitted receipts separately.
            if (hasSourceDelivery() && !fv_window_totals)
                for (int n = 0; n < ctx_.n_nodes(); ++n)
                    if (!lidnode::active(ctx_, n)) {
                        const double half_receipt =
                            (sourceDeliveryRate(n) - sourceDeliveryRate(n, true)) * dt_next / 2;
                        ctx_.nodes.stat_total_inflow_vol[n] += half_receipt;
                        if (ctx_.nodes.type[n] == NodeType::OUTFALL ||
                            (ctx_.nodes.degree[n] == 0 && ctx_.nodes.type[n] != NodeType::STORAGE))
                            ctx_.nodes.stat_total_outflow_vol[n] += half_receipt;
                    }
#endif
            stepRouting(dt_next);
            if ((checkpoint_enabled_ || materialCheckpointNetwork()) &&
                router_.checkpoint_prepared_) {
                // Event/steady skips still advance the accepted engine clock.
                router_.checkCheckpointStep(ctx_, dt_next, ctx_.climate_state.evap_rate, false);
                router_.checkpoint_step_finished_ = true;
            }
            if (const int drc = checkRoutingDiverged(); drc != SWMM_OK)
                return drc;
            // Legacy keeps BOTH of these inside the !BetweenEvents branch of
            // routing_execute (routing.c:240-268): stats_updateFlowStats /
            // stats_updateTimeStepStats, and the removeSystemOutflows that fills
            // StepFlowTotals. Between events its step totals therefore stay at the
            // zero massbal_initTimeStepTotals left them, and the system rows read
            // zero. updateRoutingMassBalance re-derives step_outflow from node
            // state, so running it on a skipped step republished the last routed
            // step's outflow for the rest of the window.
            // legacy massbal_updateRoutingTotals adds StepFlowTotals * dt/2 at the
            // start of each routing step (the PREVIOUS step's rates) and again at
            // its end (this step's; zero between events, where the step totals
            // stay as massbal_initTimeStepTotals left them). updateRoutingMassBalance
            // books rate * dt for this step exactly; the report copy re-splits it.
            auto& mbr = ctx_.mass_balance;
            double* const routing_terms[11] = {
                &mbr.routing_dry_weather,    &mbr.routing_wet_weather,  &mbr.routing_gw_inflow,
                &mbr.routing_link_gw_inflow, &mbr.routing_rdii,         &mbr.routing_external,
                &mbr.routing_flooding,       &mbr.routing_coupling_out, &mbr.routing_outflow,
                &mbr.routing_evap_loss,      &mbr.routing_seep_loss};
            double routing_before[11];
            for (int k = 0; k < 11; ++k)
                routing_before[k] = *routing_terms[k];
            if (!between_events_) {
                // legacy stats_updateTimeStepStats, inside the same branch as
                // stats_updateFlowStats and only for a network with links.
                if (ctx_.n_links() > 0)
                    ctx_.routing_stats.record_step(dt_next, last_step_steady_,
                                                   ctx_.elapsed_ms <= 0.0);
                // legacy routing_execute: removeSystemOutflows (which makes a
                // backflowing outfall's inflow its outflow magnitude) runs BEFORE
                // stats_updateFlowStats (routing.c:258-265)
                updateRoutingMassBalance(dt_next);
#ifdef OPENSWMM_HAS_2D
                if (split_ && split_->role == SWMM_SPLIT_NETWORK && split_->source_returns)
                    splitExchange(SWMM_SPLIT_ADVANCE, dt_next);
#endif
                updateStatistics(dt_next);
            }
            // [REPORT] LINK_STEPS: same window as updateStatistics (not between
            // events, step ending at/after REPORT_START). Called every step so
            // FV's pending samples are drained even outside the window.
            if (router_.linkStepStatsEnabled()) {
                const double step_end = datetime::addSeconds(
                    ctx_.options.start_date, (ctx_.elapsed_ms + 1000.0 * dt_next + 1.0) / 1000.0);
                router_.accumulateLinkStepStats(
                    ctx_, dt_next, !between_events_ && step_end >= ctx_.options.report_start);
            }
#ifdef OPENSWMM_HAS_2D
            if (hasSourceDelivery())
                for (int n = 0; n < ctx_.n_nodes(); ++n)
                    routing_prev_rates_[1] += sourceDeliveryRate(n) - sourceDeliveryRate(n, true);
#endif
            const double half = dt_next / 2.0;
            for (int k = 0; k < 11; ++k) {
                const double rate =
                    (dt_next > 0.0) ? (*routing_terms[k] - routing_before[k]) / dt_next : 0.0;
                double& t = mbr.routing_report[static_cast<std::size_t>(k)];
                if (fv_window_totals) {
                    t += *routing_terms[k] - routing_before[k];
                } else {
                    t += routing_prev_rates_[static_cast<std::size_t>(k)] * half;
                    t += rate * half;
                }
                routing_prev_rates_[static_cast<std::size_t>(k)] = rate;
            }
            splitQualityReport(dt_next, fv_window_totals);
            if (!fv_window_totals || !between_events_)
                accumulateNodeRoutingTotals(fv_window_totals ? dt_next : dt_next / 2.0);
        }
#ifdef OPENSWMM_HAS_2D
        if (surface_router_.runtimeActive() || exchange_target_ >= 0.0)
            surface_router_.flushPendingBatch(ctx_);
        if (split_ && split_->role == SWMM_SPLIT_SURFACE) {
            surface_router_.advancePostRouting(ctx_, dt_next, phase_start);
        }
        if (((checkpoint_surface_output_ && checkpoint_enabled_) ||
             (split_ && split_->role == SWMM_SPLIT_SURFACE && split_->spatial_sources)) &&
            ctx_.elapsed_ms + 1000.0 * dt_next >= ctx_.next_report_ms &&
            datetime::addSeconds(ctx_.options.start_date, (ctx_.next_report_ms + 1.0) / 1000.0) >=
                ctx_.options.report_start) {
            // Complete the reporting batch before crediting the closing hydraulic
            // return. A source snapshot must not contain credits from a later step.
            surface_router_.flushPendingBatch(ctx_);
        }
#endif
        reassertNodeStateOverrides(ctx_);
        computeFinalStorage();
        // IGNORE_QUALITY: surface buildup was never updated this run, so skip the
        // final quality mass-balance pass (legacy skips the whole quality path).
        if (!ctx_.options.ignore_quality) {
            computeFinalQualityMassBalance();
        }

        // ---- Clear auto-reset forcings ----
        ctx_.forcing.clear_reset_entries();

        // Advance clock (must happen before output_due check)
#ifdef OPENSWMM_HAS_2D
        const double engine_source_start = ctx_.current_time;
#endif
        hydraulics::TimestepController::advance(ctx_, dt_next);
#ifdef OPENSWMM_HAS_2D
        if (source_delivery_) {
            if (source_stage_->sources().acceptsOutfallReturns()) {
                std::vector<double> returns(ctx_.n_subcatches(), 0);
                for (int sc = 0; sc < ctx_.n_subcatches(); ++sc)
                    if (ownsSpatialSource(sc))
                        returns[sc] = ctx_.subcatches.outfall_runon_vol[sc];
                const auto error = source_stage_->creditOutfallReturns(
                    source_delivery_->receiverEnd(), ctx_.current_time, returns);
                if (!error.empty())
                    throw std::runtime_error(error);
                for (int sc = 0; sc < ctx_.n_subcatches(); ++sc)
                    if (ownsSpatialSource(sc))
                        ctx_.subcatches.outfall_runon_vol[sc] = 0;
                // The accepted return is now pending source storage. Include it in
                // the closing balance before validating the paired boundary.
                computeFinalStorage();
            }
            auto error = source_delivery_->commit();
            if (!error.empty())
                throw std::runtime_error(error);
            error = source_delivery_->capture(source_stage_->sources(), ctx_.current_time);
            if (!error.empty())
                throw std::runtime_error(error);
            const auto totals = sourceTotals(source_stage_->sources(), *source_delivery_);
            auto& mb = ctx_.mass_balance;
            double* fields[]{&mb.runoff_rainfall, &mb.runoff_evap,   &mb.runoff_infil,
                             &mb.runoff_runon,    &mb.runoff_runoff, &mb.runoff_lid_drain};
            for (int k = 0; k < 6; ++k)
                *fields[k] += totals[k] - source_totals_[k];
            source_totals_ = totals;
        }
#endif

        tracePhase(SWMM_PHASE_INVENTORY_CLOSED, phase_start, dt_next);
        // Advance the control-rule clock when the step landed on its grid
        // (legacy routing.c:407-408, 1 ms tolerance).
        if (do_routing_ && ctx_.options.rule_step > 0.0 &&
            std::fabs(ctx_.elapsed_ms - (new_rule_time_ms_ + 1000.0 * ctx_.options.rule_step)) <
                1.0) {
            new_rule_time_ms_ += 1000.0 * ctx_.options.rule_step;
        }

        // Accumulate node/link results for time-step averaging with legacy's
        // update ordering (swmm5.c saveResults): each step's END state
        // accumulates exactly once, into the report period whose window it
        // terminates in — a boundary hit (NewRoutingTime == ReportTime) goes to
        // the CLOSING period (update BEFORE the save), an overshoot (>) goes to
        // the NEXT period (update AFTER the save), and non-boundary steps always
        // accumulate. The == compare is exact only because elapsed_ms and
        // next_report_ms use the identical `+= 1000.0 * x` recurrences
        // (TimestepController::advance / reset_output_timer) — keep the three
        // sites in lockstep.
        const bool avg_out_due =
            ctx_.options.rpt_averages && hydraulics::TimestepController::output_due(ctx_);
        const bool avg_exact = avg_out_due && (ctx_.elapsed_ms == ctx_.next_report_ms);
        if (ctx_.options.rpt_averages && (!avg_out_due || avg_exact)) {
            accumulateAvgResults();
        }

        // Post snapshot after advance so output_due() fires correctly.
        // All subcatch/node/link state arrays still reflect the end of the
        // just-completed routing step — advance only updates timers, not state.
        postOutputSnapshot(dt_next);
        const bool deferred_split_acceptance =
            split_ && split_->role == SWMM_SPLIT_SURFACE &&
            ((split_->settled_reports && split_->awaiting_report) || split_->material);
        if (deferred_split_acceptance) {
            split_->output_start = phase_start;
            split_->output_dt = dt_next;
            if (split_->material)
                split_->material_acceptance_pending = true;
        }
        if (!split_ || split_->role != SWMM_SPLIT_SURFACE || !split_->settled_reports ||
            !split_->awaiting_report)
            tracePhase(SWMM_PHASE_OUTPUTS_PUBLISHED, phase_start, dt_next);

#ifdef OPENSWMM_HAS_2D
        if ((checkpoint_surface_output_ && checkpoint_enabled_) ||
            (split_ && split_->role == SWMM_SPLIT_SURFACE && split_->spatial_sources)) {
            // A mesh report may close another source interval. Capture its queues
            // and closing stores before accepting this whole-engine boundary.
            computeFinalStorage();
            if (source_delivery_) {
                const auto error =
                    source_delivery_->capture(source_stage_->sources(), ctx_.current_time);
                if (!error.empty())
                    throw std::runtime_error(error);
                const auto totals = sourceTotals(source_stage_->sources(), *source_delivery_);
                auto& mb = ctx_.mass_balance;
                double* fields[]{&mb.runoff_rainfall, &mb.runoff_evap,   &mb.runoff_infil,
                                 &mb.runoff_runon,    &mb.runoff_runoff, &mb.runoff_lid_drain};
                for (int k = 0; k < 6; ++k)
                    *fields[k] += totals[k] - source_totals_[k];
                source_totals_ = totals;
            }
        }
#endif

        if (avg_out_due && !avg_exact) {
            accumulateAvgResults();
        }

        // Dated SAVE HOTSTART rows: legacy swmm_step calls hotstart_save()
        // after routing and saveResults. With engine checkpointing on (coupled
        // heat) the save needs the accepted step boundary, so it waits for it.
        if (!checkpoint_enabled_) {
            auto error = writeDueHotstartSaves();
            if (error.empty())
                error = recordDueRestarts();
            if (!error.empty()) {
                set_error(CFFI_ERR_HOTSTART, error.c_str());
                return CFFI_ERR_HOTSTART;
            }
        }

        // Keep a one-step API prescription through the output snapshot, then
        // expire it before callbacks can prescribe the following routing step.
        std::fill(ctx_.gages.api_rainfall.begin(), ctx_.gages.api_rainfall.end(), -1.0);

#ifdef OPENSWMM_HAS_2D
        const double completed = runtimeCouplingTime();
        auto& ground = surface_router_.subsurface();
        std::vector<int> expired_cells;
        if (ground.independentClock())
            for (const auto& source : ground.runtimeSources().rows)
                if (source.enabled && source.until <= completed)
                    expired_cells.push_back(source.cell);
        if (!expired_cells.empty()) {
            flushRuntimeCouplingBoundary();
            ground.landClockCells(expired_cells, surface_router_.state());
        }
        surface_router_.expireRuntime(completed);
        if (!expired_cells.empty())
            ground.refreshClockAfterEdit(surface_router_.state());
#endif
        runtime_pipeline_ = false;
        if (process_component_host_)
            process_component_host_->acceptBoundary(runtimeCouplingTime());
        // Fire step-end callback
        if (!deferred_split_acceptance && callbacks_.on_step_end) {
            callbacks_.on_step_end(static_cast<void*>(this), ctx_.current_date, dt_next,
                                   callbacks_.step_end_ud);
        }

        if (checkpoint_enabled_) {
            router_.acceptCheckpointBoundary(ctx_);
            checkpoint_ready_ = true;
            checkCheckpointBoundary();
#ifdef OPENSWMM_HAS_2D
            if (engine_source_stream_) {
                const auto error = engine_source_stream_->capture(
                    *this, twoD::EngineSourceResultStream::Kind::EngineStep, engine_source_start);
                // Physics is accepted. Preserve readiness so saving can retry ONLY
                // the missing capture; further steps refuse until it is settled.
                if (!error.empty())
                    return SWMM_ERR_WRONG_STATE;
            }
            if (engine_source_history_) {
                const auto error = engine_source_history_->append(*this, engine_source_start);
                if (!error.empty())
                    throw std::runtime_error(error);
            }
#endif
            auto error = writeDueHotstartSaves();
            if (error.empty())
                error = recordDueRestarts();
            if (!error.empty()) {
                set_error(CFFI_ERR_HOTSTART, error.c_str());
                return CFFI_ERR_HOTSTART;
            }
        }
        if (elapsed_time)
            *elapsed_time = ctx_.current_time / constants::SEC_PER_DAY;
        acceptMaterialBoundary();
        if (!deferred_split_acceptance)
            tracePhase(SWMM_PHASE_STEP_ACCEPTED, phase_start, dt_next);
        if (materialCheckpointNetwork()) {
            router_.acceptCheckpointBoundary(ctx_);
            split_->material_pair->checkpoint_accepted = true;
        }
        return SWMM_OK;
    } catch (const std::exception& e) {
        checkpoint_ready_ = false;
        if (split_ && split_->material) {
            split_->failed = true;
            if (split_->material_issuer)
                split_->material_issuer->fail("Material engine step failed; state retained.");
            if (split_->material_producer)
                split_->material_producer->fail("Material engine step failed; state retained.");
            const auto& pair = split_->material_pair;
            auto* peer = pair ? (split_->role == SWMM_SPLIT_NETWORK ? pair->surface : pair->network)
                              : nullptr;
            if (peer && peer->split_) {
                peer->split_->failed = true;
                if (peer->split_->material_issuer)
                    peer->split_->material_issuer->fail(
                        "Material peer step failed; state retained.");
                if (peer->split_->material_producer)
                    peer->split_->material_producer->fail(
                        "Material peer step failed; state retained.");
            }
        }
#ifdef OPENSWMM_HAS_2D
        if (live_passive_exchange_)
            live_passive_exchange_->fail("Live passive exchange engine step failed.");
#endif
        set_error(SWMM_ERR_WRONG_STATE, e.what());
        return SWMM_ERR_WRONG_STATE;
    }
}

// ============================================================================
// stepRunoff() — Phase A: runoff sub-stepping
// ============================================================================

/**
 * @brief Execute Phase A: runoff sub-stepping.
 *
 * @details Runs multiple runoff substeps per routing step using variable
 *          timestep control (matching legacy runoff_getTimeStep).
 *          Updates rain gages, climate, snowmelt, runoff, infiltration,
 *          groundwater, LIDs, quality buildup/washoff.
 *
 * @param dt_routing  Routing timestep (seconds).
 */
void SWMMEngine::stepRunoff(double dt_routing) {
    // ================================================================
    // PHASE A: RUNOFF WITH INDEPENDENT CLOCK (matching legacy)
    //
    // Legacy architecture (runoff.c + routing.c):
    //   1. runoff_execute() advances on its OWN clock (300s wet / 3600s dry)
    //   2. At each routing step, addWetWeatherInflows() INTERPOLATES:
    //        f = (routingTime - OldRunoffTime) / (NewRunoffTime - OldRunoffTime)
    //        q = (1 - f) * oldRunoff + f * newRunoff
    //   3. This produces smooth lateral inflows that ramp linearly between
    //      runoff evaluation boundaries.
    //
    // Without this, computing runoff at every 5-sec routing step produces
    // 15-18% higher peak rates (same volume, sharper peaks).
    // ================================================================

    // --- Phase 1: Advance runoff clock if needed ---
    // Legacy: while (NewRunoffTime < nextRoutingTime) runoff_execute();
    // Runoff must catch up past the END of this routing step so that
    // infil/evap/runoff reflect the interval STARTING at the report
    // boundary. Legacy uses strict < (swmm5.c execRouting).
    //
    // Clamp the step end to the simulation end, matching legacy
    // swmm5.c::execRouting(). Without this clamp, floating-point drift can
    // leave the step end slightly above the total duration while
    // new_runoff_time_ has already been clamped to it inside this loop body
    // — causing the while-loop to fire indefinitely with dt_runoff = 0.
    // PARITY: use the legacy-exact TotalDuration (swmm5.c:3198-3200) — the
    // combined-serial product (end-start)*86400 rounds differently and
    // perturbs the final clipped runoff step (see totalDurationMs()).
    const double total_sec_clamp = ctx_.options.totalDurationMs() / 1000.0;
    // The trigger itself is legacy's, on the ms clocks (swmm5.c execRouting:
    // nextRoutingTime = NewRoutingTime + 1000*routingStep, clamped to
    // RoutingDuration; while (NewRunoffTime < nextRoutingTime)). The
    // seconds clocks carry their own accumulated rounding, and a routing
    // step ending exactly on a runoff boundary came out an ulp past it —
    // one extra runoff step, a step early, on rtk-long-r3-only at day 114.
    const double next_routing_ms =
        std::min(ctx_.elapsed_ms + 1000.0 * dt_routing, ctx_.options.totalDurationMs());
    while (new_runoff_ms_ < next_routing_ms) {
        // Self-time sections of this substep ([PERF-HYD] under OPENSWMM_PERF=1):
        // runoff_step is the whole body, each section below is stopped before
        // the next starts, and the kernels' own timers (runoff, lid,
        // groundwater, subcatch_snow) are subtracted from the section they
        // run in.
        perf::ProcessTimer step_timer(perf::ProcessPhase::runoff_step);
        perf::ProcessTimer t_prep(perf::ProcessPhase::runoff_prep);
        // Save old runoff/runon/conc + GW/snow/LID-drain state for interpolation
        // at the RUNOFF step cadence (matching legacy subcatch_setOldState +
        // lid_setOldGroupState, which legacy calls inside runoff_execute — NOT
        // per routing step). subcatches.save_state() snapshots
        // old_runoff/old_runon_inflow/conc_old; the rest is saved separately
        // (not covered by save_state). This is the ONLY place the subcatch
        // old-state is taken (see SimulationContext::save_state()).
        // lid_drain_flow is zeroed after the roll (legacy lid.c:1341-1342) and
        // re-accumulated by the A6b drain-routing loop later this substep.
        ctx_.subcatches.save_state();
        // The MSX species mirror of conc_old. save_state() only knows the
        // pollutant arrays, so the species washoff concentration is rolled
        // here, on the same runoff cadence, for the same reason: the delivery
        // seam interpolates between the two runoff steps and needs both ends.
        if (ctx_.reactions.surface.active())
            ctx_.reactions.surface.washoff_conc_old = ctx_.reactions.surface.washoff_conc;
        for (int i = 0; i < ctx_.n_subcatches(); ++i) {
            if (ownsSpatialSource(i))
                continue;
            auto ui = static_cast<std::size_t>(i);
            ctx_.subcatches.old_gw_flow[ui] = ctx_.subcatches.gw_flow[ui];
            // legacy gw->oldFlow = gw->newFlow: the RATE, not the cfs product.
            if (ui < old_gw_rate_.size())
                old_gw_rate_[ui] = (ui < groundwater_.state().gw_flow.size())
                                       ? groundwater_.state().gw_flow[ui]
                                       : 0.0;
            ctx_.subcatches.old_snow_depth[ui] = ctx_.subcatches.snow_depth[ui];
            ctx_.subcatches.old_lid_drain_flow[ui] = ctx_.subcatches.lid_drain_flow[ui];
            ctx_.subcatches.lid_drain_flow[ui] = 0.0;
        }
        // legacy lid_setOldGroupState: each unit's oldDrainFlow = newDrainFlow
        // — the underdrain hysteresis memory the kernel reads this step and
        // the "old" end of the routing-step drain interpolation.
        for (int t = 0; t < lid_.numGroups(); ++t) {
            auto& g = lid_.group(t);
            for (int u = 0; u < g.count; ++u) {
                auto uu = static_cast<std::size_t>(u);
                if (ownsSpatialSource(g.subcatch_idx[uu]))
                    continue;
                g.old_drain_flow[uu] = g.drain_flow[uu];
            }
        }

        // Advance runoff clock. legacy runoff.c:177 forms the PREVIOUS step's
        // span first; runoff_getOutfallRunon divides the routed outfall
        // volume by it (not by the step about to be taken).
        prev_runoff_step_sec_ = (new_runoff_ms_ - old_runoff_ms_) / 1000.0;
        old_runoff_time_ = new_runoff_time_;
        old_runoff_ms_ = new_runoff_ms_; // legacy runoff.c:229
        // Run-on for THIS step (legacy runoff.c:247-253: outfall runon, then
        // upstream runoff and LID drains, right after the old-state roll).
        // It used to be assembled at the END of the previous step, so the
        // outfall volume routed during the routing steps since then reached
        // the subcatchment one runoff step late.
        assembleRunon();
        // legacy runoff.c:180 currentDate = getDateTime(NewRunoffTime) =
        // StartDateTime + (elapsedMsec + 1)/1000 s (swmm5.c getDateTime):
        // the step's start on the ms clock plus one millisecond. The
        // interpolated climate lookups (temperature series) see that
        // millisecond.
        double abs_time =
            datetime::addSeconds(ctx_.options.start_date, (old_runoff_ms_ + 1.0) / 1000.0);

        // Gap #26: clear LID drain quality node accumulators each runoff step.
        // They are repopulated in A6b and consumed each routing step by addWetWeatherLoads().
        // A4: water age keeps this alive at zero pollutants. The drain
        // volume accumulator is the age's mixing denominator, so the two
        // must be cleared and refilled on the same cadence.
        // The drain's WATER channel is cleared on this cadence regardless of
        // quality — it is what carries the drain into the network at all.
        std::fill(ctx_.nodes.lid_drain_inflow.begin(), ctx_.nodes.lid_drain_inflow.end(), 0.0);
        if (ctx_.n_pollutants() > 0 || ctx_.reactions.n_species() > 0 || ctx_.options.water_age ||
            ctx_.options.heat_transport) {
            // legacy lid_addDrainInflow interpolates the drain's water AND
            // its load between the previous and current runoff steps at
            // every routing step. Keep the outgoing step's rates as the
            // "old" ends of that pair before zeroing for the refill; on a
            // sharp first flush the constant current-rate form delivered
            // the pulse one full runoff step early
            // (swmm-5-model-with-lid-but-no-bottom-infiltration's node
            // XXXXX00035: v6 899 mg/L at period 8 against legacy ~0, with
            // legacy's 999 arriving at period 9).
            ctx_.nodes.lid_drain_qual_load_old = ctx_.nodes.lid_drain_qual_load;
            msxsurf::rollLidDrain(ctx_);
            ctx_.nodes.lid_drain_qual_vol_old = ctx_.nodes.lid_drain_qual_vol;
            std::fill(ctx_.nodes.lid_drain_qual_load.begin(), ctx_.nodes.lid_drain_qual_load.end(),
                      0.0);
            std::fill(ctx_.nodes.lid_drain_qual_vol.begin(), ctx_.nodes.lid_drain_qual_vol.end(),
                      0.0);
            std::fill(ctx_.water_age_state.node_lid_drain_age_vol_in.begin(),
                      ctx_.water_age_state.node_lid_drain_age_vol_in.end(), 0.0);
            std::fill(ctx_.heat_state.node_lid_drain_temp_vol_in.begin(),
                      ctx_.heat_state.node_lid_drain_temp_vol_in.end(), 0.0);
        }

        // Current-step rainfall flag (legacy IsRaining): set BEFORE the timestep
        // is chosen, from this step's gage state.  has_runoff_/has_snow_ are
        // members carrying the PREVIOUS step's state (legacy HasRunoff/HasSnow).
        bool is_raining = false;

        t_prep.stop();
        perf::ProcessTimer t_weather(perf::ProcessPhase::runoff_weather);
        // A1. Update rain gages and detect rainfall
        gage::updateAllGages(ctx_, abs_time);
        for (int g = 0; g < ctx_.n_gages(); ++g) {
            if (ctx_.gages.rainfall[static_cast<std::size_t>(g)] > 0.0)
                is_raining = true;
        }
        // SP4 (SR-2d re-port): a RUNOFF grid override may supply rainfall
        // even when the gages read zero. Detect it here so the runoff clock
        // uses the wet step (matching the equivalent gage-driven run);
        // otherwise the nonlinear reservoir diverges on the coarser dry step.
        // No-op when no subcatchment rainfall forcing is staged.
        if (!is_raining) {
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                if (ui < ctx_.forcing.subcatch_rainfall_mode.size() &&
                    ctx_.forcing.subcatch_rainfall_mode[ui] != ForcingMode::NONE &&
                    ctx_.forcing.subcatch_rainfall_value[ui] > 0.0) {
                    is_raining = true;
                    break;
                }
            }
        }

        // A2. Update climate state
        int doy = datetime::dayOfYear(abs_time);
        int mon = datetime::monthOfYear(abs_time) - 1;
        int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));

        // A2a. Temperature source (before updateDailyClimate so
        //       Hargreaves/gamma/ea use the current temperature)
        if (ctx_.climate_state.temp_ts_index >= 0) {
            // Temperature from timeseries
            auto& tbl =
                ctx_.tables.tables[static_cast<std::size_t>(ctx_.climate_state.temp_ts_index)];
            ctx_.climate_state.temperature_src = table_lookup_cursor(tbl, abs_time);
            // legacy setTemp: an SI deck's series is degC, converted to the
            // degF the engine runs on before the (already scaled) monthly
            // adjustment is added.
            if (unit_sys == 1)
                ctx_.climate_state.temperature_src =
                    (9. / 5.) * ctx_.climate_state.temperature_src + constants::F_AT_0C;
            ctx_.climate_state.temperature_src += ctx_.climate_state.adjust_temp[mon];
        } else if (ctx_.options.temp_source == 2 && climate_file_.isOpen()) {
            // Temperature from climate file (Gap #9: sub-daily interpolation of
            // the daily extremes, #14)
            climate::DailyClimateRecord rec;
            if (climate_file_.getRecord(abs_time, rec)) {
                // legacy updateFileValues (climate.c:1127-1132) keeps EACH
                // variable's last value on a day the file leaves it missing;
                // requiring both used to freeze tmin whenever only tmax was
                // missing, and the reverse.
                if (!std::isnan(rec.tmin))
                    ctx_.climate_state.file_tmin = rec.tmin;
                if (!std::isnan(rec.tmax))
                    ctx_.climate_state.file_tmax = rec.tmax;
                {
                    double tmin =
                        ctx_.climate_state.file_tmin + ctx_.climate_state.adjust_temp[mon];
                    double tmax =
                        ctx_.climate_state.file_tmax + ctx_.climate_state.adjust_temp[mon];
                    ctx_.climate_state.temp_range = tmax - tmin;

                    if (doy != ctx_.climate_state.last_temp_doy) {
                        // New day: update sunrise/sunset params and roll over prev max.
                        auto& cs = ctx_.climate_state;
                        const bool had_day = cs.has_minmax;
                        const double prev_hrss = cs.hrss;
                        cs.prev_tmax = had_day ? cs.tmax_daily : tmax;
                        cs.tmin_daily = tmin;
                        cs.tmax_daily = tmax;
                        cs.has_minmax = true;
                        cs.last_temp_doy = doy;
                        climate::updateTempTimes(cs, doy);
                        // legacy setTemp: a new day's extremes enter the Hargreaves
                        // moving average once (updateTempMoveAve, climate.c:1168).
                        if (cs.evap_method == climate::EvapMethod::TEMPERATURE)
                            climate::pushDailyTemperature(cs, tmin, tmax);
                        // #14: the night runs from this day's maximum to the
                        // NEXT day's minimum at its sunrise, the morning from
                        // the previous day's maximum at its hour. Without a
                        // record for tomorrow the night ends at this day's
                        // minimum.
                        cs.prev_hrss = had_day ? prev_hrss : cs.hrss;
                        cs.next_hrsr = climate::sunriseHour(cs, doy + 1);
                        cs.next_tmin = tmin;
                        climate::DailyClimateRecord next;
                        if (climate_file_.getNextDayRecord(abs_time, next) &&
                            !std::isnan(next.tmin)) {
                            const int mon_next = datetime::monthOfYear(abs_time + 1.0) - 1;
                            cs.next_tmin = next.tmin + cs.adjust_temp[mon_next];
                        }
                    } else {
                        // Same day: refresh min/max (unchanged; tmax may update).
                        ctx_.climate_state.tmin_daily = tmin;
                        ctx_.climate_state.tmax_daily = tmax;
                    }

                    // Sub-daily interpolation (Gap #9, #14).
                    // hour = fractional part of OADate × 24.
                    double hour = (abs_time - std::floor(abs_time)) * 24.0;
                    ctx_.climate_state.temperature_src =
                        climate::getSubdailyTemp(ctx_.climate_state, hour);
                }
            }
        }

        // A2a'. Climate temperature forcing — applied before
        // updateDailyClimate so gamma/ea use the forced value. Hargreaves
        // uses the climate file's daily extremes, as legacy's does.
        // An OVERRIDE prescription replaces the data-source value (and
        // bypasses monthly adjustments by design); ADD augments it. The
        // source/default base (temperature_src) is resolved fresh each step so
        // a one-shot or cleared forcing reverts to the source rather than
        // sticking at the last forced value.
        ctx_.climate_state.temperature =
            ctx_.forcing.effective_temperature(ctx_.climate_state.temperature_src);

        climate::updateDailyClimate(ctx_.climate_state, doy, mon);

        // A2b'. Seasonal snowmelt coefficients. Legacy recomputes these once
        // a day, from setTemp in climate.c:1176-1180, and NOTHING in this
        // engine called the modern equivalent: `dhm` stayed at its
        // `assign(0.0)` value, so `imelt = dhm * (temp - tbase)` was
        // identically zero and the degree-day melt term never fired on any
        // deck. Only rain-on-snow melt could produce water. The unit suite
        // did not catch it because every snow gate calls setMeltCoeffs
        // itself before stepping the solver.
        if (doy != last_melt_doy_) {
            last_melt_doy_ = doy;
            snow_.setMeltCoeffs(doy);
        }

        // A2b. Evaporation from timeseries or climate file (legacy setEvap).
        //      TIMESERIES is step-wise: the rate changes only when the date
        //      reaches NextEvapDate (climate.c setEvap / setNextEvapDate) —
        //      it was interpolated between entries before, which put a
        //      ramp where legacy has a step (w-wo-pp: 0.417 in/day reported
        //      against legacy's 0.5 an hour before the series drops to 0).
        if (ctx_.climate_state.evap_method == climate::EvapMethod::TIMESERIES &&
            ctx_.climate_state.evap_ts_index >= 0) {
            if (abs_time >= ctx_.climate_state.next_evap_date)
                ctx_.climate_state.evap_rate =
                    ctx_.climate_state.next_evap_rate / ucf::Ucf[ucf::EVAPRATE][unit_sys];
            // Floored at zero like climate::updateDailyClimate (#292).
            ctx_.climate_state.evap_rate =
                std::max(0.0, ctx_.climate_state.evap_rate + ctx_.climate_state.adjust_evap[mon]);
        } else if (ctx_.climate_state.evap_method == climate::EvapMethod::PAN &&
                   climate_file_.isOpen()) {
            // Pan evaporation from climate file × monthly pan coefficient
            climate::DailyClimateRecord rec;
            if (climate_file_.getRecord(abs_time, rec) && !std::isnan(rec.evap)) {
                // rec.evap is in user units (in/day US, mm/day SI)
                ctx_.climate_state.evap_rate = rec.evap / ucf::Ucf[ucf::EVAPRATE][unit_sys];
                ctx_.climate_state.evap_rate *= ctx_.options.pan_coeff[mon];
                ctx_.climate_state.evap_rate = std::max(
                    0.0, ctx_.climate_state.evap_rate + ctx_.climate_state.adjust_evap[mon]);
            }
        }
        // legacy climate_setState ends by advancing NextEvapDate past the
        // current date (every evaporation type); runoff_getTimeStep then
        // clamps the runoff step so it never crosses it.
        setNextEvapDate(abs_time);

        // A2b'. System-wide evaporation forcing — applied after all evap
        // sources and monthly adjustments so the prescription is final.
        // Per-subcatchment PET forcing still takes precedence downstream
        // (effective_evap_rate in the runoff/LID/GW solvers).
        ctx_.climate_state.evap_rate =
            ctx_.forcing.effective_climate_evap(ctx_.climate_state.evap_rate);

        // A2c. Wind speed lookup
        if (ctx_.options.wind_type == 0) {
            // legacy setWind: Wind.ws = Wind.aws[mon-1] / UCF(WINDSPEED)
            // (km/hr -> mph on an SI deck).
            ctx_.climate_state.wind_speed_src =
                ctx_.options.wind_speed[mon] / ucf::UCF(ucf::WINDSPEED, ctx_.options);
        } else if (ctx_.options.wind_type == 1 && climate_file_.isOpen()) {
            // Wind from climate file
            climate::DailyClimateRecord rec;
            if (climate_file_.getRecord(abs_time, rec) && !std::isnan(rec.wind)) {
                ctx_.climate_state.wind_speed_src = rec.wind;
            }
        }
        // A2c'. Climate wind forcing (OVERRIDE replaces, ADD augments). The
        // source/default base (wind_speed_src) is resolved fresh each step so
        // a one-shot or cleared forcing reverts to the source.
        ctx_.climate_state.wind_speed =
            ctx_.forcing.effective_wind(ctx_.climate_state.wind_speed_src);

        // A2c''. H2: relative humidity. ClimateState::humidity has carried a
        // 50 % default since before the transport program with NO writer
        // anywhere; SurfaceExchange is its first consumer, so this is where
        // it starts being real. CONSTANT/MONTHLY read the monthly array;
        // TIMESERIES looks the table up. A DEWPOINT deck stores dew-point
        // temperature (project units) and is converted to RH here from the
        // effective air temperature: RH = 100·e_s(Td)/e_s(Ta).
        {
            double h = ctx_.options.humidity[mon];
            if (ctx_.climate_state.humidity_ts_index >= 0) {
                auto& tbl =
                    ctx_.tables
                        .tables[static_cast<std::size_t>(ctx_.climate_state.humidity_ts_index)];
                h = table_lookup_cursor(tbl, abs_time);
            }
            if (ctx_.options.humidity_var == 1) {
                // Dew point: SI decks author degC, US decks degF; the air
                // temperature is held in degF internally.
                const double td_c = (unit_sys == 1) ? h : (h - constants::F_AT_0C) * 5.0 / 9.0;
                const double ta_c =
                    (ctx_.climate_state.temperature - constants::F_AT_0C) * 5.0 / 9.0;
                using openswmm::transport::heat::saturationVapourPressure;
                h = 100.0 * saturationVapourPressure(td_c) / saturationVapourPressure(ta_c);
            }
            ctx_.climate_state.humidity = std::clamp(h, 0.0, 100.0);
        }

        // The hourly meteorology source precedes legacy temperature, wind
        // and humidity sources. Runtime prescriptions retain highest priority.
        if (!ctx_.snowpacks.meteorology.empty()) {
            std::array<double, 5> met;
            const auto error = ctx_.snowpacks.meteorology.average(abs_time, 1, met);
            if (!error.empty())
                throw std::runtime_error(error);
            ctx_.climate_state.temperature = ctx_.forcing.effective_temperature(
                met[0] * constants::F_PER_C + constants::F_AT_0C);
            ctx_.climate_state.wind_speed = ctx_.forcing.effective_wind(met[2] / .44704);
            ctx_.climate_state.humidity = met[1];
            const double ta = ctx_.climate_state.temperature;
            ctx_.climate_state.ea = 8.1175e6 * std::exp(-7701.544 / (ta + 405.0265));
        }

        // A2d. Monthly adjustment factors
        ctx_.climate_state.infil_factor = ctx_.adjust_hydcon[mon];

        // A2e. Recovery pattern lookup (monthly pattern for soil recovery)
        if (ctx_.climate_state.recovery_pat_index >= 0) {
            auto ui = static_cast<std::size_t>(ctx_.climate_state.recovery_pat_index);
            if (ui < ctx_.patterns.factors.size()) {
                const auto& facs = ctx_.patterns.factors[ui];
                auto umon = static_cast<std::size_t>(mon);
                ctx_.climate_state.recovery_factor = (umon < facs.size()) ? facs[umon] : 1.0;
            }
        }

#ifdef OPENSWMM_HAS_2D
        // The 2D integrates exactly the rates this runoff step applies, from
        // its start, so mesh and subcatchments receive the same gage depth.
        if (surface_router_.isActive())
            surface_router_.bookGageRates(ctx_, old_runoff_ms_ / 1000.0);
        if (split_ && split_->role == SWMM_SPLIT_NETWORK && split_->source_count)
            split_->weather.push_back({old_runoff_ms_ / 1000.0, ctx_.gages.rainfall});
#endif

        // A2z. [FILES] USE RUNOFF — replace this runoff substep with the
        // next record from the runoff interface file (legacy
        // runoff_execute(): gage + climate state above still update; the
        // record supplies runoff/evap/infil/GW state and its own timestep,
        // which drives the runoff clock exactly like legacy
        // runoff_readFromFile()).
        if (runoff_iface_file_ && runoff_iface_file_->isOpen() &&
            ctx_.files.runoff_mode == FileMode::USE) {
            double file_dt = 0.0;
            if (!runoff_iface_file_->readResults(ctx_, &file_dt)) {
                // Legacy ERR 327 is fatal: holding the last state would
                // silently complete a simulation with missing runoff data.
                ctx_.errors.push_back(format_error(ERR_RUNOFF_IFACE_EOF, ""));
                throw std::runtime_error(ctx_.errors.back());
            }
            if (file_dt <= 0.0)
                file_dt = 1.0;
            new_runoff_time_ = old_runoff_time_ + file_dt;
            new_runoff_ms_ = new_runoff_ms_ + 1000.0 * file_dt;
            const double total_ms_use = ctx_.options.totalDurationMs();
            const double total_sec_use = total_ms_use / 1000.0;
            if (new_runoff_time_ > total_sec_use)
                new_runoff_time_ = total_sec_use;
            if (new_runoff_ms_ > total_ms_use)
                new_runoff_ms_ = total_ms_use;

            // RDII stays on its internal path (legacy computes RDII
            // independently of the runoff file) unless USE RDII overrides.
            // IGNORE_RAINFALL suppresses RDII too (legacy rain_open gates it).
            if (!ctx_.options.ignore_rdii && !ctx_.options.ignore_rainfall &&
                !(rdii_iface_file_.isOpen() && !rdii_iface_file_.isWriting())) {
                rdii_.advance(ctx_, new_runoff_time_);
            }
            continue; // file replaces snowmelt/runoff/GW/LID/quality steps
        }

        // Compute variable runoff timestep
        double dt_runoff = computeRunoffTimestep(abs_time, is_raining, has_runoff_, has_snow_);
        if (dt_runoff <= 0.0)
            dt_runoff = 1.0;
        dt_runoff = surface::ueb::nextSnowBoundary(ctx_, old_runoff_time_, dt_runoff);

        // Update runoff clock
        new_runoff_time_ = old_runoff_time_ + dt_runoff;
        // PARITY: ms mirror with the exact legacy ops (runoff.c:230-237):
        //   NewRunoffTime += (double)(1000 * runoffStep);
        //   if > TotalDuration: runoffStep = (TotalDuration-OldRunoffTime)/1000
        //                       NewRunoffTime = TotalDuration
        // TotalDuration is (End-Start)*MSECperDAY (project.c), formed here
        // directly in ms — NOT 1000*total_sec, which rounds differently.
        new_runoff_ms_ = new_runoff_ms_ + 1000.0 * dt_runoff;
        // Total simulation duration — legacy-exact TotalDuration
        // (swmm5.c:3198-3200; see SimulationOptions::totalDurationMs()).
        const double total_ms = ctx_.options.totalDurationMs();
        double total_sec = total_ms / 1000.0;
        if (new_runoff_time_ > total_sec) {
            dt_runoff = (total_ms - old_runoff_ms_) / 1000.0; // legacy runoff.c:235
            new_runoff_time_ = total_sec;
        }
        if (new_runoff_ms_ > total_ms)
            new_runoff_ms_ = total_ms;
        // A continuation record ends a runoff step at its time too, as the end does.
        if (const double record_ms = nextContinuationRecordMs(); new_runoff_ms_ > record_ms) {
            dt_runoff = (record_ms - old_runoff_ms_) / 1000.0;
            new_runoff_time_ = record_ms / 1000.0;
            new_runoff_ms_ = record_ms;
        }

        // Legacy runoff.c:241: book the resolved rates once, after the
        // actual runoff duration is known. USE RUNOFF returns before this
        // update in legacy and retains its zero history here as well.
        gage::updatePastRain(ctx_, static_cast<int>(dt_runoff));

        // A2a. RDII convolution at wet weather step (matching legacy RdiiStep = WetStep).
        //      Legacy pre-computes RDII in createRdiiFile() at WetStep cadence;
        //      we compute here using each UH group's assigned rain gage.
        //      Results are buffered in rdii_ and applied during routing.
        //      IGNORE_RAINFALL suppresses RDII too (legacy rain_open gates it).
        if (!ctx_.options.ignore_rdii && !ctx_.options.ignore_rainfall) {
            if (rdii_iface_file_.isOpen() && !rdii_iface_file_.isWriting()) {
                // [FILES] USE RDII: UH computation bypassed — flows come
                // straight from the interface file in stepRouting() B2a
                // (legacy rdii_openRdii() skips createRdiiFile()).
            } else {
                rdii_.advance(ctx_, new_runoff_time_);
            }
        }

        t_weather.stop();
        perf::ProcessTimer t_snow(perf::ProcessPhase::runoff_snow);
        // A3. Snowmelt — per-subcatchment precipitation split into rain vs.
        //     snow, accumulation + plowing, then melt and per-subcatch net
        //     precip wiring (Gap #18/#20). Matches legacy runoff.c:
        //     snow_plowSnow() each runoff step, then subcatch_getRunoff →
        //     getNetPrecip → snow_getSnowMelt with that subcatchment's own
        //     rainfall/snowfall.
        // IGNORE_SNOWMELT: skip the whole snow accumulation/plow/melt path
        // (legacy runoff.c:254 snow_plowSnow skip + gage.c:517 precip split).
        // The runoff solver then falls back to raw gage precip via the matching
        // guard in Runoff.cpp execute() (subcatch.c:784), so snow_net_* being
        // left stale is harmless.
        if (!ctx_.options.ignore_snow_melt) {
            // Per-subcatchment rain/snow assembly (ft/sec). The gage value
            // is split by air temperature vs. the dividing temperature;
            // rainfall and snowfall forcing channels then resolve on their
            // respective components.
            auto un_sc = static_cast<std::size_t>(ctx_.n_subcatches());
            snow_rain_.assign(un_sc, 0.0);
            snow_snow_.assign(un_sc, 0.0);
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                if (ownsSpatialSource(i))
                    continue;
                auto ui = static_cast<std::size_t>(i);
                if (ctx_.subcatches.snowpack[ui] < 0)
                    continue;
                // Single source of truth for the split (gage.c:513-523 parity):
                // applies the IgnoreSnowmelt guard, the temperature test, the
                // gage snow catch factor, and the subcatchment scale factors.
                // Returns ft/sec.
                gage::PrecipSplit p = gage::splitPrecip(ctx_, ui);
                // Forcing channels resolve on top. effective_rainfall() takes
                // user units, so convert out and back — only when a forcing
                // is set, the round trip not being a floating-point identity;
                // the snowfall channel already stores ft/sec.
                snow_rain_[ui] = p.rainfall;
                if (ui < ctx_.forcing.subcatch_rainfall_mode.size() &&
                    ctx_.forcing.subcatch_rainfall_mode[ui] != ForcingMode::NONE) {
                    double rain_inhr = p.rainfall * ucf::Ucf[ucf::RAINFALL][0];
                    rain_inhr = ctx_.forcing.effective_rainfall(ui, rain_inhr);
                    snow_rain_[ui] = rain_inhr / ucf::Ucf[ucf::RAINFALL][0];
                }
                snow_snow_[ui] = ctx_.forcing.effective_snowfall(ui, p.snowfall);
            }

            // S2b — hand the snow solver what it needs to carry water age.
            // A scalar in, nothing out: hydrology keeps no dependency on the
            // transport layer, the same way `season` is handed in. Set
            // BEFORE plowSnow, because plowSnow is where snowfall is mixed
            // into the pack at its source age.
            {
                auto& snow_soa = snow_.state();
                snow_soa.track_age = ctx_.options.water_age;
                snow_soa.precip_age =
                    ctx_.water_age_config.global_age[static_cast<int>(WaterAgeSource::RAINFALL)];
            }

            // Accumulation + plowing BEFORE melt (legacy runoff.c:254).
            static_cast<surface::SnowModel&>(snow_).plowSnow(ctx_, dt_runoff, snow_snow_.data());

            static_cast<surface::SnowModel&>(snow_).execute(
                ctx_, dt_runoff, ctx_.climate_state.temperature, ctx_.climate_state.wind_speed,
                snow_rain_.data(), snow_snow_.data(), ctx_.climate_state.gamma,
                ctx_.climate_state.ea);
            const double snow_date =
                ctx_.options.start_date + old_runoff_time_ / constants::SEC_PER_DAY;
            if (const auto error = surface::ueb::advanceSubcatchments(
                    ctx_, snow_.state(), snow_date, old_runoff_time_, dt_runoff, snow_rain_.data(),
                    snow_snow_.data());
                !error.empty())
                throw std::runtime_error(error);

            // A3a (Gap #20): Build per-subcatch snow-modified net precip.
            // netPrecip[i] = imelt[i] + rainfall*(1-asc[i])  (matching legacy)
            // Combined imperv = area-weighted avg of plowable + non-plowable imperv.
            const auto& soa = snow_.state();
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                if (ownsSpatialSource(i))
                    continue;
                auto ui = static_cast<std::size_t>(i);
                if (ctx_.subcatches.snowpack[ui] < 0)
                    continue;

                double rainfall_ft = snow_rain_[ui];

                auto plow_idx =
                    static_cast<std::size_t>(i * snow::N_SUBAREAS + snow::SNOW_PLOWABLE);
                auto imperv_idx =
                    static_cast<std::size_t>(i * snow::N_SUBAREAS + snow::SNOW_IMPERV);
                auto perv_idx = static_cast<std::size_t>(i * snow::N_SUBAREAS + snow::SNOW_PERV);

                double fPlow = soa.fArea[plow_idx];
                double fImperv = soa.fArea[imperv_idx];
                // legacy snow.c:570-575 divides the blend by the
                // subcatchment's fracImperv (fPlow + fImperv up to an ulp).
                double fTotalI = ctx_.subcatches.frac_imperv[ui];

                double net_plow = soa.imelt[plow_idx] + rainfall_ft * (1.0 - soa.asc[plow_idx]);
                double net_imperv =
                    soa.imelt[imperv_idx] + rainfall_ft * (1.0 - soa.asc[imperv_idx]);
                double net_perv = soa.imelt[perv_idx] + rainfall_ft * (1.0 - soa.asc[perv_idx]);
                if (soa.external[ui]) {
                    net_plow = soa.external_net[plow_idx];
                    net_imperv = soa.external_net[imperv_idx];
                    net_perv = soa.external_net[perv_idx];
                }

                ctx_.subcatches.snow_net_imperv[ui] =
                    (fTotalI > 0.0) ? (net_plow * fPlow + net_imperv * fImperv) / fTotalI
                                    : net_plow;
                ctx_.subcatches.snow_net_perv[ui] = net_perv;

                // S2: the MELT-ONLY part, under the identical area blend.
                // Arriving water under a pack is two different waters —
                // meltwater at 0 C carrying the pack's age, and rain that
                // reached the ground through the snow-free fraction — and
                // their sum cannot say what either is worth. The split is a
                // local here; publishing it follows A4's precedent rather
                // than having transport reconstruct it.
                ctx_.subcatches.snow_melt_imperv[ui] =
                    (fTotalI > 0.0)
                        ? (soa.imelt[plow_idx] * fPlow + soa.imelt[imperv_idx] * fImperv) / fTotalI
                        : soa.imelt[plow_idx];
                ctx_.subcatches.snow_melt_perv[ui] = soa.imelt[perv_idx];

                // S2b — the AGE of that meltwater, under the identical
                // blend. Weighted by melt VOLUME rather than by area alone:
                // the impervious value mixes plowable and non-plowable melt,
                // and two surfaces contributing different rates do not
                // contribute their ages equally. Weighting by area would be
                // the same expression as the rate blend and would still be
                // wrong, because an age is an intensive property of the
                // water and the rate is not.
                if (soa.track_age) {
                    const double m_plow = soa.imelt[plow_idx] * fPlow;
                    const double m_imp = soa.imelt[imperv_idx] * fImperv;
                    const double m_sum = m_plow + m_imp;
                    ctx_.subcatches.snow_melt_age_imperv[ui] =
                        (m_sum > 0.0)
                            ? (soa.out_age[plow_idx] * m_plow + soa.out_age[imperv_idx] * m_imp) /
                                  m_sum
                            : soa.out_age[plow_idx];
                    ctx_.subcatches.snow_melt_age_perv[ui] = soa.out_age[perv_idx];
                }
            }

            // Legacy newSnowDepth (subcatch.c:816): the per-subcatch SWE
            // snapshot is taken each runoff step so the reporter can blend
            // old/new to the report instant (subcatch.c:888-890). Same
            // recompute as the API getter.
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                if (ownsSpatialSource(i))
                    continue;
                auto ui = static_cast<std::size_t>(i);
                ctx_.subcatches.snow_depth[ui] = subcatchSnowDepth(i);
            }
        }

        // A3b. The N-PERV / DSTORE / INFIL monthly patterns are applied where
        // legacy applies them — inside the runoff kernel, per subarea, per
        // runoff step (adjustSubareaParams / infil_setInfilFactor). Scaling
        // ctx_.subcatches.n_perv / .ds_perv here did nothing for the solve
        // (RunoffSoA snapshots both in init() and never re-reads them) and
        // wrote the adjusted values back over the authored ones, which the
        // .inp writer and the C API then reported as the user's input.

        t_snow.stop();
        // A4. Runoff (computes subcatches.runoff[i] = newRunoff rate)
        //     Runoff solver is self-contained; output is subcatches.runoff[i].
        //     Routing picks it up via Phase 2 interpolation → nodes.runoff_inflow[].
        // SR-6: advance the two perturbed runoff members through the SAME
        // kernel call with the SAME arguments, BEFORE the deterministic run
        // (they read this step's deterministic runon/snow/gw inputs and leave
        // solver + ctx exactly as found). Only when gage-level soft rain is
        // active, so every other run is untouched.
        // (The 1D ROM and its soft-rain state are declared inside the
        // OPENSWMM_HAS_2D block on this line -- the documented pre-existing
        // quirk -- so the probe is gated the same way.)
#ifdef OPENSWMM_HAS_2D
        if (soft_rain_1d_active_ && rom1d_runoff_elasticity_enabled_) {
            rom1d_runoff_probe_.step(runoff_, ctx_, dt_runoff, ctx_.climate_state.evap_rate,
                                     ctx_.climate_state.infil_factor,
                                     ctx_.climate_state.recovery_factor, mon,
                                     ordinarySourceOwners());
        }
#endif
        runoff_.execute(ctx_, dt_runoff, ctx_.climate_state.evap_rate,
                        ctx_.climate_state.infil_factor, ctx_.climate_state.recovery_factor, mon,
                        nullptr, nullptr, nullptr, ordinarySourceOwners());
        perf::ProcessTimer t_post(perf::ProcessPhase::runoff_post);

        // A3: subcatchment surface age, immediately after the depths this
        // step produced. Reads the solver's own SoA because
        // ctx.subcatches.ponded_depth is declared but written by NOBODY.
        transport::routeSubcatchmentAge(ctx_, runoff_.soa(), dt_runoff);

        // H5a: the temperature mirror, on the same clock and reading the
        // same SoA. It carries the surface energy balance (D-H5a), so it
        // must see dt_runoff — H2's node/link bindings run on the ROUTING
        // clock and pass their own dt; handing either the other's interval
        // would scale every flux wrongly.
        transport::routeSubcatchmentTemperature(ctx_, runoff_.soa(), dt_runoff);

        // Frozen ground: advance the slabs with this step's infiltration and surface state.
        // The factor they publish limits infiltration in the NEXT runoff step.
        if (ctx_.frozen_ground.enabled())
            advanceFrozenGround(dt_runoff);

        // Update persistent state flags for the NEXT step's timestep selection
        // (legacy runoff.c sets HasRunoff/HasSnow here, after computing runoff,
        // and reads them in the next runoff_getTimeStep call — one-step lag).
        // Keeping wet_step while has_runoff_ holds integrates the recession limb
        // at the fine step legacy uses.
        // Legacy runoff.c:270-271 sets both flags in the same subcatchment
        // loop: HasRunoff from the runoff rate, HasSnow from newSnowDepth.
        // has_snow_ was declared but never assigned, so a snow-covered study
        // area with no rain took the DRY step (23 h on the snowmelt decks)
        // and the melt, which legacy evaluates every WET step, never ran.
        // HasRunoff tests subcatch_getRunoff's RETURN value — the three
        // subareas' runoff over the full area, before the inter-subarea
        // transfer and the LID exchange — not newRunoff (the outlet flow):
        // an impervious subarea routed to the pervious one keeps the WET
        // step alive while it trickles (117-h-h-elements-si-units). A
        // zero-area subcatchment is skipped there (runoff.c:266).
        has_runoff_ = false;
        has_snow_ = false;
        {
            const auto& rsoa = runoff_.soa();
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                if (ownsSpatialSource(i))
                    continue;
                auto usi = static_cast<std::size_t>(i);
                if (ctx_.subcatches.area[usi] == 0.0)
                    continue;
                if (usi < rsoa.subarea_runoff_rate.size() && rsoa.subarea_runoff_rate[usi] > 0.0)
                    has_runoff_ = true;
                if (ctx_.subcatches.snow_depth[usi] > 0.0)
                    has_snow_ = true;
            }
        }

        // A4b. Runoff mass-balance accumulation is deferred to A6c (after the
        // LID routing adjusts subcatches.runoff by −VlidIn/+VlidOut/+drain);
        // accumulating here would capture the pre-LID runoff and miss the LID
        // exchange, leaving the continuity unbalanced (issue #102 D/E).

        // A4b'. Phase 1b auto-save hook — when the runoff interface file
        // is open in SAVE mode, emit one record per substep. saveResults
        // is a cheap no-op when the file is not in SAVE mode, so the
        // unconditional call here costs nothing for ordinary runs.
        saveRunoffIfaceStep(dt_runoff);

        // A4c. Surface quality: buildup + washoff. IGNORE_QUALITY skips all
        //      pollutant buildup/washoff/sweeping (legacy runoff.c:274
        //      `if (IgnoreQuality) continue;`).
        // A4b'. Street sweeping events for this step (legacy runoff.c:283,
        //      surfqual_sweepBuildup). Legacy decides at the step's START
        //      (aDate - lastSwept >= interval, with aDate the step's start)
        //      and sweeps between buildup and washoff; v6 decided after the
        //      step had been added to the clock and swept after the washoff,
        //      one step early and in the wrong order. The decision is made
        //      here; SurfaceSpeciesKernel applies it to every family.
        {
            int np = ctx_.n_pollutants();
            int nlu = ctx_.n_landuses();
            const int nsc = ctx_.n_subcatches();
            ctx_.subcatches.sweep_now.assign(static_cast<std::size_t>(std::max(nsc, 0)) *
                                                 static_cast<std::size_t>(std::max(nlu, 0)),
                                             0);
            // IGNORE_QUALITY: no street sweeping (runoff.c:274).
            if ((np > 0 || msxsurf::active(ctx_)) && nlu > 0 && !ctx_.options.ignore_quality) {
                int sweep_doy = datetime::dayOfYear(abs_time);
                int ss = ctx_.options.sweep_start;
                int se = ctx_.options.sweep_end;
                bool in_season = (ss <= se) ? (sweep_doy >= ss && sweep_doy <= se)
                                            : (sweep_doy >= ss || sweep_doy <= se);
                // legacy landuse.c:377 seeds lastSwept = StartDateTime -
                // sweepDays0; the authored days-since value is the counter.
                auto& last_date = ctx_.subcatches.sweep_last_date;
                auto& days_since = ctx_.subcatches.sweep_last_swept;
                if (last_date.size() != days_since.size()) {
                    const double anchor =
                        (old_runoff_ms_ <= 0.0) ? ctx_.options.start_date : abs_time;
                    last_date.resize(days_since.size());
                    for (std::size_t k = 0; k < days_since.size(); ++k)
                        last_date[k] = anchor - days_since[k];
                }
                if (in_season) {
                    int nlu_sz = static_cast<int>(ctx_.subcatches.sweep_last_swept.size()) /
                                 std::max(nsc, 1);
                    constexpr double MIN_RUNOFF_FTS = 2.31481e-8;
                    for (int i = 0; i < nsc; ++i) {
                        if (ownsSpatialSource(i))
                            continue;
                        auto ui = static_cast<std::size_t>(i);
                        // legacy: Subcatch[j].rainfall <= MIN_RUNOFF
                        if (ui < ctx_.subcatches.rainfall.size() &&
                            ctx_.subcatches.rainfall[ui] > MIN_RUNOFF_FTS)
                            continue;
                        // legacy surfqual.c: no sweeping while the plowable
                        // pack holds more than MIN_TOTAL_DEPTH of snow
                        // (wsnow[IMPERV0]). A UEB-driven subcatchment has no
                        // legacy counterpart and keeps the net-water test.
                        int sp = ctx_.subcatches.snowpack[ui];
                        if (sp >= 0) {
                            constexpr double MIN_TOTAL_DEPTH = 0.004167; // ft
                            const auto& sn = snow_.state();
                            const bool ueb = ui < sn.external.size() && sn.external[ui];
                            if (ueb ? ctx_.subcatches.snow_net_imperv[ui] > 0.0
                                    : sn.wsnow[ui * snow::N_SUBAREAS + snow::SNOW_PLOWABLE] >
                                          MIN_TOTAL_DEPTH)
                                continue;
                        }
                        for (int lu = 0; lu < nlu; ++lu) {
                            auto ulu = static_cast<std::size_t>(lu);
                            double interval = ctx_.landuses.sweep_interval[ulu];
                            if (interval <= 0.0)
                                continue;
                            auto cov_idx = ui * static_cast<std::size_t>(nlu) + ulu;
                            double frac = (cov_idx < ctx_.subcatches.coverage.size())
                                              ? ctx_.subcatches.coverage[cov_idx] / 100.0
                                              : 0.0;
                            if (frac <= 0.0)
                                continue;
                            auto sw_idx =
                                ui * static_cast<std::size_t>(std::max(nlu_sz, nlu)) + ulu;
                            if (sw_idx >= ctx_.subcatches.sweep_last_swept.size())
                                continue;
                            // legacy surfqual.c:228: aDate - lastSwept >= interval
                            if (abs_time - last_date[sw_idx] < interval)
                                continue;
                            last_date[sw_idx] = abs_time;
                            ctx_.subcatches.sweep_now[cov_idx] = 1;
                        }
                    }
                }
                // Keep the readable counter: days since last swept, at this
                // step's start.
                for (std::size_t k = 0; k < days_since.size(); ++k)
                    days_since[k] = abs_time - last_date[k];
            }
        }

        if (!ctx_.options.ignore_quality) {
            stepSurfaceQuality(dt_runoff);
            // BW-MSX: the same buildup / washoff arithmetic over the reactions
            // component's species (separate store, same cadence).
            msxsurf::step(ctx_, dt_runoff, old_runoff_time_);
#ifdef OPENSWMM_HAS_2D
            // S7: the same relations on the 2D cells' land-use coverages —
            // buildup, washoff into the cell rows, sweeping — at the runoff
            // cadence, on the runoff calendar (dry days, sweep season).
            if (surface_router_.surfaceQuality().active()) {
                surface_router_.ensureHostSurface(twoD::ISurfaceSolver::kHostAll);
                surface_router_.stepSurfaceQuality(
                    ctx_, dt_runoff,
                    datetime::addSeconds(ctx_.options.start_date, old_runoff_time_), is_raining);
                // Plan R1.1: the washoff wrote the cell rows and consumed (zeroed) the runoff
                // volumes on the host; a device backend takes both at the next advance.
                surface_router_.ledgersChangedOnHost(twoD::ISurfaceSolver::kHostTransport);
            }
#endif
        }

        t_post.stop();
        perf::ProcessTimer t_lid(perf::ProcessPhase::runoff_lid_io);
        // A5. Groundwater — IGNORE_GROUNDWATER skips the coupling + solver
        //     entirely (legacy subcatch.c:712 `!IgnoreGwater && ...groundwater`).
        //     With the solver skipped, gw_flow[] stays 0 so the downstream GW
        //     scatter contributes nothing to node inflow, and the GW mass
        //     balance terms (accumulated inside groundwater_.execute) self-zero
        //     (legacy massbal.c:286). The auto-coupling in resolve_cross_references
        //     already forces this flag on when the model has no aquifers.
        // A5. Groundwater runs AFTER the LID units (A6b'), as legacy orders it.

        // A6. LID performance
        // A6a. Compute per-unit LID inflow from non-LID subarea runoff + rainfall.
        // Gap #23: matches legacy lid_getRunoff() line ~1669:
        //   lidInflow = (qImperv * fromImperv + qPerv * fromPerv) / lidArea
        // where qImperv/qPerv are CFS from non-LID impervious/pervious subareas.
        const auto& rsoa = runoff_.soa();
        // Legacy VlidIn / qRunoff accumulators for this runoff step (see the
        // volume-domain fold after A6b).
        lid_vlidin_vol_.assign(static_cast<std::size_t>(ctx_.n_subcatches()), 0.0);
        lid_qsurf_cfs_.assign(static_cast<std::size_t>(ctx_.n_subcatches()), 0.0);
        // Iterate the units in [LID_USAGE] parse order (legacy's lidList),
        // NOT group-by-type: VlidIn and the inflow bookings must accumulate
        // in legacy's order (see LIDSolver::usageOrder()).
        for (const auto& tu_ : lid_.usageOrder()) {
            const int t = tu_.first;
            auto& g = lid_.group(t);
            {
                const int u = tu_.second;
                auto uu = static_cast<std::size_t>(u);
                int sc = g.subcatch_idx[uu];
                if (ownsSpatialSource(sc))
                    continue;
                if (sc < 0 || sc >= ctx_.n_subcatches()) {
                    g.inflow[uu] = 0.0;
                    continue;
                }
                auto usc = static_cast<std::size_t>(sc);
                // Net precip on the LID surface in INTERNAL units (ft/s) —
                // set by RunoffSolver::execute() earlier this step, matching
                // legacy lidInflow += subcatch->rainfall. ctx_.gages.rainfall
                // holds display in/hr and must not be used here (issue #131:
                // it saturated LID soils in one step, 43200x the real rate).
                double rain = ctx_.subcatches.rainfall[usc];
                // Per-subarea runoff CFS from non-LID area (set by RunoffSolver, Gap #23)
                double q_imperv = rsoa.imperv_runoff_cfs[usc];
                double q_perv = rsoa.perv_runoff_cfs[usc];
                double lid_area = g.area[uu];
                // Inflow = rainfall on LID + fraction of non-LID subarea runoff captured
                double captured_cfs = q_imperv * g.from_imperv[uu] + q_perv * g.from_perv[uu];
                double q_from_sc = (lid_area > 0.0) ? captured_cfs / lid_area : 0.0;
                // −VlidIn (legacy subcatch.c:746-751,
                // `vOutflow = Voutflow − VlidIn + VlidOut`): the captured share
                // is the LID's inflow, so it is no longer the subcatchment's
                // outflow. Booked in legacy's exact op sequence — lid.c:1698
                // `VlidIn += lidInflow * lidArea * tStep` with lidInflow the
                // PRE-rain captured share — and folded back into the runoff
                // in the VOLUME domain after A6b; subtracting captured_cfs
                // from the runoff RATE here rounded differently (1-ULP runoff
                // drift on every LID deck, greenville-all's pump flip at 12 h).
                // q_imperv/q_perv already carry legacy's fOutlet scaling
                // (Runoff.cpp), which is what keeps this deduction bounded by
                // the outlet runoff it is removed from.
                lid_vlidin_vol_[usc] += q_from_sc * lid_area * dt_runoff;
                // legacy lid_getRunoff: a COVERED rain barrel takes no rain
                // (its rain is booked with the unit's outflow in A6b); every
                // other unit adds the rain onto its inflow
                // (lid.c:1712 `lidInflow = lidInflow + rainfall`).
                if (g.type == lid::LIDType::RAIN_BARREL && g.stor_covered[uu]) {
                    g.inflow[uu] = q_from_sc;
                } else {
                    g.inflow[uu] = q_from_sc + rain;
                }
                // Legacy lid.c:1713-1717 (5.3.0): `if (subcatch->area >=
                // subcatch->lidArea) lidInflow += subcatch->runon;` — the
                // test is always true for validated input (lidArea never
                // exceeds area), so the subcatchment's run-on depth rate
                // (over its non-LID area, or the full area when there is
                // none) is added onto EVERY unit's inflow, partial coverage
                // included, AFTER the rain (FP addition is not associative,
                // so the legacy order (captured + rain) + runon must hold).
                // 5.2.4 tested `==` (full coverage only); the pinned oracle
                // is 5.3.0.
                g.inflow[uu] += ctx_.subcatches.runon_rate[usc];
                // Rain-barrel dry-time reset signal (legacy lid.c:1920 uses
                // Subcatch.rainfall, independent of what the unit captures).
                g.subcatch_rain[uu] = rain;
                // A4: the age of that inflow, weighted by the same four
                // rates. This is the only place they exist together, which
                // is why the age is assembled here rather than in the
                // transport module.
                // The run-on share this unit takes (its area x the depth
                // rate), so the age/temperature paths carry the same water
                // the inflow above does.
                const double q_runon_unit = ctx_.subcatches.runon_rate[usc] * lid_area;
                transport::setLidInflowAge(ctx_, t, u, sc, rain, q_imperv * g.from_imperv[uu],
                                           q_perv * g.from_perv[uu], q_runon_unit, lid_area);
                // H5b: the temperature of that same inflow, weighted by the
                // same four rates.
                transport::setLidInflowTemperature(
                    ctx_, t, u, sc, rain, q_imperv * g.from_imperv[uu], q_perv * g.from_perv[uu],
                    q_runon_unit, lid_area);
            }
        }

        // legacy findNativeInfil: the native soil's infiltration rate a unit
        // without its own soil layer sees (Vinfil over the non-LID area, or
        // the subcatchment's own model when there is no pervious non-LID
        // area) and the aquifer's ceiling on it; the subcatchment's
        // infiltration factor for the units' Green-Ampt states; the runoff
        // clock for pavement regeneration.
        {
            const int ns_l = ctx_.n_subcatches();
            std::vector<double> native(static_cast<std::size_t>(ns_l), 0.0);
            std::vector<double> max_native(static_cast<std::size_t>(ns_l), 1.0e10);
            std::vector<double> factors(static_cast<std::size_t>(ns_l), 1.0);
            const auto& rs = runoff_.soa();
            for (int i = 0; i < ns_l; ++i) {
                if (ownsSpatialSource(i))
                    continue;
                auto ui = static_cast<std::size_t>(i);
                const double lid_area = (ui < ctx_.subcatches.total_lid_area_ft2.size())
                                            ? ctx_.subcatches.total_lid_area_ft2[ui]
                                            : 0.0;
                if (lid_area <= 0.0)
                    continue;
                const double non_lid = rs.area[ui]; // max(0, area - lidArea), ft2
                if (non_lid > 0.0 && ctx_.subcatches.frac_imperv[ui] < 1.0)
                    native[ui] = rs.infil_vol[ui] / non_lid / dt_runoff;
                else
                    native[ui] = runoff_.nativeInfilFullLid(ctx_, i, dt_runoff,
                                                            ctx_.climate_state.recovery_factor);
                if (!ctx_.options.ignore_groundwater && ctx_.subcatches.gw_aquifer[ui] >= 0 &&
                    ctx_.subcatches.gw_max_infil_vol[ui] < 1.0e30)
                    max_native[ui] = ctx_.subcatches.gw_max_infil_vol[ui] / dt_runoff;
                factors[ui] = runoff_.infilFactorUsed(i);
            }
            lid_.setNativeInfil(std::move(native), std::move(max_native));
            lid_.setInfilFactors(std::move(factors), ctx_.climate_state.recovery_factor);
            lid_.setRunoffTime(old_runoff_time_);
        }
        lid_.execute(ctx_, dt_runoff, 0.0, ctx_.climate_state.evap_rate, ordinarySourceOwners());

        // A4: LID layer ages, immediately after the depths this step
        // produced — the same slot A3's watershed update occupies relative
        // to the runoff solver.
        if (!ctx_.options.ignore_quality)
            msxlid::routeUnits(ctx_, lid_, dt_runoff);
        transport::routeLidLayerAge(ctx_, lid_, dt_runoff);
        // H5b: and the temperature column, on the same clock. Separate
        // entry point rather than a species loop inside one routine: the
        // two tracks differ in their operators (no aging, no zero floor, a
        // dry-layer policy, and a coupled conduction solve), not merely in
        // which row they write.
        transport::routeLidLayerTemperature(ctx_, lid_, dt_runoff);

        // A6b. Route LID outputs back to subcatchment runoff totals.
        // Units walk in [LID_USAGE] parse order (legacy's lidList): the
        // return-to-pervious, drain and surface-outflow accumulators sum
        // across units, and FP addition order must match legacy's
        // (see LIDSolver::usageOrder()).
        for (const auto& tu_ : lid_.usageOrder()) {
            const int t = tu_.first;
            const auto& g = lid_.group(t);
            {
                const int u = tu_.second;
                auto uu = static_cast<std::size_t>(u);
                int sc = g.subcatch_idx[uu];
                if (ownsSpatialSource(sc))
                    continue;
                if (sc < 0 || sc >= ctx_.n_subcatches())
                    continue;
                auto usc = static_cast<std::size_t>(sc);
                double lid_area = g.area[uu];

                // Surface runoff from LID (ft/sec * ft² = CFS):
                //  to_perv==0 → goes to subcatch outlet (add to subcatch runoff CFS)
                //  to_perv==1 → returned to pervious area next step (Gap #23)
                // legacy evalLidUnit: the return to the pervious area needs
                // ToPerv AND a pervious non-LID area to return to (area >
                // lidArea); the surface runoff is then always returned, the
                // drain only when its target is the subcatchment's own outlet
                // (validateLidGroup resolves a missing target to that outlet).
                // A returned drain is not this step's drain flow: newDrainFlow
                // (the hysteresis memory and the reported drain) is the value
                // after the return.
                const double lid_area_sc = (usc < ctx_.subcatches.total_lid_area_ft2.size())
                                               ? ctx_.subcatches.total_lid_area_ft2[usc]
                                               : 0.0;
                const double sub_area_ft2 =
                    ctx_.subcatches.area[usc] / ucf::UCF(ucf::LANDAREA, ctx_.options);
                // legacy lid_getRunoff (issue #205): rain on a covered barrel's
                // own area returns to the pervious area under the same test as
                // other LID outflow, otherwise it leaves at the outlet. Booked
                // before the unit's own outflow, in legacy's summation order.
                if (g.type == lid::LIDType::RAIN_BARREL && g.stor_covered[uu]) {
                    const double covered_cfs = ctx_.subcatches.rainfall[usc] * lid_area;
                    if (sub_area_ft2 > lid_area_sc && ctx_.subcatches.frac_imperv[usc] < 0.999)
                        ctx_.subcatches.lid_return_to_perv_cfs[usc] += covered_cfs;
                    else
                        lid_qsurf_cfs_[usc] += covered_cfs;
                }
                const bool can_return = g.to_perv[uu] && sub_area_ft2 > lid_area_sc;
                if (!can_return) {
                    // Legacy evalLidUnit accumulates qRunoff (cfs) across the
                    // group's units; VlidOut = qRunoff*tStep enters the runoff
                    // through the volume-domain fold below, not by adjusting
                    // the rate per unit.
                    lid_qsurf_cfs_[usc] += g.surface_runoff[uu] * lid_area; // CFS
                } else {
                    // Store as pervious return flow; consumed by RunoffSolver next step.
                    // Matches legacy lid_getFlowToPerv() one-step-lag mechanism.
                    ctx_.subcatches.lid_return_to_perv_cfs[usc] +=
                        g.surface_runoff[uu] * lid_area; // CFS
                    const int dn0 = g.drain_node[uu];
                    const int dsc0 = g.drain_subcatch[uu];
                    const bool to_outlet =
                        (dn0 < 0 && dsc0 < 0) || (dn0 == ctx_.subcatches.outlet_node[usc] &&
                                                  dsc0 == ctx_.subcatches.outlet_subcatch[usc]);
                    if (to_outlet) {
                        ctx_.subcatches.lid_return_to_perv_cfs[usc] += g.drain_flow[uu] * lid_area;
                        lid_.group(t).drain_flow[uu] = 0.0;
                    }
                }
                lid_.group(t).drain_open[uu] = (g.drain_flow[uu] > 0.0) ? 1 : 0;
                // Drain flow (ft/sec * ft² = CFS):
                //  drain_node >= 0        → external node inflow (lid_addDrainInflow)
                //  drain_subcatch != self → runon to that subcatch (lid_addDrainRunon)
                //  no target / self       → the subcatchment's OWN outlet, node
                //                           or subcatchment (legacy lid.c:1215
                //                           assigns drainNode = outNode and
                //                           drainSubcatch = outSubcatch at
                //                           init when the user set neither).
                //  The no-target case once recirculated as runon-to-self,
                //  which double-feeds the subcatchment and leaks continuity;
                //  then (merge a38f0c0b) it was added to subcatches.runoff,
                //  which routed the water through the runoff channel while the
                //  quality block below booked the same volume to the outlet
                //  NODE — water once, quality twice, and neither temperature
                //  nor age paired on the water side. Resolving to the outlet
                //  here makes water and quality take the SAME path.
                // Legacy group newDrainFlow (lid.c:1729): destination-agnostic
                // total drain rate, rolled per runoff step so the reporter can
                // fold interpolated drain flow into reported runoff
                // (subcatch.c:897-902). Legacy zeroes a unit's drain when it
                // returns to the pervious area (lid.c:1893-1898); that path is
                // not modeled here, so the rollup matches what is routed.
                ctx_.subcatches.lid_drain_flow[usc] += g.drain_flow[uu] * lid_area; // CFS
                int dn = g.drain_node[uu];
                int dsc = g.drain_subcatch[uu];
                if (dn < 0 && (dsc < 0 || dsc == sc)) {
                    dn = ctx_.subcatches.outlet_node[usc];
                    dsc = ctx_.subcatches.outlet_subcatch[usc];
                }
                if (dn >= 0) {
                    auto un = static_cast<std::size_t>(dn);
                    // NOT ext_inflow: clearInflowSources() zeroes that at the
                    // top of every routing step, after this ran, so a drain
                    // booked there never reached the network. See
                    // NodeData::lid_drain_inflow.
                    if (un < ctx_.nodes.lid_drain_inflow.size()) {
                        ctx_.nodes.lid_drain_inflow[un] += g.drain_flow[uu] * lid_area; // CFS
                    }
                } else if (dsc >= 0 && dsc != sc) {
                    auto utsc = static_cast<std::size_t>(dsc);
                    if (utsc < ctx_.subcatches.lid_drain_runon_cfs.size()) {
                        const double q_dr = g.drain_flow[uu] * lid_area;
                        ctx_.subcatches.lid_drain_runon_cfs[utsc] += q_dr;
                        // A4: and its age, so assembleRunon can hand the
                        // rate and the q·age together.
                        auto& wsr = ctx_.water_age_state.subcatch_lid_drain_age_cfs;
                        const auto& lst = ctx_.lid_layer_state;
                        const auto uts2 = static_cast<std::size_t>(t);
                        if (ctx_.options.water_age && lst.active() && utsc < wsr.size() &&
                            uts2 + 1 < lst.group_offset.size()) {
                            const int fl = lst.group_offset[uts2] + u;
                            if (fl >= 0 && fl < lst.n_units)
                                wsr[utsc] +=
                                    q_dr *
                                    lst.drain_value[static_cast<std::size_t>(fl) *
                                                        static_cast<std::size_t>(lst.n_species) +
                                                    static_cast<std::size_t>(LidSpecies::AGE)];
                        }
                        // H5b: the same seam for temperature — and this is
                        // the third run-on contributor H5a carried as owed,
                        // because a drain's temperature is a per-layer
                        // quantity that did not exist until now. It goes
                        // through addRunonTemperatureAt so the numerator and
                        // the rate move together (H5a's pair invariant).
                        if (ctx_.options.heat_transport && lst.active() &&
                            uts2 + 1 < lst.group_offset.size()) {
                            const int fl = lst.group_offset[uts2] + u;
                            // Merge repair (issue #156 session, 2026-08-29):
                            // the merged H5b block referenced `target_sc`,
                            // which does not exist in this branch — the runon
                            // receiver here is g.drain_subcatch[uu] (utsc).
                            auto& hdr = ctx_.heat_state.subcatch_lid_drain_temp_cfs;
                            if (fl >= 0 && fl < lst.n_units && utsc < hdr.size())
                                hdr[utsc] +=
                                    q_dr *
                                    lst.drain_value[static_cast<std::size_t>(fl) *
                                                        static_cast<std::size_t>(lst.n_species) +
                                                    static_cast<std::size_t>(
                                                        LidSpecies::TEMPERATURE)];
                        }
                    }
                }
                // (A subcatchment with neither an outlet node nor an outlet
                //  subcatchment drops its runoff too; the drain follows it.)

                // Gap #26: LID drain quality routing.
                // The drain carries source-subcatch quality, reduced by drainRmvl.
                // Route to the destination node's quality inflow accumulators
                // (lid_drain_qual_load / lid_drain_qual_vol), which are drained
                // into qual_mass_in / qual_vol_in each routing step.
                // Matches legacy lid_addDrainInflow() (drain-to-node) and
                // lid_addDrainRunon() (drain-to-subcatch) quality handling.
                {
                    int np_ctx = ctx_.n_pollutants();
                    int np_lid = g.n_pollutants;
                    int np_use = std::min(np_ctx, np_lid);
                    // IGNORE_QUALITY: no LID drain pollutant loads (runoff.c:274).
                    // A4: water age joins the guard. Gated on np_use alone,
                    // a pure-age model never accumulated the drain volume at
                    // all, so neither the water nor its age reached the node
                    // — the np-guard family once more.
                    // LID fix round: heat joins the guard for the same
                    // reason age did — the drain's temperature is paired
                    // inside this block, so a heat-only deck must reach it.
                    if ((np_use > 0 || ctx_.options.water_age || ctx_.options.heat_transport ||
                         msxsurf::active(ctx_)) &&
                        g.drain_flow[uu] > 0.0 && !ctx_.options.ignore_quality) {
                        double drain_cfs = g.drain_flow[uu] * lid_area;
                        // Determine destination node index
                        int dest_node = g.drain_node[uu];
                        if (dest_node < 0) {
                            // Drain-to-subcatch: use outlet node of target subcatch
                            int target_sc = (g.drain_subcatch[uu] >= 0) ? g.drain_subcatch[uu] : sc;
                            if (target_sc >= 0 && target_sc < ctx_.n_subcatches())
                                dest_node = ctx_.subcatches
                                                .outlet_node[static_cast<std::size_t>(target_sc)];
                        }
                        // Multispecies Phase 2 (P2-D4 parity): where the
                        // drain WATER went to another subcatchment's run-on
                        // (the A6b routing rule above), its quality goes
                        // there too, less removal, one runoff step late —
                        // legacy lid_addDrainRunon. It used to go straight to
                        // that subcatchment's outlet node with a second copy
                        // of the drain water, so the node counted the water
                        // twice and the receiver's runoff carried it clean.
                        int runon_sc = -1;
                        {
                            int dn2 = g.drain_node[uu], dsc2 = g.drain_subcatch[uu];
                            if (dn2 < 0 && (dsc2 < 0 || dsc2 == sc)) {
                                dn2 = ctx_.subcatches.outlet_node[static_cast<std::size_t>(sc)];
                                dsc2 =
                                    ctx_.subcatches.outlet_subcatch[static_cast<std::size_t>(sc)];
                            }
                            if (dn2 < 0 && dsc2 >= 0 && dsc2 != sc && dsc2 < ctx_.n_subcatches())
                                runon_sc = dsc2;
                        }
                        if (runon_sc >= 0) {
                            const auto urs = static_cast<std::size_t>(runon_sc);
                            const bool is_runoff_load_r =
                                (g.drain_node[uu] >= 0 || g.drain_subcatch[uu] == sc);
                            for (int p = 0; p < np_use; ++p) {
                                auto rmvl_idx = static_cast<std::size_t>(u * np_lid + p);
                                double rmvl =
                                    (rmvl_idx < g.drain_rmvl.size()) ? g.drain_rmvl[rmvl_idx] : 0.0;
                                auto src_idx = static_cast<std::size_t>(sc * np_ctx + p);
                                double c_src = (src_idx < ctx_.subcatches.conc.size())
                                                   ? ctx_.subcatches.conc[src_idx]
                                                   : 0.0;
                                const auto ri = urs * static_cast<std::size_t>(np_ctx) +
                                                static_cast<std::size_t>(p);
                                if (ri < ctx_.subcatches.lid_drain_runon_qual.size())
                                    ctx_.subcatches.lid_drain_runon_qual[ri] +=
                                        (drain_cfs * c_src * ucf::FT3_TO_L) * (1.0 - rmvl);
                                if (!g.to_perv[uu]) {
                                    const double mass_ucf_d = ucf::UCF(ucf::MASS, ctx_.options);
                                    double mcf_d = mass_ucf_d;
                                    if (static_cast<std::size_t>(p) <
                                        ctx_.pollutants.units.size()) {
                                        switch (
                                            ctx_.pollutants.units[static_cast<std::size_t>(p)]) {
                                        case MassUnits::UG_PER_L:
                                            mcf_d = mass_ucf_d / 1000.0;
                                            break;
                                        case MassUnits::COUNTS_PER_L:
                                            mcf_d = 1.0;
                                            break;
                                        default:
                                            break;
                                        }
                                    }
                                    const double w =
                                        drain_cfs * c_src * dt_runoff * ucf::FT3_TO_L * mcf_d;
                                    if (w > 0.0) {
                                        ctx_.mass_balance
                                            .qual_bmp_removal[static_cast<std::size_t>(p)] +=
                                            rmvl * w;
                                        if (is_runoff_load_r)
                                            ctx_.mass_balance
                                                .qual_runoff_load[static_cast<std::size_t>(p)] +=
                                                w * (1.0 - rmvl);
                                    }
                                }
                            }
                            msxsurf::addLidDrainRunon(
                                ctx_, g.control_idx[uu], sc, runon_sc, drain_cfs,
                                g.to_perv[uu] != 0, is_runoff_load_r, dt_runoff,
                                msxlid::drainValues(ctx_, t, u, g.control_idx[uu]));
                            dest_node = -1; // the node receives this water later, as runoff
                        }
                        if (dest_node >= 0 && dest_node < ctx_.n_nodes()) {
                            auto udn = static_cast<std::size_t>(dest_node);
                            // Add drain volume to node quality vol accumulator
                            if (udn < ctx_.nodes.lid_drain_qual_vol.size())
                                ctx_.nodes.lid_drain_qual_vol[udn] += drain_cfs;
                            // A4: and its age, as the usual q·age rate. The
                            // drain draws from the storage layer (decision
                            // 2026-08-18), which is what drain_value holds.
                            if (ctx_.options.water_age) {
                                const auto& lst = ctx_.lid_layer_state;
                                const auto uts = static_cast<std::size_t>(t);
                                if (lst.active() && uts + 1 < lst.group_offset.size()) {
                                    const int flat = lst.group_offset[uts] + u;
                                    const auto ai = static_cast<std::size_t>(flat) *
                                                        static_cast<std::size_t>(lst.n_species) +
                                                    static_cast<std::size_t>(LidSpecies::AGE);
                                    if (flat >= 0 && flat < lst.n_units &&
                                        udn < ctx_.water_age_state.node_lid_drain_age_vol_in.size())
                                        ctx_.water_age_state.node_lid_drain_age_vol_in[udn] +=
                                            drain_cfs * lst.drain_value[ai];
                                }
                            }
                            // H5b pairing at the NODE seam: the drain leaves
                            // at the storage layer's temperature, booked as
                            // the usual q·T rate beside its age. Consumed by
                            // the wet-weather loader in place of the RAINFALL
                            // stand-in it used until the LID fix round.
                            if (ctx_.options.heat_transport) {
                                const auto& lst = ctx_.lid_layer_state;
                                const auto uts = static_cast<std::size_t>(t);
                                if (lst.active() && uts + 1 < lst.group_offset.size()) {
                                    const int flat = lst.group_offset[uts] + u;
                                    const auto ti =
                                        static_cast<std::size_t>(flat) *
                                            static_cast<std::size_t>(lst.n_species) +
                                        static_cast<std::size_t>(LidSpecies::TEMPERATURE);
                                    if (flat >= 0 && flat < lst.n_units &&
                                        udn < ctx_.heat_state.node_lid_drain_temp_vol_in.size())
                                        ctx_.heat_state.node_lid_drain_temp_vol_in[udn] +=
                                            drain_cfs * lst.drain_value[ti];
                                }
                            }
                            // Add drain mass load per pollutant
                            for (int p = 0; p < np_use; ++p) {
                                auto rmvl_idx = static_cast<std::size_t>(u * np_lid + p);
                                double rmvl =
                                    (rmvl_idx < g.drain_rmvl.size()) ? g.drain_rmvl[rmvl_idx] : 0.0;
                                auto src_idx = static_cast<std::size_t>(sc * np_ctx + p);
                                double c_src = (src_idx < ctx_.subcatches.conc.size())
                                                   ? ctx_.subcatches.conc[src_idx]
                                                   : 0.0;
                                auto nd_idx = udn * static_cast<std::size_t>(np_ctx) +
                                              static_cast<std::size_t>(p);
                                if (nd_idx < ctx_.nodes.lid_drain_qual_load.size())
                                    ctx_.nodes.lid_drain_qual_load[nd_idx] +=
                                        drain_cfs * c_src * (1.0 - rmvl);

                                // legacy lid_addDrainLoads (lid.c:1505-1516).
                                // v6 routed the drain's load to the node but
                                // never booked its LEDGER half, which only
                                // showed once bookWashoffLoads narrowed the
                                // Surface Runoff row to the surface volume:
                                // the drain share would otherwise vanish from
                                // the ledger entirely. A unit whose drain is
                                // returned to the pervious area sheds no
                                // external load at all (legacy's `!toPerv`).
                                if (!g.to_perv[uu]) {
                                    const double mass_ucf_d = ucf::UCF(ucf::MASS, ctx_.options);
                                    double mcf_d = mass_ucf_d;
                                    auto upd = static_cast<std::size_t>(p);
                                    if (upd < ctx_.pollutants.units.size()) {
                                        switch (ctx_.pollutants.units[upd]) {
                                        case MassUnits::UG_PER_L:
                                            mcf_d = mass_ucf_d / 1000.0;
                                            break;
                                        case MassUnits::COUNTS_PER_L:
                                            mcf_d = 1.0;
                                            break;
                                        default:
                                            break;
                                        }
                                    }
                                    // c_src is mg/L, so LperFT3 brings
                                    // cfs·mg/L·s to concentration mass.
                                    const double w =
                                        drain_cfs * c_src * dt_runoff * ucf::FT3_TO_L * mcf_d;
                                    if (w > 0.0) {
                                        if (upd < ctx_.mass_balance.qual_bmp_removal.size())
                                            ctx_.mass_balance.qual_bmp_removal[upd] += rmvl * w;
                                        // "isRunoffLoad": the drain reaches
                                        // the system only when it has a node,
                                        // or returns to its own subcatchment.
                                        const bool is_runoff_load =
                                            (g.drain_node[uu] >= 0 || g.drain_subcatch[uu] == sc);
                                        if (is_runoff_load &&
                                            upd < ctx_.mass_balance.qual_runoff_load.size())
                                            ctx_.mass_balance.qual_runoff_load[upd] +=
                                                w * (1.0 - rmvl);
                                    }
                                }
                            }
                            // Multispecies Phase 2 (S3): the species ride the
                            // same drain water to the same node.
                            msxsurf::addLidDrain(
                                ctx_, g.control_idx[uu], sc, dest_node, drain_cfs,
                                g.to_perv[uu] != 0,
                                g.drain_node[uu] >= 0 || g.drain_subcatch[uu] == sc, dt_runoff,
                                msxlid::drainValues(ctx_, t, u, g.control_idx[uu]));
                        }
                    }
                }
            }
        }

        // A6b''. Volume-domain runoff fold for LID subcatchments — legacy
        // subcatch.c:746-751 verbatim:
        //     vOutflow = Voutflow      // runoff from all non-LID areas
        //                - VlidIn      // runoff treated by LID units
        //                + VlidOut;    // runoff from LID units
        //     Subcatch[j].newRunoff = vOutflow / tStep;
        // with VlidOut = qRunoff * tStep (lid.c:1733). Non-LID subcatchments
        // keep the solver's Voutflow/dt bytes untouched.
        if (dt_runoff > 0.0) {
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                if (ownsSpatialSource(i))
                    continue;
                auto ui = static_cast<std::size_t>(i);
                if (ui >= ctx_.subcatches.total_lid_area_ft2.size() ||
                    ctx_.subcatches.total_lid_area_ft2[ui] <= 0.0)
                    continue;
                const double v_lid_out = lid_qsurf_cfs_[ui] * dt_runoff;
                const double v_outflow = rsoa.outflow_vol[ui] - lid_vlidin_vol_[ui] + v_lid_out;
                ctx_.subcatches.runoff[ui] = v_outflow / dt_runoff;
            }
        }

        t_lid.stop();
        perf::ProcessTimer t_gw(perf::ProcessPhase::runoff_gw_io);
        // A6b'. Groundwater — AFTER the LID units, as legacy subcatch_getRunoff
        // orders it (lid_getRunoff then gwater_getGroundwater, subcatch.c:
        // 730-738): the aquifer receives the LID units' infiltration and
        // pervious evaporation of this step, and the LID units' native-
        // infiltration ceiling (maxInfilVol) is the PREVIOUS step's, exactly
        // as findNativeInfil reads it.
        if (!ctx_.options.ignore_groundwater) {
            // A5a. Assemble GW coupling (pre-compute sw_head from routing state)
            assembleGWCoupling(dt_runoff);
            // A5b. Groundwater solver (reads subcatches.gw_sw_head, not nodes directly)
            stepGroundwater(dt_runoff);
        }

        t_gw.stop();
        perf::ProcessTimer t_massbal(perf::ProcessPhase::runoff_massbal);
        // A6c. Accumulate runoff mass-balance totals now that the LID routing
        // has finalised subcatches.runoff (moved from A4b — see note there).
        accumulateRunoffMassBalance(dt_runoff);

        // A6c'. The QUALITY half of the same deferral: legacy books the
        // washoff mass against the POST-LID volumes, which only exist here.
        if (!ctx_.options.ignore_quality) {
            msxlid::publishUnits(ctx_, dt_runoff);
            bookWashoffLoads(dt_runoff);
        }

        // A7. Street sweeping moved into the surface kernel (Multispecies
        //     Phase 2, S7 parity): planned at the step's start by the A4b'
        //     block above, applied between buildup and washoff.
    }

    // --- Phase 2: Interpolate runoff & GW to decomposed node inflow arrays ---
    // Matching legacy addWetWeatherInflows():
    //   f = (routingTime - OldRunoffTime) / (NewRunoffTime - OldRunoffTime)
    //   q = (1 - f) * oldRunoff + f * newRunoff
    // Writes to nodes.runoff_inflow[] and nodes.gw_inflow[] (assembled later).

    // PARITY: legacy addWetWeatherInflows (routing.c:703) forms the weight in
    // the MILLISECOND clock domain:
    //   f = (routingTime - OldRunoffTime) / (NewRunoffTime - OldRunoffTime)
    // where routingTime is OldRoutingTime (ms). ctx_.elapsed_ms is the exact
    // legacy OldRoutingTime here (advanced with elapsed_ms + 1000*dt in
    // TimestepController, matching routing.c:401). Forming f from the
    // seconds-domain clock rounds differently (~1e-11) and perturbs every
    // wet-weather lateral inflow.
    perf::ProcessTimer t_interp(perf::ProcessPhase::step_runoff_interp);
    double span = new_runoff_ms_ - old_runoff_ms_;
    double f = (span > 0.0) ? (ctx_.elapsed_ms - old_runoff_ms_) / span : 1.0;
    if (f < 0.0)
        f = 0.0;
    if (f > 1.0)
        f = 1.0;
    // Publish it: the quality loaders weight the washoff load with the SAME
    // number legacy weights the runoff flow with, one line apart in
    // addWetWeatherInflows. They had been assuming a midpoint.
    ctx_.runoff_interp_f = f;

    // Zero decomposed node inflow arrays before accumulating from subcatchments.
    // Multiple subcatchments may drain to the same node, so we must use += below,
    // which requires a fresh zero each routing step (matching legacy initSystemInflows).
    std::fill(ctx_.nodes.runoff_inflow.begin(), ctx_.nodes.runoff_inflow.end(), 0.0);
    std::fill(ctx_.nodes.gw_inflow.begin(), ctx_.nodes.gw_inflow.end(), 0.0);

    // PARITY: also record the PER-SUBCATCHMENT interpolated flows so
    // assembleLateralInflows() can replay legacy's per-node accumulation
    // order (routing.c adds each subcatchment's q into Node.newLatFlow
    // individually — pre-summed totals round differently).
    const auto un_sub = static_cast<std::size_t>(ctx_.n_subcatches());
    wet_q_interp_.assign(un_sub, 0.0);
    gw_q_interp_.assign(un_sub, 0.0);
    if (old_gw_rate_.size() != un_sub)
        old_gw_rate_.resize(un_sub, 0.0);
    gw_q_node_.assign(un_sub, -1);
    // legacy addLidDrainInflows → lid_addDrainInflow: each unit's drain flow
    // to a node is (1-f)*oldDrainFlow + f*newDrainFlow (cfs, both already
    // scaled by the unit footprint), on the same runoff-clock weight as the
    // wet-weather inflow, added per unit. Before this the runoff step's
    // un-interpolated drain was added at every routing step in between.
    lid_drain_q_interp_.assign(static_cast<std::size_t>(ctx_.n_nodes()), 0.0);
    lid_drain_q_units_.clear();
    // Units in legacy's order: addLidDrainInflows walks subcatchments by index
    // (skipping those without area or LID area), lid_addDrainInflow walks each
    // one's lidList — LIDSolver::usageOrder() is exactly that sequence.
    for (const auto& tu_ : lid_.usageOrder()) {
        const auto& g = lid_.group(tu_.first);
        {
            const int u = tu_.second;
            auto uu = static_cast<std::size_t>(u);
            const int sc = g.subcatch_idx[uu];
            if (ownsSpatialSource(sc))
                continue;
            if (sc < 0 || sc >= ctx_.n_subcatches())
                continue;
            const auto usc = static_cast<std::size_t>(sc);
            if (!(ctx_.subcatches.area[usc] > 0.0) ||
                usc >= ctx_.subcatches.total_lid_area_ft2.size() ||
                !(ctx_.subcatches.total_lid_area_ft2[usc] > 0.0))
                continue;
            int dn = g.drain_node[uu];
            const int dsc = g.drain_subcatch[uu];
            if (dn < 0 && (dsc < 0 || dsc == sc))
                dn = ctx_.subcatches.outlet_node[usc];
            if (dn < 0 || dn >= ctx_.n_nodes())
                continue;
            const double q_old = g.old_drain_flow[uu] * g.area[uu];
            const double q_new = g.drain_flow[uu] * g.area[uu];
            const double q = (1.0 - f) * q_old + f * q_new;
            lid_drain_q_interp_[static_cast<std::size_t>(dn)] += q;
            lid_drain_q_units_.emplace_back(dn, q);
        }
    }

    for (int i = 0; i < ctx_.n_subcatches(); ++i) {
        if (ownsSpatialSource(i))
            continue;
        auto ui = static_cast<std::size_t>(i);
        if (ctx_.subcatches.area[ui] <= 0.0)
            continue;

        // Interpolated runoff rate. RUN-ON IS NOT ADDED HERE: it is already
        // inside `runoff[]`.
        //
        // `assembleRunon` sums every run-on contributor into
        // `runon_inflow[]` — subcatchment-to-subcatchment, LID drain
        // (Gap #25) and outfall return (Gap #28) — and `Runoff.cpp:333`
        // consumes that array WHOLESALE as an inflow rate:
        // `precip += runon_q / total_area`. Whatever went in comes back out
        // in `runoff[]`, so adding `q_runon` again at the node booked the
        // same water twice.
        //
        // The per-contributor question is answered uniformly, and that is
        // why: the solver does not distinguish where a contribution came
        // from, it reads one lump. `total_area` there is `soa_.area[ui]`,
        // the same area this loop already guards on, so there is no
        // subcatchment that receives run-on and fails to consume it.
        //
        // Legacy is unambiguous — `subcatch_getWtdOutflow` is
        // `(1-f)*oldRunoff + f*newRunoff` and nothing else. Measured:
        // cascade 0.511 acre-feet against legacy's 0.218, three-deep 0.536
        // against 0.318; the excess on cascade is 0.293 against the donor's
        // own runoff of 0.294. The conveyance was receiving 2.3× what our
        // own runoff ledger said left the surface — and NEITHER continuity
        // check noticed, because each balance was self-consistent on its own
        // side of the seam.
        double q = (1.0 - f) * ctx_.subcatches.old_runoff[ui] + f * ctx_.subcatches.runoff[ui];
        if (q == 0.0)
            OPENSWMM_RUNOFF_PROFILE_COUNT(runoff_zero_deliveries);

        // Scatter to decomposed runoff inflow array
        int out_node = ctx_.subcatches.outlet_node[ui];
        if (out_node >= 0 && out_node < ctx_.n_nodes()) {
            ctx_.nodes.runoff_inflow[static_cast<std::size_t>(out_node)] += q;
            wet_q_interp_[ui] = q;
        }

        // Interpolated GW flow (matching legacy addGroundwaterInflows)
        int gw_node = ctx_.subcatches.gw_node[ui];
        if (gw_node < 0)
            gw_node = ctx_.subcatches.outlet_node[ui];
        if (gw_node >= 0 && gw_node < ctx_.n_nodes()) {
            // PARITY routing.c:766 `q = ((1-f)*gw->oldFlow + f*gw->newFlow)
            // * Subcatch[i].area`: legacy interpolates the per-unit-area RATE
            // and multiplies by the area LAST. v6 interpolated the cfs
            // products — a 1-ULP different number that seeded usgs-runoff's
            // divergence at routing step 2 and grew from there.
            const double area_ft2 =
                ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
            const double gw_rate_new =
                (ui < groundwater_.state().gw_flow.size()) ? groundwater_.state().gw_flow[ui] : 0.0;
            const double gw_rate_old = (ui < old_gw_rate_.size()) ? old_gw_rate_[ui] : 0.0;
            double gw_q = ((1.0 - f) * gw_rate_old + f * gw_rate_new) * area_ft2;
            // PARITY routing.c addGroundwaterInflows:
            // `if (fabs(q) < FLOW_TOL) continue;` — FLOW_TOL is 1e-5 cfs
            // (consts.h), not the 1e-6 this used to carry.
            if (std::fabs(gw_q) >= constants::FLOW_TOL) {
                ctx_.nodes.gw_inflow[static_cast<std::size_t>(gw_node)] += gw_q;
                gw_q_interp_[ui] = gw_q;
                gw_q_node_[ui] = gw_node;
            }
        }
    }
}

// ============================================================================
// computeRunoffTimestep() — variable runoff timestep matching legacy
// ============================================================================

/**
 * @brief Advance the next evaporation-change date once its saved boundary has been reached.
 *
 * Uses the current climate source: constant/default advances 365 days, monthly selects next month's
 * first day, pan selects next midnight, and timeseries advances the cursor to the next qualifying
 * sample no later than simulation end. A future boundary is preserved. The absolute decimal-day
 * input and caller-initialized state requirements are documented on the canonical declaration.
 */
// legacy climate.c setNextEvapDate(theDate): when the current NextEvapDate has
// been reached, find when the evaporation source next changes.
void SWMMEngine::setNextEvapDate(double the_date) noexcept {
    auto& cs = ctx_.climate_state;
    if (cs.next_evap_date > the_date)
        return;
    switch (cs.evap_method) {
    case climate::EvapMethod::CONSTANT:
        cs.next_evap_date = the_date + 365.;
        break;
    case climate::EvapMethod::MONTHLY: {
        int yr, mon, day;
        datetime::decodeDate(the_date, yr, mon, day);
        if (mon == 12) {
            mon = 1;
            yr++;
        } else
            mon++;
        cs.next_evap_date = datetime::encodeDate(yr, mon, 1);
        break;
    }
    case climate::EvapMethod::TIMESERIES: {
        cs.next_evap_date = the_date + 365.;
        if (cs.evap_ts_index >= 0) {
            const auto& tbl = ctx_.tables.tables[static_cast<std::size_t>(cs.evap_ts_index)];
            const int n = static_cast<int>(tbl.x.size());
            const double end_date = datetime::addSeconds(ctx_.options.start_date,
                                                         ctx_.options.totalDurationMs() / 1000.0);
            int pos = cs.evap_ts_pos;
            while (pos + 1 < n) {
                ++pos;
                const double d = tbl.x[static_cast<std::size_t>(pos)];
                const double e = tbl.y[static_cast<std::size_t>(pos)];
                if (d > end_date)
                    break;
                if (d >= the_date) {
                    cs.next_evap_date = d;
                    cs.next_evap_rate = e;
                    break;
                }
            }
            cs.evap_ts_pos = pos;
        }
        break;
    }
    case climate::EvapMethod::PAN:
        cs.next_evap_date = std::floor(the_date) + 1.0;
        break;
    default:
        cs.next_evap_date = the_date + 365.;
        break;
    }
}

/**
 * @brief Compute variable runoff timestep matching legacy runoff_getTimeStep().
 *
 * @details Selects wet_step or dry_step based on current conditions, then
 *          shortens to align with next rain gage boundary.
 *
 */
double SWMMEngine::computeRunoffTimestep(double abs_time, bool is_raining, bool has_runoff,
                                         bool has_snow) noexcept {
    // Matches legacy runoff_getTimeStep() exactly:
    //   1. Start with maxStep = dry_step
    //   2. Shorten to next evaporation change date
    //   3. Shorten to next rain gage boundary
    //   4. Choose wet_step or dry_step based on conditions
    //   5. Return min(wet/dry step, maxStep)
    long max_step = static_cast<long>(ctx_.options.dry_step);

    // legacy runoff_getTimeStep: never step past the next evaporation change
    {
        const long to_evap = datetime::timeDiff(ctx_.climate_state.next_evap_date, abs_time);
        if (to_evap > 0 && to_evap < max_step)
            max_step = to_evap;
    }

    // Shorten to next rain gage boundary
    // (matching legacy gage_getNextRainDate)
    for (int g = 0; g < ctx_.n_gages(); ++g) {
        // legacy gage_getNextRainDate on the gage's state machine as this
        // step's updateAllGages left it (Gage.cpp): the current interval's
        // start or end, else the next NON-ZERO record — getNextRainfall
        // skips explicit zeros, so a dry spell written as zeros no longer
        // holds the runoff step at the recording interval (runoff11-regen-
        // sw5, hec-hms-hyetographs); the first record seeds the state
        // whatever its value (runoff25a-sw5's lone zero record limits the
        // first step to its interval); an unused gage returns the date
        // itself; NO_DATE gives a negative difference and no limit.
        const double next_rain_date = gage::gageNextRainDate(ctx_, g, abs_time);
        long secs_to_change = datetime::timeDiff(next_rain_date, abs_time);
        if (secs_to_change > 0 && secs_to_change < max_step)
            max_step = secs_to_change;
    }

    // Choose wet or dry step based on conditions
    long time_step;
    // legacy runoff_getTimeStep: the WET step also while any LID unit is wet
    // (HasWetLids, set by lidproc_saveResults when a unit's inflow, outflow,
    // drain, exfiltration or evaporation exceeded MINFLOW).
    if (is_raining || has_snow || has_runoff || lid_.anyWet(ordinarySourceOwners()))
        time_step = static_cast<long>(ctx_.options.wet_step);
    else
        time_step = static_cast<long>(ctx_.options.dry_step);

    // Limit to max_step (alignment constraint)
    if (time_step > max_step)
        time_step = max_step;

    return static_cast<double>(time_step);
}

// ============================================================================
// accumulateRunoffMassBalance() — runoff mass balance for one substep
// ============================================================================

/**
 * @brief Accumulate runoff mass balance totals for one substep.
 *
 * @details Sums rainfall, evaporation, infiltration, and runoff volumes
 *          over all subcatchments for a single runoff substep. Also updates
 *          per-subcatchment statistics (max runoff, precipitation volume,
 *          runoff volume).
 *
 */
void SWMMEngine::accumulateRunoffMassBalance(double dt_runoff) noexcept {
    //      Sum over all subcatchments for this runoff substep
    //
    //      Units:
    //        rainfall   = in/hr (project rain units)
    //        evap_loss  = ft/sec (depth rate on pervious)
    //        infil_loss = ft/sec (depth rate on pervious)
    //        runoff     = cfs (flow)
    //        area       = acres
    //
    //      Volume conversions:
    //        rain_vol (ft³) = rainfall(in/hr) / UCF(RAINFALL) * area(ac) * ACRES_TO_FT2 * dt(sec)
    //        infil_vol(ft³) = infil_rate(ft/sec) * area(ac) * ACRES_TO_FT2 * dt(sec)
    //        runoff_vol(ft³)= runoff(cfs) * dt(sec)
    //
    const double RAIN_TO_FTSEC = 1.0 / ucf::UCF(ucf::RAINFALL, ctx_.options);
    // Subcatchment area is stored in project land-area units (acres for US,
    // hectares for SI).  Convert to internal ft² via 1/UCF(LANDAREA) so SI
    // models scale by 107639 (ha→ft²), not 43560 (ac→ft²).  The surface-runoff
    // term below is a routed cfs flow that already used the correct ft² area,
    // so without this the precip/infil volumes were 2.471× too small for SI,
    // breaking the runoff continuity balance.
    const double LANDAREA_TO_FT2 = 1.0 / ucf::UCF(ucf::LANDAREA, ctx_.options);

    const auto& rsoa = runoff_.soa();
    // The land-area factor the statistics divide by, hoisted as the same
    // division. (Track 1A, 2026-11-26, tried and rejected here: forming the
    // four totals' terms in a parallel pass and summing them in order cost
    // more than it saved — 0.35 → 0.60 s at one thread on the 200k deck, no
    // gain at 8 — because the per-subcatchment work is already cheaper than a
    // second pass over the terms.)
    const double landarea_ucf = ucf::UCF(ucf::LANDAREA, ctx_.options);
    for (int i = 0; i < ctx_.n_subcatches(); ++i) {
        if (ownsSpatialSource(i))
            continue;
        auto ui = static_cast<std::size_t>(i);
        double area_ft2 = ctx_.subcatches.area[ui] * LANDAREA_TO_FT2;
        // evap_loss / infil_loss are averaged over the NON-LID area only
        // (RunoffSolver divides Vevap/Vinfil by soa.area = full − LID area).
        // Multiplying them by the full subcatchment area double-counts the
        // loss when LIDs cover part of the subcatchment (issue #102 —
        // exposed once the LID footprint is actually removed, fix B).
        double nonlid_area_ft2 = rsoa.area[ui]; // ft²

        // Rainfall volume (ft³) — falls on the whole subcatchment (incl. LID)
        double rain_ftsec = ctx_.subcatches.rainfall[ui];
        ctx_.mass_balance.runoff_rainfall += rain_ftsec * area_ft2 * dt_runoff;

        // Evaporation volume (ft³) — evap_loss is a non-LID-area-averaged rate
        ctx_.mass_balance.runoff_evap +=
            ctx_.subcatches.evap_loss[ui] * nonlid_area_ft2 * dt_runoff;

        // Infiltration volume (ft³) — infil_loss is a non-LID-area-averaged rate
        ctx_.mass_balance.runoff_infil +=
            ctx_.subcatches.infil_loss[ui] * nonlid_area_ft2 * dt_runoff;

        // Surface runoff volume (ft³) — runoff is cfs.
        //
        // ONLY when the outlet is a drainage-system node. A subcatchment that
        // sheds onto another subcatchment has not left the runoff system: its
        // water arrives as run-on and is counted again when the receiver
        // discharges. Adding it here books the same water twice and the
        // ledger reads a system output that never happened — measured on
        // tests/parity/transport/age_legacy.inp, whose S1 drains onto S2:
        // runoff continuity −23.667 % against legacy's −0.271 %, precipitation
        // and infiltration agreeing to the digit and only runoff differing,
        // by S1's own 1.628 in.
        //
        // Legacy guards exactly this (subcatch.c:761-765): `outNode == -1 &&
        // outSubcatch != subcatchIndex` zeroes vOutflow before
        // massbal_updateRunoffTotals. The self-outlet exclusion matters —
        // a subcatchment routed to ITSELF is a real system output, not a
        // cascade.
        //
        // This is a LEDGER term only: runoff_runoff is read by the continuity
        // total, the report row and the mass-balance API, and by nothing that
        // routes water. The routed hydrology and every .out column are
        // unaffected.
        // A subcatchment delivering straight to 2D cells ([2D_SUBCATCHMENT_CELL_MAP]) has left
        // the runoff system too: the 2D ledger books the same water as 1D -> 2D inflow.
        const bool sheds_to_node = ctx_.subcatches.outlet_node[ui] >= 0;
        const bool sheds_to_self = ctx_.subcatches.outlet_subcatch[ui] == i;
        if (sheds_to_node || sheds_to_self || shedsToSurface(i)) {
            ctx_.mass_balance.runoff_runoff += ctx_.subcatches.runoff[ui] * dt_runoff;
        }

        // Subcatchment-level statistics
        if (ctx_.subcatches.runoff[ui] > ctx_.subcatches.stat_max_runoff[ui])
            ctx_.subcatches.stat_max_runoff[ui] = ctx_.subcatches.runoff[ui];
        ctx_.subcatches.stat_precip_vol[ui] +=
            rain_ftsec * (ctx_.subcatches.area[ui] / landarea_ucf) * dt_runoff;
        ctx_.subcatches.stat_runon_vol[ui] +=
            ctx_.subcatches.runon_rate[ui] * (ctx_.subcatches.area[ui] / landarea_ucf) * dt_runoff;
        ctx_.subcatches.stat_runoff_vol[ui] += ctx_.subcatches.runoff[ui] * dt_runoff;
    }

    // LID unit losses belong in the runoff mass balance — legacy
    // evalLidUnit() adds lidEvap/lidInfil × lidArea to the runoff totals
    // (lid.c:1912-1913). Without them, rain captured by LID units reads as
    // a runoff continuity error once the LID footprint is excluded from
    // runoff generation (issue #131). evap_loss/infil_loss are per-step
    // loss depths (ft).
    for (int t = 0; t < lid_.numGroups(); ++t) {
        const auto& g = lid_.group(t);
        for (int u = 0; u < g.count; ++u) {
            auto uu = static_cast<std::size_t>(u);
            if (ownsSpatialSource(g.subcatch_idx[uu]))
                continue;
            const double lid_evap_ft3 = g.evap_loss[uu] * g.area[uu];
            const double lid_infil_ft3 = g.infil_loss[uu] * g.area[uu];
            ctx_.mass_balance.runoff_evap += lid_evap_ft3;
            ctx_.mass_balance.runoff_infil += lid_infil_ft3;
            // The per-subcatchment statistics take the same shares: legacy
            // stats_updateSubcatchStats receives Vevap (LID evaporation
            // included by lid_getRunoff) and Vinfil + VlidInfil
            // (subcatch.c:770). RunoffSolver books only the non-LID shares,
            // so the Subcatchment Runoff Summary printed 0.00 Total Infil
            // for a LID-covered subcatchment (issue #201).
            const auto usc = static_cast<std::size_t>(g.subcatch_idx[uu]);
            ctx_.subcatches.stat_evap_vol[usc] += lid_evap_ft3;
            ctx_.subcatches.stat_infil_vol[usc] += lid_infil_ft3;
        }
    }

    // LID drain flow discharged to a NODE has left the runoff system — the
    // legacy RUNOFF_DRAINS term (evalLidUnit books it only when
    // drainNode >= 0; drains onto another subcatchment stay internal and are
    // counted when the receiver sheds). nodes.lid_drain_inflow holds exactly
    // that set for this runoff step. Without this term the ledger sprang a
    // hole the size of the drain the moment the water stopped riding
    // subcatches.runoff (LID fix round, 2026-08-30).
    double lid_drain_cfs = 0.0;
    for (double q : ctx_.nodes.lid_drain_inflow)
        lid_drain_cfs += q;
    ctx_.mass_balance.runoff_lid_drain += lid_drain_cfs * dt_runoff;
}

// ============================================================================
// refreshLanduseParams() — re-derive the buildup/washoff parameter cache
// ============================================================================

/**
 * @brief Re-derive the land-use buildup/washoff parameter cache from the live
 *        context (BuildupData/WashoffData).
 *
 * @details Used both during start-up transfer and by the C API runtime setters
 * (swmm_buildup_set / swmm_washoff_set), which mutate ctx.buildup/ctx.washoff;
 * the per-step path reads landuse_solver_.buildup_params/washoff_params, so a
 * mid-run edit needs this refresh to take effect on the next step. The
 * accumulated buildup pool (surface_quality_.buildup) is left untouched.
 */
void SWMMEngine::refreshLanduseParams() noexcept {
    int np = ctx_.n_pollutants();
    int nlu = ctx_.n_landuses();
    if (np <= 0 || nlu <= 0)
        return;
    if (static_cast<int>(landuse_solver_.buildup_params.size()) != nlu * np)
        return;
    for (int lu = 0; lu < nlu; ++lu) {
        for (int p = 0; p < np; ++p) {
            auto k = static_cast<std::size_t>(lu * np + p);
            auto& bp = landuse_solver_.buildup_params[k];
            bp.type = static_cast<landuse::BuildupType>(ctx_.buildup.func_type[k]);
            bp.coeff[0] = ctx_.buildup.coeff1[k]; // max buildup
            bp.coeff[1] = ctx_.buildup.coeff2[k]; // rate constant
            bp.coeff[2] = ctx_.buildup.coeff3[k]; // exponent/half-sat
            bp.normalizer = ctx_.buildup.normalizer[k];
            bp.max_days = 0.0;
            // Compute max_days: time to reach 99.9% of max buildup
            if (bp.type == landuse::BuildupType::EXPON && bp.coeff[1] > 0.0)
                bp.max_days = -std::log(0.001) / bp.coeff[1];
            else if (bp.type == landuse::BuildupType::POWER && bp.coeff[1] > 0.0 &&
                     bp.coeff[2] > 0.0 && bp.coeff[0] > 0.0)
                bp.max_days = std::pow(bp.coeff[0] / bp.coeff[1], 1.0 / bp.coeff[2]);
            else if (bp.type == landuse::BuildupType::SATUR && bp.coeff[2] > 0.0 &&
                     bp.coeff[0] > 0.0)
                bp.max_days = 999.0 * bp.coeff[2]; // asymptotic

            auto& wp = landuse_solver_.washoff_params[k];
            wp.type = static_cast<landuse::WashoffType>(ctx_.washoff.func_type[k]);
            wp.coeff = ctx_.washoff.coeff[k];
            wp.expon = ctx_.washoff.expon[k];
            wp.sweep_effic = ctx_.washoff.sweep_effic[k];
            wp.bmp_effic = ctx_.washoff.bmp_effic[k];
        }
    }
}

// ============================================================================
// refreshTreatment() — recompile one treatment expression cell
// ============================================================================

/**
 * @brief Recompile one (node, pollutant) treatment expression from the live
 *        context and refresh the per-node has-treatment flag.
 *
 * @details The step loop (QualitySolver::applyTreatment) evaluates the
 * compiled cache (`ctx.treatment.compiled` / `has_treatment`), which
 * initQuality() builds once at start. The C API setters
 * (swmm_treatment_set/_clear) mutate the expression string only, so they call
 * this to keep the cache coherent — a mid-run treatment edit takes effect on
 * the next step. An empty expression clears the cell. Mirrors the
 * initQuality() compile (plain parse + pollutant_idx tag); the start-up cyclic
 * co-treatment check (Gap #85) is not re-run for runtime edits.
 *
 * @return 0 on success, or the nonzero treatment::parse error code (the cell
 *         is left cleared so a bad edit cannot leave a stale expression live).
 */
int SWMMEngine::refreshTreatment(int node_idx, int pollut_idx) noexcept {
    int np = ctx_.n_pollutants();
    int nn = ctx_.n_nodes();
    if (np <= 0 || nn <= 0)
        return 0;
    if (node_idx < 0 || node_idx >= nn || pollut_idx < 0 || pollut_idx >= np)
        return 0;
    if (ctx_.treatment.n_nodes != nn || ctx_.treatment.n_pollutants != np)
        ctx_.treatment.resize(nn, np);

    auto idx = static_cast<std::size_t>(node_idx * np + pollut_idx);
    const auto& expr_str = ctx_.treatment.expressions[idx];
    int rc = 0;
    if (expr_str.empty()) {
        ctx_.treatment.compiled[idx] = treatment::TreatExpr{};
    } else {
        treatment::TreatExpr te;
        // Resolve pollutant references against the deck's own names: a bare
        // pollutant name is legacy's second lookup (treatmnt.c:313) and R_xxx
        // its third. The lookup-less overload used here compiled neither, so
        // an expression naming a pollutant produced an EMPTY token list and
        // the treatment was skipped without any error.
        rc = treatment::parse(expr_str, te, ctx_.pollutant_names.names());
        if (rc == 0) {
            te.pollutant_idx = pollut_idx;
            ctx_.treatment.compiled[idx] = std::move(te);
        } else {
            ctx_.treatment.compiled[idx] = treatment::TreatExpr{};
        }
    }

    bool any = false;
    for (int p = 0; p < np && !any; ++p) {
        auto k = static_cast<std::size_t>(node_idx * np + p);
        any = !ctx_.treatment.compiled[k].tokens.empty();
    }
    ctx_.treatment.has_treatment[static_cast<std::size_t>(node_idx)] = any;
    return rc;
}

// ============================================================================
// refreshLIDDrainParams() — re-copy drain coefficients into the LID solver
// ============================================================================

/**
 * @brief Re-copy the drain-layer coefficients from the live context into the
 *        LID solver's per-unit parameter columns.
 *
 * @details The step loop reads the per-unit copies that LIDSolver::init()
 * makes from ctx.lid_controls.drain at start, so a swmm_lid_set_drain edit
 * would otherwise be silently inert mid-run. Mirrors the init() drain-layer
 * transfer for every unit (a handful of values; no per-unit state is touched,
 * so this is safe while the simulation is running).
 */
void SWMMEngine::refreshLIDDrainParams() noexcept {
    const auto& drain = ctx_.lid_controls.drain;
    // Mirror the LID init() unit conversions (issue #102): coeff/expon stay in
    // user units (converted at compute time by getDrainRate); the head-based
    // columns convert in|mm → ft and the delay converts hours → seconds.
    const double ucfRainDepth = ucf::UCF(ucf::RAINDEPTH, ctx_.options);
    for (int t = 0; t < lid_.numGroups(); ++t) {
        auto& g = lid_.group(t);
        for (int i = 0; i < g.count; ++i) {
            auto ui = static_cast<std::size_t>(i);
            int li = g.control_idx[ui];
            if (li < 0 || static_cast<std::size_t>(li) >= drain.size())
                continue;
            const auto& p = drain[static_cast<std::size_t>(li)];
            g.drain_coeff[ui] = p[0];
            g.drain_expon[ui] = p[1];
            g.drain_offset[ui] = p[2] / ucfRainDepth;
            g.drain_delay[ui] = p[3] * 3600.0;
            g.drain_hopen[ui] = p[4] / ucfRainDepth;
            g.drain_hclose[ui] = p[5] / ucfRainDepth;
        }
    }
}

// ============================================================================
// refreshAquiferParams() — re-derive GW flux-coefficient columns
// ============================================================================

/**
 * @brief Re-derive the groundwater solver's per-subcatchment flux-coefficient
 *        columns from the live context aquifers.
 *
 * @details The GW solver reads per-subcatchment copies of the aquifer
 * parameters made once at start (see the init transfer in initHydrology);
 * swmm_aquifer_set_param writes the context store, so mid-run edits of the
 * runtime-editable parameters call this to keep the copies coherent. Mirrors
 * the start-up transfer (same unit conversions) for the flux coefficients
 * only — the structural columns (porosity, field capacity, wilting point,
 * total depth) are pre-start-only and the GW state (theta, lower_depth) is
 * never touched.
 */
void SWMMEngine::refreshAquiferParams() noexcept {
    auto& gw = groundwater_.state();
    if (gw.k_sat.empty())
        return; // GW solver not initialized yet
    int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
    for (int i = 0; i < ctx_.n_subcatches(); ++i) {
        auto ui = static_cast<std::size_t>(i);
        int aq_idx = ctx_.subcatches.gw_aquifer[ui];
        if (aq_idx < 0)
            continue;
        auto uaq = static_cast<std::size_t>(aq_idx);

        gw.k_sat[ui] = ctx_.aquifers.conductivity[uaq] / ucf::Ucf[ucf::RAINFALL][unit_sys];
        gw.k_slope[ui] = ctx_.aquifers.conduct_slope[uaq];
        gw.tension_slope[ui] = ctx_.aquifers.tension_slope[uaq] / ucf::Ucf[ucf::LENGTH][unit_sys];
        gw.upper_evap_frac[ui] = ctx_.aquifers.upper_evap[uaq];
        gw.lower_evap_depth[ui] = ctx_.aquifers.lower_evap[uaq] / ucf::Ucf[ucf::LENGTH][unit_sys];
        gw.lower_loss_coeff[ui] = ctx_.aquifers.lower_loss[uaq] / ucf::Ucf[ucf::RAINFALL][unit_sys];
    }
}

namespace {
// Multispecies Phase 2 (S1): the pollutant family as a surface-species block.
// mcf mirrors legacy landuse.c:167-169: UCF(MASS) for mg, /1000 for ug, 1.0
// for counts — the expression the kernel used to evaluate inline.
/**
 * @brief Build per-pollutant surface buildup mass conversion multipliers.
 *
 * Used by surface quality mass accounting; no concentration conversion, state mutation or finite
 * validation. Allocation can throw.
 *
 * @param[in] ctx Borrowed pollutant count/units and project flow-unit settings.
 * @return Owned multiplier vector: UCF(MASS) for mg/L/default/missing units, divided by1000 for
 *     ug/L,1 for counts/L.
 */
std::vector<double> pollutantSurfaceMcf(const SimulationContext& ctx) {
    const int np = ctx.n_pollutants();
    std::vector<double> mcf(static_cast<std::size_t>(np > 0 ? np : 0));
    const double mass_ucf = ucf::UCF(ucf::MASS, ctx.options);
    for (int p = 0; p < np; ++p) {
        double m = mass_ucf;
        if (static_cast<std::size_t>(p) < ctx.pollutants.units.size()) {
            switch (ctx.pollutants.units[static_cast<std::size_t>(p)]) {
            case MassUnits::UG_PER_L:
                m = mass_ucf / 1000.0;
                break;
            case MassUnits::COUNTS_PER_L:
                m = 1.0;
                break;
            default:
                break;
            }
        }
        mcf[static_cast<std::size_t>(p)] = m;
    }
    return mcf;
}
/**
 * @brief Assemble a non-owning pollutant-family view for shared surface-quality kernels.
 *
 * No allocation, ownership transfer or dimension validation. All owners must remain
 * alive/unreallocated during view use; caller serializes kernel mutations.
 *
 * @param[in,out] ctx Borrowed coherent pollutant/catchment/land-use/ledger stores; kernel may
 *     mutate the pointed inventories.
 * @param[in] ls Borrowed initialized land-use solver parameter arrays.
 * @param[in,out] sq Borrowed mutable buildup store with aligned catchment/land-use/pollutant
 *     dimensions.
 * @param[in] mcf Borrowed per-pollutant mass multipliers; must outlive use of returned view.
 * @return Value containing borrowed pointers to parameters, concentrations, buildup, loads, ledgers
 *     and sweep state.
 */
surfacespecies::Block pollutantSurfaceBlock(SimulationContext& ctx,
                                            const landuse::LanduseSolver& ls,
                                            landuse::SurfaceQualitySoA& sq,
                                            const std::vector<double>& mcf) {
    surfacespecies::Block b;
    b.n = ctx.n_pollutants();
    b.nlu = ctx.n_landuses();
    b.bu_params = &ls.buildup_params;
    b.wo_params = &ls.washoff_params;
    b.buildup = &sq.buildup;
    b.conc = &ctx.subcatches.conc;
    b.ponded_qual = &ctx.subcatches.ponded_qual;
    b.runon_qual_rate = &ctx.subcatches.runon_qual_rate;
    b.total_load = &ctx.subcatches.total_load;
    b.mcf = &mcf;
    b.c_rain = &ctx.pollutants.c_rain;
    b.snow_only = &ctx.pollutants.snow_only;
    b.co_pollut = &ctx.pollutants.co_pollut;
    b.co_frac = &ctx.pollutants.co_frac;
    auto& mb = ctx.mass_balance;
    b.led_surface_buildup = &mb.qual_surface_buildup;
    b.led_wet_deposition = &mb.qual_wet_deposition;
    b.led_bmp_removal = &mb.qual_bmp_removal;
    b.led_infil_loss = &mb.qual_infil_loss;
    b.led_runoff_load = &mb.qual_runoff_load;
    b.led_sweeping = &mb.qual_sweeping;
    b.led_ponded_lost = &mb.qual_ponded_lost;
    b.sweep_now = &ctx.subcatches.sweep_now;
    b.sweep_removal = &ctx.landuses.sweep_removal;
    return b;
}
} // namespace

// ============================================================================
// stepSurfaceQuality() — surface quality buildup + washoff for one substep
// ============================================================================

/**
 * @brief Compute surface quality buildup and washoff for one substep.
 *
 * @details Matching legacy surfqual_getBuildup + surfqual_getWashoff.
 *          Iterates over subcatchments, pollutants, and land uses to
 *          accumulate buildup and compute washoff loads.
 *
 */
void SWMMEngine::stepSurfaceQuality(double dt_runoff) noexcept {
    // Multispecies Phase 2 (S1): the arithmetic lives in
    // quality/SurfaceSpeciesKernel.cpp, shared with the reaction species.
    if (ctx_.n_pollutants() > 0) {
        const auto mcf = pollutantSurfaceMcf(ctx_);
        auto b = pollutantSurfaceBlock(ctx_, landuse_solver_, surface_quality_, mcf);
        surfacespecies::step(ctx_, b, dt_runoff, old_runoff_time_);
    }
}

// ============================================================================
// bookWashoffLoads() — the washoff MASS bookings, deferred past the LID units
// ============================================================================

/**
 * @brief Book this runoff step's washoff mass, now that the LID units have
 *        run and it is known how much of the inflow actually left.
 *
 * @details legacy surfqual_getWashoff (surfqual.c:322-371) forms ONE washoff
 *          concentration, over the PRE-LID inflow volume vOut1 — which is why
 *          stepSurfaceQuality still forms `conc` where it does — and then
 *          books it against THREE different volumes:
 *
 *          - `vLost = vOut1 - vOut2` never reaches the network at all. Its
 *            share up to VlidInfil is Infiltration Loss; the remainder is BMP
 *            Removal (surfqual.c:338-353).
 *          - the subcatchment's own reported total takes `vOut2`, the surface
 *            runoff plus the LID drains (surfqual.c:356).
 *          - the Surface Runoff ledger row takes `vSurfOut` ONLY. The drain
 *            half is booked beside the drains themselves, because a drain can
 *            reach a different outlet than its parent (surfqual.c:363-367,
 *            lid.c:1513-1515).
 *
 *          v6 booked `cOut * vOut1` for both the total and the ledger, so
 *          every deck whose units capture a large share of their inflow
 *          reported mass the system never received. `duobiocell` and
 *          `more-process-100-bio-cell` book all 40 kg of their [LOADINGS] as
 *          Surface Runoff where legacy books it as BMP Removal. The
 *          concentration was already right; only the bookings were wrong, and
 *          they cannot be made until A6 has run the units.
 */
void SWMMEngine::bookWashoffLoads(double dt_runoff) noexcept {
    const int np = ctx_.n_pollutants();
    const int ns = ctx_.n_subcatches();
    const bool species = msxsurf::active(ctx_);
    if ((np <= 0 && !species) || ns <= 0 || ctx_.options.ignore_quality)
        return;

    std::vector<double> lid_infil_vol(static_cast<std::size_t>(ns), 0.0);
    for (int t = 0; t < lid_.numGroups(); ++t) {
        const auto& g = lid_.group(t);
        for (int u = 0; u < g.count; ++u) {
            auto uu = static_cast<std::size_t>(u);
            int sc = g.subcatch_idx[uu];
            if (sc < 0 || sc >= ns)
                continue;
            lid_infil_vol[static_cast<std::size_t>(sc)] += g.infil_loss[uu] * g.area[uu];
        }
    }
    if (np > 0) {
        const auto mcf = pollutantSurfaceMcf(ctx_);
        auto b = pollutantSurfaceBlock(ctx_, landuse_solver_, surface_quality_, mcf);
#ifdef OPENSWMM_HAS_2D
        b.to_surface = &surface_router_.subcatchCells().mappedMask();
#endif
        surfacespecies::bookPostLid(ctx_, b, dt_runoff, lid_infil_vol);
    }
    // Multispecies Phase 2: the species' post-LID bookings, same volumes.
    if (species)
        msxsurf::bookPostLid(ctx_, dt_runoff, lid_infil_vol);
}

// ============================================================================
// stepGroundwater() — groundwater computation for one substep
// ============================================================================

/**
 * @brief Execute groundwater computation for one substep.
 *
 * @details Runs the groundwater ODE solver for all subcatchments, then
 *          scatters GW lateral flow contributions to receiving nodes
 *          and accumulates groundwater inflow mass balance.
 *
 */
void SWMMEngine::stepGroundwater(double dt_runoff) noexcept {
    int ns = ctx_.n_subcatches();
    // Legacy keeps Subcatch.area in ft2 as area / UCF(LANDAREA) (ac or ha
    // over 2.2956e-5 / 0.92903e-5): 43561.6 ft2 per acre, not 43560, and
    // 107 639 ft2 per hectare — the exact-acre constant was 3.7e-5 off on
    // US decks and a factor 2.47 off on SI decks.
    const double ucf_landarea = ucf::UCF(ucf::LANDAREA, ctx_.options);

    // GW surface water head and available node flow are pre-computed by
    // assembleGWCoupling() before this function is called.

    // Per-subcatchment inputs, formed as legacy subcatch_getRunoff hands
    // them to gwater_getGroundwater (subcatch.c:738) and as it then scales
    // them (gwater.c): the pervious-subarea evaporation VOLUME Vpevap and
    // the infiltration VOLUME Vinfil + VlidInfil, each divided by the FULL
    // subcatchment area and then by tStep — in that order — and FracPerv =
    // subcatch_getFracPerv, which folds the pervious LID footprint in.
    //
    // subcatches.evap_loss / infil_loss are the wrong quantities here: the
    // evap loss is the whole subcatchment's (impervious subareas included,
    // so the available aquifer evaporation was under-stated on every deck
    // with impervious cover), and both are rates over the NON-LID area
    // formed as V / dt / A — a different rounding from legacy's V / A / dt
    // that drifted example5-3aquifers at the 1e-7 level from period 23.
    //
    // The LID shares (legacy evalLidUnit: VlidInfil from every unit,
    // Vpevap from the pervious ones — isLidPervious: no storage layer, or a
    // storage layer that exfiltrates) come from the LID solver, which now
    // runs before this step as it does in legacy.
    gw_frac_perv_.assign(static_cast<std::size_t>(ns), 0.0);
    gw_perv_evap_.assign(static_cast<std::size_t>(ns), 0.0);
    gw_infil_rate_.assign(static_cast<std::size_t>(ns), 0.0);
    {
        const auto& rsoa = runoff_.soa();
        gw_lid_perv_area_.assign(static_cast<std::size_t>(ns), 0.0);
        gw_lid_infil_vol_.assign(static_cast<std::size_t>(ns), 0.0);
        gw_lid_perv_evap_vol_.assign(static_cast<std::size_t>(ns), 0.0);
        auto& lid_perv_area = gw_lid_perv_area_;
        auto& lid_infil_vol = gw_lid_infil_vol_;
        auto& lid_perv_evap_vol = gw_lid_perv_evap_vol_;
        for (int t = 0; t < lid_.numGroups(); ++t) {
            const auto& g = lid_.group(t);
            for (int u = 0; u < g.count; ++u) {
                auto uu = static_cast<std::size_t>(u);
                int sc = g.subcatch_idx[uu];
                if (sc < 0 || sc >= ns)
                    continue;
                auto usc = static_cast<std::size_t>(sc);
                const bool pervious = (g.stor_thick[uu] == 0.0 || g.stor_ksat[uu] > 0.0);
                lid_infil_vol[usc] += g.infil_loss[uu] * g.area[uu];
                if (pervious) {
                    lid_perv_area[usc] += g.area[uu];
                    lid_perv_evap_vol[usc] += g.evap_loss[uu] * g.area[uu];
                }
            }
        }
        for (int i = 0; i < ns; ++i) {
            auto ui = static_cast<std::size_t>(i);
            double total_area =
                ctx_.subcatches.area[ui] / ucf_landarea; // legacy Subcatch.area (ft2)
            if (total_area <= 0.0)
                continue;
            double frac_perv = 1.0 - ctx_.subcatches.frac_imperv[ui];
            const double lid_area = (ui < ctx_.subcatches.total_lid_area_ft2.size())
                                        ? ctx_.subcatches.total_lid_area_ft2[ui]
                                        : 0.0;
            if (lid_area > 0.0) {
                frac_perv = (frac_perv * (total_area - lid_area) + lid_perv_area[ui]) / total_area;
                frac_perv = std::min(frac_perv, 1.0);
            }
            gw_frac_perv_[ui] = frac_perv;
            const double v_pevap = (ui < rsoa.perv_evap_vol.size() ? rsoa.perv_evap_vol[ui] : 0.0) +
                                   lid_perv_evap_vol[ui];
            const double v_infil =
                (ui < rsoa.infil_vol.size() ? rsoa.infil_vol[ui] : 0.0) + lid_infil_vol[ui];
            gw_perv_evap_[ui] = v_pevap / total_area / dt_runoff;
            gw_infil_rate_[ui] = v_infil / total_area / dt_runoff;
        }
    }

    // U3 (track I-b): 2D per-cell infiltration whose destination is
    // SUBCATCH_AQUIFER recharges the containing subcatchment's legacy
    // aquifer. The router accumulated it in m³ since the last drain; the GW
    // solver's `infil_rate` is ft/s over the FULL subcatchment area, so the
    // volume converts with the area and this runoff step. Cells outside every
    // polygon contributed nothing (they stayed LOST, warned at initialize).
    const double* gw_infil_ptr = gw_infil_rate_.data();
#ifdef OPENSWMM_HAS_2D
    if (surface_router_.isActive() && dt_runoff > 0.0) {
        surface_router_.drainSubcatchRecharge(gw_2d_recharge_vol_);
        if (!gw_2d_recharge_vol_.empty()) {
            gw_infil_with_2d_.assign(gw_infil_rate_.begin(), gw_infil_rate_.end());
            constexpr double kM3ToFt3 = 1.0 / (ucf::FT_TO_M * ucf::FT_TO_M * ucf::FT_TO_M);
            for (int i = 0; i < ns && i < static_cast<int>(gw_2d_recharge_vol_.size()); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                const double vol_m3 = gw_2d_recharge_vol_[ui];
                if (vol_m3 <= 0.0)
                    continue;
                const double area_ft2 = ctx_.subcatches.area[ui] / ucf_landarea;
                if (area_ft2 <= 0.0)
                    continue;
                gw_infil_with_2d_[ui] += (vol_m3 * kM3ToFt3) / (area_ft2 * dt_runoff);
                ctx_.mass_balance.gw_infil_2d_recharge += vol_m3 * kM3ToFt3;
                // G1-c item 1: the 2D ledger's transfer row is booked HERE,
                // at delivery, from the same volume (SurfaceRouter2D keeps
                // only what is still in flight).
                ctx_.mass_balance_2d.infil_to_aquifer += vol_m3;
            }
            gw_infil_ptr = gw_infil_with_2d_.data();
        }
    }
#endif

    // Pass actual infiltration rate to groundwater (upper zone percolation input).
    // sw_head is read from the pre-assembled subcatches.gw_sw_head[].
    // Legacy uses getDateTime(NewRunoffTime), not the routing clock, for
    // monthly aquifer evaporation patterns. Runoff can be ahead of routing.
    const int gw_evap_month = datetime::monthOfYear(
        datetime::addSeconds(ctx_.options.start_date, (new_runoff_ms_ + 1.0) / 1000.0));
    groundwater_.execute(ctx_, dt_runoff, ctx_.climate_state.evap_rate, gw_infil_ptr,
                         ctx_.subcatches.gw_sw_head.data(), gw_frac_perv_.data(),
                         gw_perv_evap_.data(), gw_evap_month);

    // Store GW flow rates in subcatch state for Phase 2 interpolation.
    // GW flow is in ft/sec (rate per unit area).
    // Convert to CFS: q_cfs = gw_flow * area_ft2
    // Note: do NOT scatter to lat_flow here — Phase 2 does interpolated scatter.
    // Note: do NOT accumulate routing_gw_inflow here — updateRoutingMassBalance does it.
    const auto& gw_flow_rates = groundwater_.state().gw_flow; // empty without aquifers
    for (int i = 0; i < ns; ++i) {
        auto ui = static_cast<std::size_t>(i);
        double gw_rate = ui < gw_flow_rates.size() ? gw_flow_rates[ui] : 0.0; // ft/sec
        double area_ft2 = ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
        ctx_.subcatches.gw_flow[ui] = gw_rate * area_ft2; // CFS

        // Gap #40: propagate max infiltration volume to SubcatchData for next
        // runoff step.  If no GW is active, leave the default (DBL_MAX = no cap).
        if (ctx_.subcatches.gw_aquifer[ui] >= 0) {
            ctx_.subcatches.gw_max_infil_vol[ui] = groundwater_.state().max_infil_vol[ui];
        }
    }

    // Gap #63: Accumulate per-subcatch GW statistics.
    // All GWSoA outputs are ft/sec (per unit area); multiply by area*dt for ft³.
    const auto& gws = groundwater_.state();
    for (int i = 0; i < ns; ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (ctx_.subcatches.gw_aquifer[ui] < 0)
            continue;
        double area_ft2 = ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
        ctx_.subcatches.stat_gw_infil_vol[ui] += gw_infil_rate_[ui] * area_ft2 * dt_runoff;
        ctx_.subcatches.stat_gw_upper_evap_vol[ui] += gws.upper_evap[ui] * area_ft2 * dt_runoff;
        ctx_.subcatches.stat_gw_lower_evap_vol[ui] += gws.lower_evap[ui] * area_ft2 * dt_runoff;
        ctx_.subcatches.stat_gw_deep_perc_vol[ui] += gws.deep_loss[ui] * area_ft2 * dt_runoff;
        double flow_cfs = ctx_.subcatches.gw_flow[ui]; // CFS (already computed above)
        ctx_.subcatches.stat_gw_flow_vol[ui] += flow_cfs * dt_runoff;
        if (flow_cfs > ctx_.subcatches.stat_gw_max_flow[ui])
            ctx_.subcatches.stat_gw_max_flow[ui] = flow_cfs;
        const double water_table = gws.lower_depth[ui] + gws.bottom_elev[ui];
        ctx_.subcatches.stat_gw_sum_theta[ui] += gws.theta[ui] * dt_runoff;
        ctx_.subcatches.stat_gw_sum_depth[ui] += water_table * dt_runoff;
        ctx_.subcatches.stat_gw_final_theta[ui] = gws.theta[ui];
        ctx_.subcatches.stat_gw_final_depth[ui] = water_table;
        ctx_.subcatches.stat_gw_time[ui] += dt_runoff;
        ctx_.subcatches.stat_gw_steps[ui]++;
    }
}

// ============================================================================
// stepRouting() — Phase B: hydraulic and quality routing
// ============================================================================

/**
 * @brief Execute Phase B: hydraulic and quality routing.
 *
 * @details Evaluates controls, computes inflows (external, DWF, RDII),
 *          runs hydraulic routing, inlet capture, culvert control,
 *          exfiltration, and quality transport.
 *
 */
void SWMMEngine::stepRouting(double dt_routing) {
    quality_.beginFvWindow();
    last_step_steady_ = false;

    // ================================================================
    // PHASE B: ROUTING (once per routing step)
    // Reference: routing_execute() in legacy routing.c
    // ================================================================

    // Legacy dates this whole step — the control rules, every inflow —
    // with getDateTime(NewRoutingTime) taken at routing_execute entry
    // (swmm5.c getDateTime: StartDateTime + (elapsedMsec + 1) / 1000
    // seconds), the START of the step plus 1 ms, so a step landing exactly
    // on a pattern / time-series / RDII boundary reads the interval that
    // begins there. Formed from the ms clock, not from current_time +
    // 0.001: the ms count is an exact integer, so (ms + 1) / 1000 is
    // legacy's number, while the seconds clock carries its own accumulated
    // rounding and 0.001 is not representable.
    const double routing_secs = (ctx_.elapsed_ms + 1.0) / 1000.0;
    const double routing_date = datetime::addSeconds(ctx_.options.start_date, routing_secs);

    // B0a. Check if between routing events — skip routing if so
    //      (legacy isBetweenEvents(), routing.c). The test takes legacy's
    //      currentDate, the one formed just above: ctx_.current_date is the
    //      seconds clock WITHOUT legacy's 1 ms, so a step starting exactly on
    //      an event's end date read as "still inside the event" and routed one
    //      step past every window legacy had already closed (events-example
    //      diverged at period 864 = Event[0].end for precisely this reason).
    //      The index advances by ONE event per call, which is where legacy
    //      puts it — inside the > end branch — and not by a sweep to the first
    //      unexpired event: legacy re-tests the next one on the next step.
    between_events_ = isBetweenEvents(routing_date);
    if (between_events_) {
        // legacy initSystemInflows() runs BEFORE the event test, and both it
        // and the node_/link_setOldQualState it calls roll the old state AND
        // ZERO the new one (routing.c:432, node.c, link.c). v6 splits those:
        // save_lat_qual_state() (step(), every step) does the roll, while the
        // zero is implicit in clearInflowSources/assembleLateralInflows and in
        // the quality router assigning conc — all of which this early return
        // skips. Without it a skipped window keeps reporting the last routed
        // step's lateral inflow and concentrations forever, where legacy,
        // having zeroed them and then routed nothing, reports none.
        std::fill(ctx_.nodes.lat_flow.begin(), ctx_.nodes.lat_flow.end(), 0.0);
        if (!ctx_.options.ignore_quality) {
            std::fill(ctx_.nodes.conc.begin(), ctx_.nodes.conc.end(), 0.0);
            std::fill(ctx_.links.conc.begin(), ctx_.links.conc.end(), 0.0);
        }
        if (next_event_ < static_cast<int>(ctx_.events.size()) &&
            routing_date > ctx_.events[static_cast<size_t>(next_event_)].end) {
            next_event_++;
        }
        return;
    }

    // B0. Half-step mass balance update (P8-G12)
    // Legacy: massbal_updateRoutingTotals(routingStep/2) at start of routing
    // (mass balance accumulators updated with half the step's contribution)

    // B1a. Evaluate pump startup/shutoff depth hysteresis ONCE per timestep
    //      (matching legacy routing.c: link_setTargetSetting runs BEFORE controls_evaluate)
    hydstruct_.updatePumpTargetSettings(ctx_);

    // B1b. Evaluate control rules (P8-G18: orifice gradual open/close)
    //      Control rules can override pump target_setting set above.
    //      legacy evaluateControlRules: at currentDate (above), only when
    //      RuleStep == 0 or the ms clock sits on the rule grid
    //      (|NewRoutingTime - NewRuleTime| < 1).
    const bool rule_time_reached =
        ctx_.options.rule_step <= 0.0 || std::fabs(ctx_.elapsed_ms - new_rule_time_ms_) < 1.0;
    {
        perf::ProcessTimer t_controls(perf::ProcessPhase::step_controls);
        controls_.evaluate(ctx_, routing_date, dt_routing, rule_time_reached);
    }
    // Apply setting transitions: move setting toward target_setting
    perf::ProcessTimer t_settings(perf::ProcessPhase::step_settings);
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        double target = ctx_.links.target_setting[uj];
        double current = ctx_.links.setting[uj];
        if (target != current) {
            // Update the open<->closed transition timestamp ONLY when one
            // side of the change crosses zero, matching legacy
            // routing.c:295-299. LINK_TIMEOPEN / LINK_TIMECLOSED rule
            // premises read this via ctx.links.time_last_set. (P1-C09)
            if (target * current == 0.0)
                ctx_.links.time_last_set[uj] = routing_date; // legacy: = currentDate

            // Gradual transition (P8-G18): use orifice open/close rate
            // Legacy: link_setSetting() applies orate for time-based ramp
            // orate is stored in hours (from inp file); convert to seconds
            // Legacy: Orifice[k].orate = x[4] * 3600 (hours → seconds)
            // Legacy: step = tstep / Orifice[k].orate (fraction of full opening per step)
            const int orr = ctx_.link_subtypes.orifice_row(j);
            double orate_sec =
                ((orr >= 0) ? ctx_.link_subtypes.orifices.orate[static_cast<std::size_t>(orr)]
                            : 0.0) *
                3600.0;
            if (orate_sec > 0.0 && dt_routing > 0.0) {
                double step = dt_routing / orate_sec;
                double delta_val = std::fabs(target - current);
                if (step + 0.001 >= delta_val) {
                    ctx_.links.setting[uj] = target;
                } else if (target > current) {
                    ctx_.links.setting[uj] = current + step;
                } else {
                    ctx_.links.setting[uj] = current - step;
                }
            } else {
                // Instantaneous transition (rate == 0 or non-orifice links)
                ctx_.links.setting[uj] = target;
            }
        }
    }
    t_settings.stop();

    // B2. Compute all inflow sources into decomposed arrays, then assemble.
    //     Each source writes to its own per-node buffer; assembleLateralInflows()
    //     sums them all into nodes.lat_flow[] for the routing solver.
    ctx_.nodes.clearInflowSources();

    {
        perf::ProcessTimer t_inflows(perf::ProcessPhase::step_inflows);
        inflow_.computeAll(ctx_, routing_date, dt_routing);
    }
    // BW-MSX: this step's species washoff joins the external species loads
    // (msx_ext_mass_in, re-zeroed by computeAll) that the ARD engine, the
    // legacy MSX dispatch and LARD consume later in the step.
    if (!ctx_.options.ignore_quality)
        msxsurf::deliver(ctx_, dt_routing);
    // Review D1/F21: species mass the 2D surface and the aquifer handed to
    // nodes, at the coupled volume's own delivery rate.
    if (!ctx_.options.ignore_quality)
        transport::drainMsxCouplingQueue(ctx_, dt_routing);

    // B2a. RDII inflows — apply pre-computed values from wet weather step,
    //      or, under [FILES] USE RDII, the interface file's flows (legacy
    //      addRdiiInflows() always reads from the RDII file; USE just
    //      changes whose file it is).
    //      Dated like every other legacy inflow: addRdiiInflows(currentDate)
    //      takes currentDate = getDateTime(NewRoutingTime) at routing_execute
    //      entry, i.e. the START of this step PLUS legacy's 1 ms (swmm5.c
    //      getDateTime adds (elapsedMsec + 1)). The raw start time picked the
    //      previous RDII block whenever a variable step happened to end 1 ms
    //      before a block boundary (rtk-long, day 142: legacy applied the
    //      08:05 record at a step starting 08:04:59.999, v6 the 08:00 one,
    //      and the two runs never re-converged).
    if (!ctx_.options.ignore_rdii) {
        if (rdii_iface_file_.isOpen() && !rdii_iface_file_.isWriting()) {
            rdii_iface_file_.applyFlows(ctx_, routing_date);
        } else {
            perf::ProcessTimer t_rdii(perf::ProcessPhase::step_rdii);
            rdii_.applyRdiiInflows(ctx_, routing_secs);
        }
    }

    // B2b. Interface file inflows (from upstream model coupling) — legacy
    //      addIfaceInflows(currentDate), the same +1 ms date.
    iface_.readInflows(ctx_, routing_date);

    bool lids_changed = false; // a sealed lid blew out or was capped (2D builds)
    // B2c. Freeze prior receipts before the actual native lateral drain.
#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_)
        live_passive_exchange_->freeze(ctx_, dt_routing);
    if (split_ && split_->material_issuer)
        split_->material_issuer->freeze(dt_routing);
#endif
    assembleLateralInflows(dt_routing);
#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_)
        live_passive_exchange_->observeDrain(ctx_);
    if (split_ && split_->material_issuer)
        split_->material_issuer->observeDrain();
#endif

#ifdef OPENSWMM_HAS_2D
    // B2c. Pre-routing: update outfall boundary heads from 2D surface state.
    //      Must happen after setOutfallDepths() (called inside router_.step)
    //      but the 2D pre-routing hook modifies outfall heads from 2D state.
    //      Sealed lids first: a blowout releases the node's pressure head to its rim
    //      before the step, a capped lid's pond leaves its node (while FV still lets the
    //      node pond), and FV takes the changed ponding flags from its mesh.
    lids_changed = surface_router_.updateSealedLids(ctx_, dt_routing);
    if (lids_changed) {
        releaseCappedPonds(dt_routing);
        router_.refreshFvNodePonding(ctx_);
    }
    surface_router_.updateOutfallsPreRouting(ctx_, dt_routing);
    if (split_ && split_->role == SWMM_SPLIT_NETWORK && !split_->mapped_outfalls.empty())
        splitExchange(SWMM_SPLIT_OUTFALL_PREPARE, dt_routing);
#endif

    // B2d. Check if system is in steady state — skip routing if so
    //       (matching legacy isInSteadyState() in routing.c)
    int action_count = controls_.lastActionCount();
    const bool has_lid_nodes =
        std::any_of(ctx_.node_subtypes.storages.lid.begin(), ctx_.node_subtypes.storages.lid.end(),
                    [](const auto& c) { return c.control >= 0; });
    // A lid that blew out or was capped changed the node state this step: route it.
    if (!has_lid_nodes && !lids_changed && isInSteadyState(action_count)) {
        last_step_steady_ = true;
        return;
    }
#ifdef OPENSWMM_HAS_2D
    if (split_ && split_->role == SWMM_SPLIT_NETWORK && !split_->mesh_richards_nodes.empty()) {
        splitExchange(SWMM_SPLIT_LID_TRIAL, dt_routing);
        splitExchange(SWMM_SPLIT_LID_ACCEPT, dt_routing);
    } else
        surface_router_.prepareLidStep(ctx_, dt_routing, ctx_.climate_state.evap_rate);
#else
    lidnode::prepareStep(ctx_, dt_routing, ctx_.climate_state.evap_rate);
#endif
    tracePhase(SWMM_PHASE_LID_ADMISSION_PREPARED, ctx_.current_time, dt_routing);
    // legacy routeFlow: the hydraulic old state rolls only on a routed step.
    ctx_.save_hyd_state();
#ifdef OPENSWMM_HAS_2D
    // Ordinary dynamic-wave volume averages endpoint net rates. Replace only
    // the source part of its old endpoint with this interval's held rate.
    // Node LID storage already integrates lateral inflow as rate * duration.
    if (hasSourceDelivery())
        for (int n = 0; n < ctx_.n_nodes(); ++n)
            if (!lidnode::active(ctx_, n))
                ctx_.nodes.old_net_inflow[n] += sourceDeliveryRate(n) - sourceDeliveryRate(n, true);
#endif

    // B3. Hydraulic routing (batch xsect geometry → batch momentum)
    //     Includes: conduit flow, pump/orifice/weir/outlet flow,
    //     divider logic, outfall boundary conditions
    // Pass non-conduit flow callback so pumps/orifices/weirs/outlets are
    // computed INSIDE the DW Picard iteration loop (matching legacy findLinkFlows).
    // The callback applies under-relaxation for iterations > 0, matching legacy
    // findNonConduitFlow() lines 435-438 in dynwave.c.
    constexpr double OMEGA_NC = 0.5; // under-relaxation for non-conduit flows
    // Pre-fetch the non-conduit index list (built once at init)
    const auto& nc_idx = hydstruct_.nonConduitIndices();
    auto& dw = router_.dwSolver();
    std::exception_ptr split_error;
    // With no LID cells and no Richards column on any storage node, lidnode::active is false
    // for every node and lidnode::exchangePorts returns the flow it is given, so the callback
    // skips those calls. Read once per step: the cells are built at initialization.
    const auto& lid_states = ctx_.node_subtypes.storages.lid_state;
    const bool any_lid_node = std::any_of(lid_states.begin(), lid_states.end(), [](const auto& s) {
        return !s.cells.empty() || s.richards;
    });
    auto non_conduit_fn = [this, &nc_idx, &dw, &split_error, any_lid_node](SimulationContext& ctx,
                                                                           double dt, int step) {
        if (split_error)
            return;
        auto& links = ctx.links;

        // PARITY: legacy findLinkFlows (dynwave.c:383-398) processes
        // non-conduit links ONE AT A TIME in link-index order —
        // findNonConduitFlow(i) computes the link's flow from the CURRENT
        // node inflow/outflow accumulators, then updateNodeFlows(i)
        // immediately scatters it. Batch-computing all structures before
        // scattering breaks pump flow-limiting whenever two pumps share a
        // wet well: the second pump's getModPumpFlow must see the first
        // pump's draw already in Node.outflow (Bellinge G70F11Pp1/p2).
        //
        // Each per-link compute threads the DW solver's per-node
        // surface-area buffer through so (a) the pump limiter reads the
        // live Xnode.newSurfArea equivalent, and (b) orifices scatter their
        // per-structure surfArea at their sequential position (matching
        // legacy findNonConduitSurfArea + updateNodeFlows ordering).
        double* surf_buf = dw.nodeNewSurfAreaDataMut();

        for (std::size_t k = 0; k < nc_idx.size(); ++k) {
            int j = nc_idx[k];
            auto uj = static_cast<std::size_t>(j);

            double q_last = links.flow[uj];
            const bool bypassed = dw.isBypassed(j);

            if (!bypassed) {
                // Compute this link's flow (sets links.flow / links.dqdh /
                // per-structure surf areas). dqdh is zeroed inside, matching
                // legacy findNonConduitFlow (dynwave.c:423); only per-type
                // code with a usable derivative overwrites it (orifice, weir,
                // outlet=0, pump3/4/5). Do NOT approximate a q/(2·dh) here.
                // Surface ponding can be perched above an unsaturated profile.
                // Each ordinary structure sees the head at its own layer port.
                const int a = links.node1[uj], b = links.node2[uj];
                if (any_lid_node && a >= 0 && b >= 0 &&
                    (lidnode::active(ctx, a) || lidnode::active(ctx, b))) {
                    const double da = ctx.nodes.depth[a], db = ctx.nodes.depth[b];
                    const double ha = ctx.nodes.head[a], hb = ctx.nodes.head[b];
                    const double va = ctx.nodes.old_volume[a], vb = ctx.nodes.old_volume[b];
                    ctx.nodes.depth[a] = lidnode::portDepth(ctx, a, lidnode::portOffset(ctx, j, a));
                    ctx.nodes.depth[b] = lidnode::portDepth(ctx, b, lidnode::portOffset(ctx, j, b));
                    ctx.nodes.head[a] = ctx.nodes.invert_elev[a] + ctx.nodes.depth[a];
                    ctx.nodes.head[b] = ctx.nodes.invert_elev[b] + ctx.nodes.depth[b];
                    ctx.nodes.old_volume[a] += lidnode::heldVolume(ctx, a);
                    ctx.nodes.old_volume[b] += lidnode::heldVolume(ctx, b);
                    hydstruct_.computeNonConduitFlowOne(ctx, dt, surf_buf, j);
                    ctx.nodes.depth[a] = da;
                    ctx.nodes.depth[b] = db;
                    ctx.nodes.head[a] = ha;
                    ctx.nodes.head[b] = hb;
                    ctx.nodes.old_volume[a] = va;
                    ctx.nodes.old_volume[b] = vb;
                } else {
                    hydstruct_.computeNonConduitFlowOne(ctx, dt, surf_buf, j);
                }

                double q_new = links.flow[uj];
                // Under-relaxation for iterations > 0 (legacy dynwave.c:435-438);
                // pumps are exempt.
                if (step > 0 && links.type[uj] != LinkType::PUMP) {
                    q_new = (1.0 - 0.5) * q_last + 0.5 * q_new;
                    // Don't allow flow to change direction without first being ~0
                    if (q_new * q_last < 0.0)
                        q_new = 0.001 * (q_new >= 0.0 ? 1.0 : -1.0);
                }
                links.flow[uj] = q_new;
            } else {
                // Bypassed: hold flow/dqdh at the previous iteration's value
                // (legacy skips findNonConduitFlow) but STILL scatter the held
                // orifice surface area — legacy updateNodeFlows runs for
                // bypassed links too, adding the held Link.surfArea1/2.
                hydstruct_.scatterHeldSurfArea(ctx, surf_buf, j);
            }

            const double before_surface = links.flow[uj];
            links.flow[uj] = boundSurfaceOutfallFlow(ctx, j, before_surface);
            if (links.flow[uj] != before_surface)
                links.dqdh[uj] = 0.0;

            const double before_port = links.flow[uj];
            if (any_lid_node)
                links.flow[uj] = lidnode::exchangePorts(ctx, j, before_port, dt);
            if (before_port != 0.0 && links.flow[uj] != before_port)
                links.dqdh[uj] *= links.flow[uj] / before_port;

            // Scatter to node inflow/outflow (legacy updateNodeFlows) —
            // IMMEDIATELY, so later links in this loop see the update.
            double q = links.flow[uj];
            int n1 = links.node1[uj], n2 = links.node2[uj];
            if (n1 < 0 || n2 < 0)
                continue;
            auto un1 = static_cast<std::size_t>(n1);
            auto un2 = static_cast<std::size_t>(n2);
            if (q >= 0.0) {
                ctx.nodes.outflow[un1] += q;
                ctx.nodes.inflow[un2] += q;
            } else {
                ctx.nodes.inflow[un1] -= q;
                ctx.nodes.outflow[un2] -= q;
            }

            // Scatter dqdh — legacy dynwave.c lines 565-575:
            // TYPE4_PUMP adds dqdh to node1 (inlet) only; skip node2.
            //
            // Only when the dynamic-wave solver owns this step. This callback is
            // SHARED with the finite-volume router, which never calls
            // DWSolver::init, so the accumulator below is an empty vector there
            // — writing to it corrupted the heap for any FV model carrying a
            // pump, orifice, weir or outlet. Skipping is not merely safe, it is
            // correct: ∂Q/∂h is the head sensitivity the implicit node
            // continuity solve needs, and an explicit solver has no such solve.
            if (dw.isInitialized()) {
                double dqdh = links.dqdh[uj];
                const int pr_t4 = ctx_.link_subtypes.pump_row(j);
                const bool is_type4_pump =
                    (links.type[uj] == LinkType::PUMP && pr_t4 >= 0 &&
                     ctx_.link_subtypes.pumps.curve_type[static_cast<std::size_t>(pr_t4)] == 4);
                dw.nodeSumDqdh(n1) += dqdh;
                if (!is_type4_pump)
                    dw.nodeSumDqdh(n2) += dqdh;
                if (dw.tracksPressureStep()) {
                    const double abs_dqdh = std::fabs(dqdh);
                    dw.nodeSumDqdhReg(n1) += abs_dqdh;
                    if (!is_type4_pump)
                        dw.nodeSumDqdhReg(n2) += abs_dqdh;
                }
            }
        }

#ifdef OPENSWMM_HAS_2D
        // Windowless-coupling conductance (2026-07-29 plan §5.4): the 2D
        // exchange head sensitivity G = −∂Q/∂h ≥ 0 on the node continuity
        // denominator — pure damping for the drain/spill Picard churn the
        // zero-sensitivity explicit source produced. Gated to the default
        // EXPLICIT node continuity until the SEMI_IMPLICIT denominator sign
        // convention is ruled on (DynamicWave.cpp:2932, pre-existing).
        if (dw.isInitialized() && surface_router_.isActive() &&
            ctx_.options.node_continuity == NodeContinuity::EXPLICIT) {
            std::vector<std::pair<int, double>> gs;
            surface_router_.computeCouplingConductances(ctx_, gs);
            for (const auto& [gn, gv] : gs) {
                dw.nodeSumDqdh(gn) += gv;
                dw.nodeCouplingDqdh(gn) += gv;
                if (dw.tracksPressureStep())
                    dw.nodeSumDqdhReg(gn) += std::fabs(gv);
            }
        }
        if (dw.isInitialized() && split_ && split_->role == SWMM_SPLIT_NETWORK &&
            ctx_.options.node_continuity == NodeContinuity::EXPLICIT) {
            // This callback runs inside an OpenMP single region, including
            // its inactive one-thread form. Never unwind across that region.
            try {
                std::vector<std::pair<int, double>> gs;
                splitExchange(SWMM_SPLIT_CONDUCTANCE, dt, &gs);
                for (const auto& [node, value] : gs) {
                    dw.nodeSumDqdh(node) += value;
                    dw.nodeCouplingDqdh(node) += value;
                    if (dw.tracksPressureStep())
                        dw.nodeSumDqdhReg(node) += std::fabs(value);
                }
            } catch (...) {
                split_error = std::current_exception();
            }
        }
#endif
    };
    // B3-pre. Exfiltration (storage node Green-Ampt seepage).
    //         Must run BEFORE router_.step() so that pre-computed exfil rates
    //         (written to nodes.storage_exfil_loss) are available to
    //         Router::initNodeFlows() for joint evap+exfil capping.
    exfil_.computeAll(ctx_, dt_routing);

    int iters;
    {
        openswmm::perf::ScopedTimer _pt_1d(openswmm::perf::sec_1d_step);
        iters = (checkpoint_enabled_ || materialCheckpointNetwork())
                    ? router_.stepImpl(ctx_, dt_routing, ctx_.climate_state.evap_rate,
                                       non_conduit_fn, true)
                    : router_.step(ctx_, dt_routing, ctx_.climate_state.evap_rate, non_conduit_fn);
    }
    if (split_error)
        std::rethrow_exception(split_error);
    if (ctx_.options.routing_model == RoutingModel::FV &&
        ctx_.options.quality_solver == QualitySolverKind::LEGACY) {
        router_.acceptedQualityWater(ctx_, dt_routing, quality_.fvWater());
        // A street inlet moves water between its two nodes' lateral flows,
        // which the solver's fluxes do not show: without it neither node's
        // water closed and FV quality refused every model with inlets.
        if (quality_.fvWater().ready)
            inlet_.forEachStepExchange([this](int donor, int receiver, double v) {
                router_.addAcceptedQualityTransfer(ctx_, quality_.fvWater(),
                                                   static_cast<std::size_t>(donor),
                                                   static_cast<std::size_t>(receiver), v);
            });
    }
    lidnode::finishStep(ctx_);
    tracePhase(SWMM_PHASE_NETWORK_ROUTED, ctx_.current_time, dt_routing);
    // Legacy counts a step as non-converging from the ACTUAL final Picard flag,
    // not merely from "used all MaxTrials" — a step converging on the last
    // allowed iteration is converged (dynwave.c:245). Using the real flag here
    // matches legacy's "% of Steps Not Converging".
    ctx_.routing_stats.update_iterations(iters, router_.lastStepConverged());

    // A3 parity tracing (env-gated, zero cost when SWMM_TRACE_RSTEP unset):
    // one CSV row per routing step, format-matched to the legacy trace at the
    // end of routing_execute (routing.c) for first-divergence hunting.
    {
        static FILE* trace_file = nullptr;
        static bool trace_init = false;
        if (!trace_init) {
            trace_init = true;
            const char* p = openswmm::io::trace_env("SWMM_TRACE_RSTEP");
            if (p && *p) {
                trace_file = openswmm::io::fopen_write(p, "w");
                if (trace_file)
                    std::fprintf(trace_file,
                                 "step,new_ms,dt_ms,iters,qsum,ysum,lsum,rosum,qhash,yhash\n");
            }
        }
        if (trace_file) {
            static long trace_sn = 0;
            // Order-fixed serial sums (link/node index order, matching the
            // legacy trace) — hex-exact fingerprints of the hydraulic state.
            // FNV-1a 64-bit hashes over the raw bit patterns of link flow &
            // node depth (element order) — exact first-divergence detector
            // (the %a sums absorb small-magnitude element diffs).
            double q_sum = 0.0, y_sum = 0.0, l_sum = 0.0, ro_sum = 0.0;
            unsigned long long q_hash = 14695981039346656037ULL;
            unsigned long long y_hash = 14695981039346656037ULL;
            unsigned long long bits = 0;
            for (int tj = 0; tj < ctx_.n_links(); ++tj) {
                q_sum += ctx_.links.flow[static_cast<std::size_t>(tj)];
                std::memcpy(&bits, &ctx_.links.flow[static_cast<std::size_t>(tj)], sizeof bits);
                q_hash = (q_hash ^ bits) * 1099511628211ULL;
            }
            for (int tj = 0; tj < ctx_.n_nodes(); ++tj) {
                y_sum += ctx_.nodes.depth[static_cast<std::size_t>(tj)];
                std::memcpy(&bits, &ctx_.nodes.depth[static_cast<std::size_t>(tj)], sizeof bits);
                y_hash = (y_hash ^ bits) * 1099511628211ULL;
            }
            for (int tj = 0; tj < ctx_.n_nodes(); ++tj)
                l_sum += ctx_.nodes.lat_flow[static_cast<std::size_t>(tj)];
            for (int tj = 0; tj < ctx_.n_subcatches(); ++tj)
                ro_sum += ctx_.subcatches.runoff[static_cast<std::size_t>(tj)];
            std::fprintf(trace_file, "%ld,%.6f,%.6f,%d,%a,%a,%a,%a,%016llx,%016llx\n", ++trace_sn,
                         ctx_.elapsed_ms + 1000.0 * dt_routing, 1000.0 * dt_routing, iters, q_sum,
                         y_sum, l_sum, ro_sum, q_hash, y_hash);
            g_trace_rstep_sn = trace_sn; // step-gate for DynamicWave link trace

            // Optional per-element dump at one step (SWMM_TRACE_DUMP_STEP=N),
            // format-matched to the legacy dump for element-level pinpointing.
            {
                static long dump_step = -1;
                static bool dump_init = false;
                if (!dump_init) {
                    dump_init = true;
                    const char* d = std::getenv("SWMM_TRACE_DUMP_STEP");
                    if (d && *d)
                        dump_step = std::atol(d);
                }
                if (trace_sn == dump_step) {
                    char fname[512];
                    std::snprintf(fname, sizeof(fname), "%s.dump%ld",
                                  openswmm::io::trace_env("SWMM_TRACE_RSTEP"), dump_step);
                    if (FILE* df = openswmm::io::fopen_write(fname, "w")) {
                        for (int tj = 0; tj < ctx_.n_links(); ++tj) {
                            auto utj = static_cast<std::size_t>(tj);
                            std::fprintf(df, "L,%d,%a,%a\n", tj, ctx_.links.flow[utj],
                                         ctx_.links.dqdh[utj]);
                        }
                        for (int tj = 0; tj < ctx_.n_nodes(); ++tj) {
                            auto utj = static_cast<std::size_t>(tj);
                            std::fprintf(df, "N,%d,%a,%a,%a,%a,%a\n", tj, ctx_.nodes.depth[utj],
                                         ctx_.nodes.inflow[utj], ctx_.nodes.outflow[utj],
                                         ctx_.nodes.lat_flow[utj], ctx_.nodes.old_lat_flow[utj]);
                        }
                        for (int tj = 0; tj < ctx_.n_subcatches(); ++tj) {
                            auto utj = static_cast<std::size_t>(tj);
                            std::fprintf(df, "S,%d,%a,%a,%a,%a\n", tj, ctx_.subcatches.runoff[utj],
                                         ctx_.subcatches.rainfall[utj],
                                         ctx_.subcatches.infil_loss[utj],
                                         ctx_.subcatches.old_runoff[utj]);
                        }
                        std::fclose(df);
                    }
                }
            }
        }
    }

#ifdef OPENSWMM_HAS_2D
    // B3+. Post-routing: compute 2D↔1D coupling exchange, update rainfall,
    //      advance the 2D solver, transfer outfall discharges to 2D cells.
    surface_router_.advancePostRouting(ctx_, dt_routing, ctx_.current_time, true);
    if (split_ && split_->role == SWMM_SPLIT_NETWORK) {
        if (split_->source_returns) {
            // removeSystemOutflows later books the authoritative return and may
            // rewrite outfall inflow on reversal. Retain its pre-booking view
            // for the native surface exchange; do not reconstruct the transfer.
            split_->accepted_inflow = ctx_.nodes.inflow;
            split_->accepted_outflow = ctx_.nodes.outflow;
        } else
            splitExchange(SWMM_SPLIT_ADVANCE, dt_routing);
    }
    if (surface_router_.isActive())
        tracePhase(SWMM_PHASE_INTEGRATED_ADVANCED, ctx_.current_time, dt_routing);

    // B3++. Advance 1D spectral ROM for uncertainty propagation (deviation
    //       form: members carry only their deviation from the deterministic
    //       run, so no reseeding is ever needed and spread is never
    //       collapsed).
    if (rom1d_ && rom1d_->is_ready()) {
        const int n_active = static_cast<int>(rom1d_active_map_.size());

        // Deterministic head reference h_det (quantile anchor).
        for (int ai = 0; ai < n_active; ++ai) {
            const auto uai = static_cast<std::size_t>(ai);
            const auto ui  = static_cast<std::size_t>(rom1d_active_map_[uai]);
            rom1d_h_buf_[uai] = ctx_.nodes.head[ui];
        }

        // SP1/H19: gage-level soft rainfall. Per active node, the extra inflow
        // per unit member coefficient: the runoff of each contributing
        // subcatchment times its gage's relative spread (x the SR-6
        // rain->runoff elasticity), split by coefficient family into plane A
        // (NORMAL/LOGNORMAL) and plane B (UNIFORM). The full-order additive
        // channel carries it (stepRom1dAdditiveChannel); the ROM only supplies
        // the member coefficients, drawn from one shared rank u_i (COHERENCE FULL).
        if (soft_rain_1d_active_ && rom1d_add_qa_.size() == static_cast<std::size_t>(n_active)) {
            const auto& sr = ctx_.soft_rain;
            auto relSpread1D = [&](int g) -> double {
                const auto ug = static_cast<std::size_t>(g);
                const double sval = (sr.spread_ts[ug] >= 0)
                    ? table_tseries_lookup_cursor(ctx_.tables[sr.spread_ts[ug]],
                                                  ctx_.current_date)
                    : sr.spread_const[ug];
                if (sval <= 0.0) return 0.0;
                switch (sr.spread_kind[ug]) {
                    case uncertainty::SoftSpreadKind::CV:
                        return sval;                       // already relative
                    case uncertainty::SoftSpreadKind::SD:
                    case uncertainty::SoftSpreadKind::HALFRANGE: {
                        // Gage rainfall is in project rain units, the same
                        // units the spread is entered in, so the ratio is
                        // dimensionless with no conversion.
                        const double rain = std::abs(ctx_.gages.rainfall[ug]);
                        return (rain > 1.0e-12) ? sval / rain : 0.0;
                    }
                }
                return 0.0;
            };
            // SR-6: scale each contribution's relative spread by its
            // subcatchment's rain->runoff elasticity (1.0 when the probe is
            // off or not yet seeded), so the band carries the runoff response
            // to rain, not the rain itself. See RunoffElasticity.hpp.
            const std::vector<double>& elas = rom1d_runoff_probe_.elasticity();
            const bool use_elas = rom1d_runoff_elasticity_enabled_ && rom1d_runoff_probe_.seeded();
            for (int ai = 0; ai < n_active; ++ai) {
                const auto uai = static_cast<std::size_t>(ai);
                double qa = 0.0, qb = 0.0;
                for (int k = rom1d_soft_off_[uai]; k < rom1d_soft_off_[uai + 1]; ++k) {
                    const auto uk = static_cast<std::size_t>(k);
                    const int sidx = rom1d_soft_sub_[uk];
                    const double e = (use_elas && sidx >= 0 &&
                                      static_cast<std::size_t>(sidx) < elas.size())
                                     ? elas[static_cast<std::size_t>(sidx)] : 1.0;
                    const double rel = relSpread1D(rom1d_soft_gage_[uk]) * e;
                    const double runoff = (sidx >= 0) ? ctx_.subcatches.runoff[static_cast<std::size_t>(sidx)] : 0.0;
                    (rom1d_soft_is_b_[uk] ? qb : qa) += runoff * rel;
                }
                rom1d_add_qa_[uai] = qa;
                rom1d_add_qb_[uai] = qb;
            }
            // SP3: correlated coherence (single family by construction; mixed
            // was refused at init). The spatial field is built once; the
            // additive channel multiplies the source by it pointwise.
            if (rom1d_soft_corr_len_ > 0.0 && !rom1d_soft_field_built_) buildRom1DSoftField();
        }

        // Flow-response edges (slopes, relay, pinned set) for the planes.
        const bool flow_src = rom1d_flow_source_ && computeRom1dFlowSource();
        // L-9: stores, store-augmented edge lists, the Manning plane (before the rain planes),
        // then the H19 rain planes on the same system.
        rom1d_l9_ready_ = false;
        rom1d_man_on_ = false;
        rom1d_rain_pinned_.clear();
        if (flow_src) stepRom1dManningPlane(dt_routing);
        stepRom1dAdditiveChannel(dt_routing);
        // The 1D ROM holds no modal state: advance() only keeps h_det.
        rom1d_->advance(rom1d_h_buf_.data());
        // computeQuantiles() is called only at report boundaries (postOutputSnapshot)
    }
#endif

    // B3a. Inlet capture (street inlet HEC-22 calculations) runs at the END of
    //      assembleLateralInflows — i.e. BEFORE routing, like legacy
    //      inlet_findCapturedFlows at routing.c:244. Computing it here would
    //      write a sink into lat_flow that the next step's assembly overwrites
    //      before the router ever sees it (plan G6).

    // B3b. Culvert inlet control is applied where legacy applies it: inside
    //      the dynamic-wave momentum solve, once per iteration
    //      (dwflow.c:328 culvert_getInflow -> DWSolver::applyFlowLimits),
    //      and by the FV solver as a cap on its upstream-face flux. Legacy
    //      never limits a kinematic-wave culvert, and a second application
    //      after the solve rewrote the converged flow (routing-culvert-codes).

    // B4. Non-conduit link flows are now computed inside the DW Picard loop
    //     via the non_conduit_fn callback passed to router_.step().

    // B4a. Outfall results for the routing interface file are written at
    //      reporting cadence in postOutputSnapshot() — matching legacy
    //      output_saveResults() → iface_saveOutletResults() — not here.

    // B4b. Gap #55: inlet quality mass transfer (bypass↔capture based on net flow).
    //      IGNORE_QUALITY skips inlet quality adjustment + quality routing
    //      (legacy routing.c:252 `Nobjects[POLLUT] > 0 && !IgnoreQuality`).
    if (ctx_.n_pollutants() > 0 && !ctx_.options.ignore_quality) {
        inlet_.adjustQualInflows(ctx_, dt_routing);
    }

    // B5. Water quality routing (P8-G13: fill stub bodies).
    //     QUALITY_SOLVER EULERIAN_ARD (master plan D-UT6, phase E1): the
    //     external-load assembly is shared with the legacy path; the CSTR
    //     transport stages are replaced by the ARD engine on the FV cell
    //     mesh. Lazy first-step init because the transport mesh needs
    //     Router::init's mod_length/rough_factor. Init failure falls back
    //     to LEGACY with a warning — never a silent no-quality run.
    //
    //     R4: a reactions component keeps the stage alive with zero
    //     pollutants — an MSX-only model has species to react but no
    //     [POLLUTANTS] row to gate on. Bypasses that DO skip it
    //     (EULERIAN_ARD, IGNORE_QUALITY) warn at open rather than running
    //     silently; see transport::warnIfLegacyBindingBypassed.
    //     H1: HEAT_TRANSPORT joins the same list for the same reason — a
    //     temperature-only deck has no [POLLUTANTS] row to gate on, and
    //     without this the quality stage never runs, so heat_state is never
    //     sized and routeLegacyHeat never fires.
    if ((ctx_.n_pollutants() > 0 || transport::legacyReactionsActive(ctx_) ||
         ctx_.options.water_age || ctx_.options.heat_transport) &&
        !ctx_.options.ignore_quality) {
        if (ctx_.options.quality_solver == QualitySolverKind::EULERIAN_ARD) {
            if (!ard_init_attempted_) {
                ard_init_attempted_ = true;
                const bool ok = ard_.init(ctx_);
                for (const auto& w : ard_.warnings())
                    ctx_.warnings.push_back(w);
                if (!ok)
                    ctx_.warnings.push_back(
                        std::string("QUALITY_SOLVER EULERIAN_ARD: transport mesh "
                                    "unavailable — falling back to LEGACY quality "
                                    "routing.") +
                        (ctx_.ard_config.any_dispersion()
                             ? " The transport.ard dispersion configuration "
                               "does not apply under the LEGACY engine."
                             : ""));
            }
            if (ard_.initialized()) {
                quality_.assembleExternalLoads(ctx_, dt_routing);
                ard_.step(ctx_, dt_routing);
                // E5b treatment interop: the legacy evaluator runs on the
                // PUBLISHED node concentrations (same expressions, same
                // process variables, books its own reacted losses); the
                // engine then absorbs the treated concentrations back into
                // its node stores. Ordering note (documented decision):
                // under ARD treatment applies AFTER the reaction stage at
                // end of step, where legacy applies it before decay.
                if (ctx_.treatment.hasAny()) {
                    quality_.applyTreatment(ctx_, dt_routing,
                                            /*full_inflow=*/false);
                    ard_.absorbTreatedNodeConc(ctx_);
                }
            } else {
                quality_.execute(ctx_, dt_routing);
            }
        } else if (ctx_.options.quality_solver == QualitySolverKind::LAGRANGIAN) {
            // X2: LTD segment transport. External loads come from the SAME
            // shared loader seam both other engines consume (the ARD
            // precedent one branch up); the solver drains them as rate×dt /
            // volume inside its topological mixing pass. Treatment and the
            // reactions component do not run here yet — warned at open.
            quality_.assembleExternalLoads(ctx_, dt_routing);
            lard_.step(ctx_, dt_routing);
            // P2.3: treatment applies INSIDE the solver's MIX (per node,
            // this substep's own inflow figures, before RELEASE draws the
            // treated state) — quality::applyNodeTreatment, the seam shared
            // with the LEGACY pass. The handoff's end-of-step call here was
            // a no-op twice over (cin read the LEGACY accumulators, and a
            // junction's ~zero stored volume gave the late write no weight
            // in the next mix) and its own gate caught it on first run.
        } else {
#ifdef OPENSWMM_HAS_2D
            if (live_passive_exchange_)
                live_passive_exchange_->receive(ctx_, quality_, dt_routing);
            else if (split_ && split_->material_issuer)
                split_->material_issuer->receive(quality_, dt_routing);
            else
#endif
                quality_.execute(ctx_, dt_routing);
        }
    }
#ifdef OPENSWMM_HAS_2D
    // The outfalls' discharge water reached the mesh before this quality step; its species follow
    // at the concentrations updateRoutingMassBalance books the same outflow with.
    surface_router_.applyOutfallQuality(ctx_);
    // The junction spills the 1D removed this step were credited to the mesh in their batch at the
    // published concentrations; their cells take the difference from what the 1D booked for them.
    // Under FV routing the leaking conduits' seepage species reach the aquifer at the mixed
    // concentrations the FV transport books them at, and so do the species of a node's net
    // coupling outflow (spills and bed recharge) its cells and aquifer were credited with.
    surface_router_.applySpillQuality(ctx_, dt_routing);
    surface_router_.applyFvOutflowQuality(ctx_, dt_routing);
    surface_router_.applyLinkSeepageQuality(ctx_, quality_.fvTransportAccepted());
#endif
}

// ============================================================================
// updateStatistics() — update node and link statistics after routing
// ============================================================================

/**
 * @brief Refresh reporting cross-section parameters when the link count or generation changes.
 *
 * Reuses the existing cache when both its size and generation match. Otherwise resizes to the
 * current link count, gathers each link's section parameters using the current transect tables, and
 * records the generation. This helper has no timestep argument and does not update statistics.
 * Allocation failures are not caught inside this noexcept function.
 */
void SWMMEngine::ensureXspCache() noexcept {
    const auto n = static_cast<std::size_t>(ctx_.n_links());
    if (xsp_cache_.size() == n && xsp_cache_gen_ == ctx_.xsect_generation)
        return;
    xsp_cache_.resize(n);
    for (std::size_t uj = 0; uj < n; ++uj)
        xsp_cache_[uj] =
            link::buildXSectParams(ctx_.links, uj, &ctx_.transect_tables, &ctx_.cheb_sections);
    xsp_cache_gen_ = ctx_.xsect_generation;
}

// Team size for a pass over n objects in which each iteration writes only its
// own object's rows: the THREADS option (0 = every available thread), once n
// is large enough to repay starting the team. Order-dependent sums stay in
// serial loops of their own, so the result does not depend on the count.
static int perObjectThreads(const SimulationContext& ctx, int n) noexcept {
    return threadinfo::perObjectThreads(ctx.options.num_threads, n);
}

bool SWMMEngine::openCrownOverflowIsLoss(int node) const noexcept {
    const auto un = static_cast<std::size_t>(node);
    return router_.openCrownJunction(node) &&
           !(ctx_.nodeMayPond(un) && ctx_.nodes.ponded_area[un] > 0.0);
}

void SWMMEngine::accumulateNodeRoutingTotals(double half_step) noexcept {
    // legacy massbal_updateRoutingTotals (massbal.c:581-595). An outfall, or a
    // non-storage node with no links, passes its inflow straight out.
    const int n_nodes = ctx_.n_nodes();
    [[maybe_unused]] const int threads = perObjectThreads(ctx_, n_nodes);
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
    for (int j = 0; j < n_nodes; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const double qin = ctx_.nodes.inflow[uj];
        ctx_.nodes.stat_total_inflow_vol[uj] += qin * half_step;
        if (ctx_.nodes.type[uj] == NodeType::OUTFALL ||
            (ctx_.nodes.degree[uj] == 0 && ctx_.nodes.type[uj] != NodeType::STORAGE)) {
            ctx_.nodes.stat_total_outflow_vol[uj] += qin * half_step;
        } else {
            ctx_.nodes.stat_total_outflow_vol[uj] += ctx_.nodes.outflow[uj] * half_step;
            // Same rule as the routing ledger (updateRoutingMassBalance).
            if (router_.fvNative() ? !router_.fvNodeKeepsOverflow(j)
                                   : ctx_.nodes.volume[uj] <= ctx_.nodes.full_volume[uj] ||
                                         openCrownOverflowIsLoss(j))
                ctx_.nodes.stat_total_outflow_vol[uj] += ctx_.nodes.overflow[uj] * half_step;
        }
    }
}

/**
 * @brief Update node and link statistics after routing.
 *
 * @details Updates max depth, max overflow, flooding duration/volume for
 *          nodes, and max flow, max velocity, max filling, surcharge
 *          duration, and volume conveyed for links.
 *
 */
void SWMMEngine::updateStatistics(double dt_routing) noexcept {
    const int np = ctx_.n_pollutants();
    // legacy stats_updateFlowStats(routingStep, getDateTime(NewRoutingTime)):
    // routing_execute has already advanced the clock, so a maximum is stamped
    // with the END of the step (+1 ms, getDateTime). This runs before
    // TimestepController::advance, where current_date is still the start.
    const double stat_date = datetime::addSeconds(
        ctx_.options.start_date, (ctx_.elapsed_ms + 1000.0 * dt_routing + 1.0) / 1000.0);
    // ...and only once the reporting period has begun (stats.c:445).
    if (stat_date < ctx_.options.report_start)
        return;
    ++ctx_.routing_stats.report_steps;
    ctx_.routing_stats.report_time += dt_routing;
    double sys_outfall_flow = 0.0; // legacy SysOutfallFlow

    // B6. Update statistics (P8-G11). Each node updates only its own rows;
    // the system outfall flow is summed afterwards, in node order.
    const int n_nodes = ctx_.n_nodes();
    [[maybe_unused]] const int threads = perObjectThreads(ctx_, n_nodes);
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
    for (int j = 0; j < n_nodes; ++j) {
        auto uj = static_cast<std::size_t>(j);
        // Depth statistics
        double cur_depth = ctx_.nodes.depth[uj];
        ctx_.nodes.stat_sum_depth[uj] += cur_depth;
        // Legacy tracks the first maximum capped volume independently of depth:
        // a storage unit can stay full while its surcharge depth keeps rising.
        if (ctx_.nodes.type[uj] == NodeType::STORAGE) {
            const double volume = ctx_.nodes.volume[uj];
            ctx_.nodes.stat_sum_volume[uj] += volume;
            const double capped = std::min(volume, ctx_.nodes.full_volume[uj]);
            if (capped > ctx_.nodes.stat_storage_max_volume[uj]) {
                ctx_.nodes.stat_storage_max_volume[uj] = capped;
                ctx_.nodes.stat_storage_max_volume_date[uj] = stat_date;
            }
        }
        if (cur_depth > ctx_.nodes.stat_max_depth[uj]) {
            ctx_.nodes.stat_max_depth[uj] = cur_depth;
            ctx_.nodes.stat_max_depth_date[uj] = stat_date;
        }
        if (ctx_.nodes.overflow[uj] > ctx_.nodes.stat_max_overflow[uj]) {
            ctx_.nodes.stat_max_overflow[uj] = ctx_.nodes.overflow[uj];
            ctx_.nodes.stat_max_overflow_date[uj] = stat_date;
        }
        // Flooding and surcharge, legacy stats_updateNodeStats: a node other
        // than an outfall floods while above its full volume or overflowing;
        // under dynamic wave it is surcharged while its water level reaches
        // the crown of its highest conduit (a storage unit only if it has a
        // surcharge depth).
        if (ctx_.nodes.type[uj] != NodeType::OUTFALL) {
            // Issue #272: a junction an open channel joins holds water above the channel's crown
            // as volume; it is ponded only above its full depth (legacy stats.c).
            const bool ponded = router_.openCrownJunction(j)
                                    ? ctx_.nodeMayPond(uj) && ctx_.nodes.ponded_area[uj] > 0.0 &&
                                          cur_depth > ctx_.nodes.full_depth[uj]
                                    : ctx_.nodes.volume[uj] > ctx_.nodes.full_volume[uj];
            if (ponded || ctx_.nodes.overflow[uj] > 0.0) {
                ctx_.nodes.stat_time_flooded[uj] += dt_routing;
                ctx_.nodes.stat_vol_flooded[uj] += ctx_.nodes.overflow[uj] * dt_routing;
            }
            if (ctx_.options.routing_model == RoutingModel::DYNWAVE &&
                (ctx_.nodes.type[uj] != NodeType::STORAGE || ctx_.nodes.sur_depth[uj] > 0.0) &&
                cur_depth + ctx_.nodes.invert_elev[uj] + constants::FUDGE >=
                    ctx_.nodes.crown_elev[uj]) {
                ctx_.nodes.stat_time_surcharged[uj] += dt_routing;
            }
        }

        // Node inflow statistics (matching legacy stats_updateNodeStats)
        double lat = ctx_.nodes.lat_flow[uj];
        double total_inflow = ctx_.nodes.inflow[uj];
        // Signed, as legacy stats.c keeps them: a street inlet's transfer shows
        // as a NEGATIVE lateral at its bypass node, and the Node Inflow Summary
        // reports it that way (the peak is the largest magnitude, sign kept).
        if (std::fabs(lat) > std::fabs(ctx_.nodes.stat_max_lat_inflow[uj]))
            ctx_.nodes.stat_max_lat_inflow[uj] = lat;
        if (total_inflow > ctx_.nodes.stat_max_total_inflow[uj]) {
            ctx_.nodes.stat_max_total_inflow[uj] = total_inflow;
            ctx_.nodes.stat_max_inflow_date[uj] = stat_date;
        }
        double lateral_pair = ctx_.nodes.old_lat_flow[uj] + lat;
#ifdef OPENSWMM_HAS_2D
        if (hasSourceDelivery())
            lateral_pair += sourceDeliveryRate(int(uj)) - sourceDeliveryRate(int(uj), true);
#endif
        ctx_.nodes.stat_lat_inflow_vol[uj] += lateral_pair * 0.5 * dt_routing;
        // PARITY stats.c:588 stats_updateStorageStats — a storage unit's peak
        // RELEASE, which is what its outlet structures actually passed. Not
        // interchangeable with peak inflow: attenuating the two is the point.
        if (ctx_.nodes.type[uj] == NodeType::STORAGE &&
            ctx_.nodes.outflow[uj] > ctx_.nodes.stat_storage_max_outflow[uj])
            ctx_.nodes.stat_storage_max_outflow[uj] = ctx_.nodes.outflow[uj];

        // Outfall statistics
        if (ctx_.nodes.type[uj] == NodeType::OUTFALL) {
            double qi = ctx_.nodes.inflow[uj];
            if (qi >= 0.001) { // legacy MIN_RUNOFF_FLOW, stats.c
                ctx_.nodes.stat_outfall_avg_flow[uj] += qi;
                if (qi > ctx_.nodes.stat_outfall_max_flow[uj])
                    ctx_.nodes.stat_outfall_max_flow[uj] = qi;
                ctx_.nodes.stat_outfall_periods[uj]++;
            }
            // Outfall pollutant loads: load += inflow * conc * dt
            if (np > 0) {
                auto base = uj * static_cast<std::size_t>(np);
                for (int p = 0; p < np; ++p) {
                    auto idx = base + static_cast<std::size_t>(p);
                    if (idx < ctx_.nodes.stat_total_load.size() && idx < ctx_.nodes.conc.size()) {
                        ctx_.nodes.stat_total_load[idx] += qi * ctx_.nodes.conc[idx] * dt_routing;
                    }
                }
            }
        }
    }
    for (int j = 0; j < n_nodes; ++j)
        if (ctx_.nodes.type[static_cast<std::size_t>(j)] == NodeType::OUTFALL)
            sys_outfall_flow += ctx_.nodes.inflow[static_cast<std::size_t>(j)];
    ctx_.routing_stats.max_outfall_flow =
        std::max(ctx_.routing_stats.max_outfall_flow, sys_outfall_flow);
    ensureXspCache();
    double step_slot_vol = 0.0, step_stored_vol = 0.0; // slot program R0
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        double q = std::fabs(ctx_.links.flow[uj]);
        if (q > ctx_.links.stat_max_flow[uj]) {
            ctx_.links.stat_max_flow[uj] = q;
            ctx_.links.stat_max_flow_date[uj] = stat_date;
        }

        // Volume conveyed
        ctx_.links.stat_vol_flow[uj] += q * dt_routing;

        // Velocity (matching legacy link_getVelocity in link.c)
        // Uses geometric area from cross-section shape at current depth,
        // guards on depth <= 0.01, and divides flow by barrels.
        double vel = 0.0;
        if (ctx_.links.type[uj] == LinkType::CONDUIT) {
            const int cr = ctx_.link_subtypes.conduit_row(j);
            const int nb =
                (cr >= 0) ? ctx_.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] : 1;
            vel = link::getVelocity(xsp_cache_[uj], q, ctx_.links.depth[uj], nb);
        }
        if (vel > ctx_.links.stat_max_veloc[uj])
            ctx_.links.stat_max_veloc[uj] = vel;

        // Filling ratio (depth / full depth)
        double y_full = ctx_.links.xsect_y_full[uj];
        double d = ctx_.links.depth[uj];
        double filling = (y_full > 0.0) ? d / y_full : 0.0;
        if (filling > ctx_.links.stat_max_filling[uj])
            ctx_.links.stat_max_filling[uj] = filling;

        // Slot-storage share accumulation (FV slot program R0). The run
        // share is ∫slot dt / ∫stored dt — a ratio of integrals, never an
        // average of ratios. All terms are 0 under the dynamic-wave router.
        {
            const double v = ctx_.links.volume[uj];
            const double sv = ctx_.links.slot_volume[uj];
            ctx_.links.stat_vol_dt[uj] += v * dt_routing;
            step_stored_vol += v;
            if (sv > 0.0) {
                ctx_.links.stat_slot_vol_dt[uj] += sv * dt_routing;
                step_slot_vol += sv;
                const double share = (v > 0.0) ? sv / v : 0.0;
                if (share > ctx_.links.stat_peak_slot_share[uj])
                    ctx_.links.stat_peak_slot_share[uj] = share;
                if (share > 0.01)
                    ctx_.links.stat_time_slot_above[uj] += dt_routing;
            }
        }

        // Conduit statistics, legacy stats_updateLinkStats (true conduits):
        // time in each flow class; time at or above full normal flow
        // (q >= qFull * barrels); full state is exclusive there — ALL_FULL
        // counts as surcharged and full at both ends, UP_FULL / DN_FULL at one
        // end. Capacity limited (dynwave checkCapacity): upstream end full and
        // HGL drop > |slope| * the UNLENGTHENED length.
        if (ctx_.links.type[uj] == LinkType::CONDUIT &&
            ctx_.links.xsect_shape[uj] != XsectShape::DUMMY) {
            int n1 = ctx_.links.node1[uj];
            int n2 = ctx_.links.node2[uj];
            const int cr = ctx_.link_subtypes.conduit_row(j);
            const auto& CD = ctx_.link_subtypes.conduits;

            int fc = static_cast<int>(ctx_.links.flow_class[uj]);
            if (fc >= 0 && fc < LinkData::N_FLOW_CLASSES) {
                auto fc_idx = uj * LinkData::N_FLOW_CLASSES + static_cast<std::size_t>(fc);
                if (fc_idx < ctx_.links.stat_flow_class.size())
                    ctx_.links.stat_flow_class[fc_idx] += dt_routing;
            }
            if (cr >= 0) {
                const auto ucr = static_cast<std::size_t>(cr);
                if (q >= CD.q_full[ucr] * static_cast<double>(CD.barrels[ucr]))
                    ctx_.links.stat_time_full_both[uj] += dt_routing;
            }

            int8_t fs = (cr >= 0) ? CD.full_state[static_cast<std::size_t>(cr)] : int8_t{0};
            const bool up_full = (fs & 1) != 0;
            const bool dn_full = (fs & 2) != 0;
            if (up_full && dn_full) {
                ctx_.links.stat_time_surcharged[uj] += dt_routing;
                ctx_.links.stat_time_full_upstream[uj] += dt_routing;
                ctx_.links.stat_time_full_dnstream[uj] += dt_routing;
            } else if (up_full) {
                ctx_.links.stat_time_full_upstream[uj] += dt_routing;
            } else if (dn_full) {
                ctx_.links.stat_time_full_dnstream[uj] += dt_routing;
            }
            // Dynamic wave tests the midpoint area (bit 4, see DWSolver);
            // other routers the upstream end.
            const bool dw = ctx_.options.routing_model == RoutingModel::DYNWAVE;
            if (dw ? (fs & 4) != 0 : up_full) {
                bool cap_ltd = true;
                if ((dw || ctx_.options.routing_model == RoutingModel::FV) && n1 >= 0 && n2 >= 0) {
                    double h1h = ctx_.nodes.head[static_cast<std::size_t>(n1)];
                    double h2h = ctx_.nodes.head[static_cast<std::size_t>(n2)];
                    double len = (cr >= 0) ? CD.length[static_cast<std::size_t>(cr)] : 0.0;
                    double slp =
                        std::fabs((cr >= 0) ? CD.slope[static_cast<std::size_t>(cr)] : 0.0);
                    cap_ltd = (h1h - h2h) > slp * len;
                }
                if (cap_ltd)
                    ctx_.links.stat_time_capacity_limited[uj] += dt_routing;
            }
        }

        // Normal flow limited / inlet control counters (conduit-only side-table
        // fields; non-conduits had a false wide default -> skip).
        {
            const int crs = ctx_.link_subtypes.conduit_row(j);
            if (crs >= 0) {
                const auto ucrs = static_cast<std::size_t>(crs);
                auto& CDs = ctx_.link_subtypes.conduits;
                if (CDs.normal_flow_limited[ucrs]) {
                    ctx_.links.stat_norm_ltd[uj] += dt_routing;
                }
                if (CDs.inlet_control[ucrs]) {
                    ctx_.links.stat_inlet_ctrl[uj] += dt_routing;
                }
            }
        }

        // Pump utilization statistics
        if (ctx_.links.type[uj] == LinkType::PUMP) {
            constexpr double min_pump_flow = 0.001; // legacy MIN_RUNOFF_FLOW (CFS)
            const bool is_on = q > min_pump_flow;
            if (is_on && ctx_.links.old_flow[uj] < min_pump_flow) {
                ctx_.links.stat_pump_cycles[uj]++;
            }
            ctx_.links.stat_pump_was_on[uj] = is_on;
            if (is_on) {
                ctx_.links.stat_pump_on_time[uj] += dt_routing;
                ctx_.links.stat_pump_volume[uj] += q * dt_routing;
                ctx_.links.stat_pump_sum_flow[uj] += q;
                ctx_.links.stat_pump_periods[uj]++;
                if (ctx_.links.flow_class[uj] == FlowClass::DN_DRY)
                    ctx_.links.stat_pump_off_curve_low[uj] += dt_routing;
                if (ctx_.links.flow_class[uj] == FlowClass::UP_DRY)
                    ctx_.links.stat_pump_off_curve_high[uj] += dt_routing;

                // Pump energy (kWh), matching legacy link_getPower:
                //   power_kW = |dh| * |q| / 8.814 * KWperHP ; energy += power_kW * dt/3600
                // KWperHP = 0.7457 (conversion factor).
                const int pn1 = ctx_.links.node1[uj];
                const int pn2 = ctx_.links.node2[uj];
                if (pn1 >= 0 && pn2 >= 0) {
                    const auto un1 = static_cast<std::size_t>(pn1);
                    const auto un2 = static_cast<std::size_t>(pn2);
                    const double h1 = ctx_.nodes.invert_elev[un1] + ctx_.nodes.depth[un1];
                    const double h2 = ctx_.nodes.invert_elev[un2] + ctx_.nodes.depth[un2];
                    const double dh = std::fabs(h1 - h2);
                    constexpr double KWperHP = 0.7457;
                    const double power_kw = dh * q / 8.814 * KWperHP;
                    ctx_.links.stat_pump_energy[uj] += power_kw * dt_routing / 3600.0;
                }
            }
        }

        // Flow turn tracking (matching legacy stats_updateLinkStats flow turn logic)
        {
            double dq = ctx_.links.flow[uj] - ctx_.links.old_flow[uj];
            int old_sign = ctx_.links.stat_flow_turn_sign[uj];
            // Legacy SGN (macros.h) is +1 for a zero change, so a step with no
            // change still arms the next falling step as a turn. A 0 here
            // undercounted turns against legacy and EPA SWMM 5.2.4 (found
            // when the Link Flow Summary gained the index, #41).
            int new_sign = (dq < 0.0) ? -1 : 1;
            ctx_.links.stat_flow_turn_sign[uj] = new_sign;
            if (std::fabs(dq) > 0.001 && old_sign * new_sign < 0)
                ++ctx_.links.stat_flow_turns[uj];
        }

        // Link pollutant loads: load += flow * conc * dt with the flow's sign,
        // the net mass carried from node1 to node2. Reverse flow carries mass
        // back and counts against it; summing |flow| counted sloshing mass
        // once each way (#20, EPA SWMM #173; legacy qualrout.c).
        if (np > 0 && q > 0.0) {
            const double q_signed = ctx_.links.flow[uj];
            auto base = uj * static_cast<std::size_t>(np);
            for (int p = 0; p < np; ++p) {
                auto idx = base + static_cast<std::size_t>(p);
                if (idx < ctx_.links.stat_total_load.size() && idx < ctx_.links.conc.size()) {
                    ctx_.links.stat_total_load[idx] += q_signed * ctx_.links.conc[idx] * dt_routing;
                }
            }
        }
    }

    // System-level slot share (FV slot program R0): the peak instantaneous
    // share and the time above the 1 % budget need the per-step totals; the
    // run-level integrated share is recovered at report time by summing the
    // per-link integrals.
    if (step_slot_vol > 0.0) {
        const double sys_share = (step_stored_vol > 0.0) ? step_slot_vol / step_stored_vol : 0.0;
        if (sys_share > ctx_.routing_stats.slot_peak_share)
            ctx_.routing_stats.slot_peak_share = sys_share;
        if (sys_share > 0.01)
            ctx_.routing_stats.slot_time_above_s += dt_routing;
    }
    // OPENSWMM_FV_SLOT_TRACE=1 → one CSV row per routing step on stdout.
    static const bool slot_trace = []() {
        const char* e = std::getenv("OPENSWMM_FV_SLOT_TRACE");
        return e && *e && *e != '0';
    }();
    if (slot_trace && step_stored_vol > 0.0) {
        std::printf("SLOT_TRACE,%.6f,%.6g,%.6g,%.6g\n", ctx_.current_time, step_slot_vol,
                    step_stored_vol, step_slot_vol / step_stored_vol);
    }
}

// ============================================================================
// effectiveUserLatFlow — per-step forced lateral inflow at a node
// ============================================================================

// Effective runtime-forced lateral inflow at node uj for this step: the
// persistent runtime-API value (user_lat_flow, set via
// swmm_node_set_lateral_inflow) with any active ForcingData lateral-inflow
// forcing overlaid — OVERRIDE replaces it, ADD adds to it. The forcing is
// never written back into user_lat_flow: it is re-applied each step while
// its mode is active and vanishes when the mode clears, so a RESET forcing
// lasts exactly one step and a PERSIST+ADD forcing contributes a steady
// (non-compounding) rate. Issue #113.
/**
 * @brief Read the current user lateral flow with a transient forcing overlay.
 *
 * Does not write the overlay into user_lat_flow, so persistent ADD does not compound and clearing a
 * RESET mode reveals the original baseline.
 *
 * @param[in] ctx Borrowed node user flow and aligned forcing mode/value arrays.
 * @param[in] uj Existing node index; base user_lat_flow is unchecked.
 * @return Internal cfs: user value, OVERRIDE value or user+ADD value.
 */
//
// Units (SP4, 2026-10-05, carried onto the overlay in the 2026-10 rebase):
// swmm_forcing_node_lat_inflow() documents its value in PROJECT flow units
// (CFS/CMS, openswmm_forcing.h) and stores it unconverted, while
// user_lat_flow is internal cfs (its setter converts). The forced value is
// therefore converted here, once. For CFS projects UCF(FLOW) == 1 and this
// is bit-identical; before it, 0.02 CMS was consumed as 0.02 cfs.
static double effectiveUserLatFlow(const SimulationContext& ctx, std::size_t uj) noexcept {
    double q = ctx.nodes.user_lat_flow[uj];
    if (uj < ctx.forcing.node_lat_inflow_mode.size()) {
        const auto m = ctx.forcing.node_lat_inflow_mode[uj];
        if (m == ForcingMode::OVERRIDE || m == ForcingMode::ADD) {
            const double forced = ctx.forcing.node_lat_inflow_value[uj]
                                / ucf::UCF(ucf::FLOW, ctx.options);
            if (m == ForcingMode::OVERRIDE) q = forced;
            else                            q += forced;
        }
    }
    return q;
}

// ============================================================================
// updateRoutingMassBalance() — routing mass balance totals after routing
// ============================================================================

/**
 * @brief Update routing mass balance totals after routing.
 *
 * @details Accumulates flooding, outfall outflow, evaporation/seepage losses,
 *          link seepage losses, and wet weather inflow volumes for the
 *          routing mass balance.
 *
 */
void SWMMEngine::splitQualityReport(double dt, bool window_totals) noexcept {
    auto& mb = ctx_.mass_balance;
    constexpr std::size_t nk = SimulationContext::MassBalance::kQualReportTerms;
    const std::size_t n = mb.qual_routing_report.size();
    if (n == 0 || mb.qual_routing_report_ledger.size() != n)
        return;
    if (mb.qual_routing_report_rates.size() != n)
        mb.qual_routing_report_rates.assign(n, 0.0);
    const auto ledger = mb.qualReportLedger();
    const double half = dt / 2.0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::vector<double>& v = *ledger[i % nk];
        const std::size_t p = i / nk;
        const double now = p < v.size() ? v[p] : 0.0;
        const double delta = now - mb.qual_routing_report_ledger[i];
        mb.qual_routing_report_ledger[i] = now;
        if (window_totals) {
            mb.qual_routing_report[i] += delta;
            continue;
        }
        const double rate = (dt > 0.0) ? delta / dt : 0.0;
        mb.qual_routing_report[i] += mb.qual_routing_report_rates[i] * half + rate * half;
        mb.qual_routing_report_rates[i] = rate;
    }
}

void SWMMEngine::updateRoutingMassBalance(double dt_routing) noexcept {
    // B7. Mass balance update (P8-G12: routing totals)
    //     Accumulate ALL flow paths matching legacy massbal_updateRoutingTotals
    ctx_.mass_balance.step_flooding = 0.0;
    // legacy StepFlowTotals.outflow: the withdrawals (negative external
    // inflows, addExternalInflows) come first, the outfall / flooding terms
    // of removeOutflows follow in node order below.
    ctx_.mass_balance.step_outflow = ctx_.mass_balance.step_ext_withdrawal;
    double step_loss_rate = 0.0; // legacy StepFlowTotals.evapLoss + seepLoss
    double step_ww_rate = 0.0;   // legacy StepFlowTotals.wwInflow
    ctx_.mass_balance.routing_outflow += ctx_.mass_balance.step_ext_withdrawal * dt_routing;
    // Porous LID/aquifer receipts bypass the mobile lateral-flow queue. Book
    // their actual gross water once, in the same domain-transfer categories.
    for (std::size_t r = 0; r < ctx_.node_subtypes.storages.lid.size(); ++r) {
        const auto& st = ctx_.node_subtypes.storages;
        if (st.lid[r].bottom != LidNodeBottom::MeshAquifer || !st.lid_state[r].richards)
            continue;
        const auto& receipt = st.lid_state[r].richards_report;
        ctx_.mass_balance.step_ext_inflow += receipt.bottom_inflow / (.028316846592 * dt_routing);
        ctx_.mass_balance.routing_coupling_out += receipt.bottom_outflow / .028316846592;
        ctx_.mass_balance.step_outflow += receipt.bottom_outflow / (.028316846592 * dt_routing);
    }

    // Accumulate DWF, GW, RDII, and external inflow volumes from step accumulators
    // (step accumulators are set during Inflow::computeAll / RDIISolver::computeAll
    //  and stepRunoff Phase 2 for GW)
    ctx_.mass_balance.routing_dry_weather += ctx_.mass_balance.step_dw_inflow * dt_routing;
    ctx_.mass_balance.routing_gw_inflow += ctx_.mass_balance.step_gw_inflow * dt_routing;
    ctx_.mass_balance.routing_rdii += ctx_.mass_balance.step_rdii_inflow * dt_routing;
    ctx_.mass_balance.routing_external += ctx_.mass_balance.step_ext_inflow * dt_routing;
    // Issue #295: a conduit fill that a backwater brought in from an outfall and that the LID
    // node at the other end could not pay for is external inflow from that outfall, the account
    // outfall backflow uses below (massbal_addInflowFlow(EXTERNAL_INFLOW, -q)), not created
    // water and not a negative system outflow. Added after the step_ext_inflow consumption
    // above, like the backflow, so the per-step snapshot carries it once.
    ctx_.mass_balance.routing_external += ctx_.mass_balance.step_backwater_fill;
    ctx_.mass_balance.step_ext_inflow += ctx_.mass_balance.step_backwater_fill / dt_routing;
    ctx_.mass_balance.step_backwater_fill = 0.0;

    // Mass-balance accounting for the per-node system-outflow / flooding
    // categorisation (matching legacy node_getSystemOutflow + removeOutflows).
    //
    // Legacy logic (node.c:414-468):
    //   OUTFALL                                : outflow = inflow (when outflow==0),
    //                                            then overflow=0, newVolume=0
    //   non-DW + degree==0 + non-STORAGE       : outflow = inflow (terminal)
    //   else (interior, including DW degree==0): outflow = overflow only when
    //                                            newVolume <= fullVolume,
    //                                            isFlooded = TRUE
    //
    // Critical: under DYNWAVE, degree==0 non-STORAGE nodes are NOT terminal —
    // they fall into the "interior" branch and only contribute system flow
    // when overflow is positive AND newVolume <= fullVolume.
    // ==DYNWAVE audit: FV also gives every node a head and a volume, so
    // degree==0 non-STORAGE nodes are interior under FV exactly as under DW.
    const bool is_dw = (ctx_.options.routing_model == RoutingModel::DYNWAVE ||
                        ctx_.options.routing_model == RoutingModel::FV);
    const int np = ctx_.n_pollutants();

    perf::ProcessTimer t_nodes(perf::ProcessPhase::step_massbal_nodes);
    for (int j = 0; j < ctx_.n_nodes(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        const NodeType nt = ctx_.nodes.type[uj];
        double quality_outflow = 0.0;
        bool quality_flooding = false;

        if (nt == NodeType::OUTFALL) {
            // legacy removeOutflows + node_getSystemOutflow (routing.c:
            // 906-935, node.c:414-447), in that order:
            //   1. the outfall's inflow (before anything below rewrites it)
            //      accumulates as routed volume for a RouteTo subcatchment;
            //   2. system flow q: outflow == 0 -> q = inflow (a discharging
            //      outfall); else, inflow == 0 -> q = -outflow and
            //      Node.inflow = |q| (an outfall FEEDING the network — a
            //      FIXED/TIDAL/TIMESERIES stage above the HGL, or here a
            //      FREE outfall whose weir runs backwards); else NOTHING;
            //   3. q > 0 books outflow, q <= 0 books EXTERNAL inflow -q.
            // The earlier "backflow if outflow>0 && inflow<=0, else discharge"
            // booked an outfall carrying BOTH — the state a skipped
            // SKIP_STEADY_STATE step inherits from rule 2's inflow write —
            // as outflow: weir-overtopping's Spill added its 1186 cfs
            // reverse flow to OUTFALL_FLOWS on every skipped step.
            const double q_in = ctx_.nodes.inflow[uj];
            const double q_out = ctx_.nodes.outflow[uj];

            // Gap #28: routed volume for the next runoff step (legacy
            // Outfall[k].vRouted, from Node.inflow > 0).
            {
                const int ofr = ctx_.node_subtypes.outfall_row(static_cast<int>(uj));
                int sc = (ofr >= 0)
                             ? ctx_.node_subtypes.outfalls.route_to[static_cast<std::size_t>(ofr)]
                             : -1;
                if (sc >= 0 && sc < ctx_.n_subcatches() && !ownsSpatialSource(sc) && q_in > 0.0) {
                    auto usc = static_cast<std::size_t>(sc);
                    ctx_.subcatches.outfall_runon_vol[usc] += q_in * dt_routing;
                    // Its pollutant mass goes with it (legacy removeOutflows:
                    // Outfall[k].wRouted[p] += Node.newQual[p] * v).
                    auto& wq = ctx_.subcatches.outfall_runon_qual;
                    for (int p = 0; p < np; ++p) {
                        const auto k = usc * np + static_cast<std::size_t>(p);
                        const auto c = uj * np + static_cast<std::size_t>(p);
                        if (k < wq.size() && c < ctx_.nodes.conc.size())
                            wq[k] += q_in * dt_routing * ctx_.nodes.conc[c];
                    }
                    // A4: water returning from an outfall carries that
                    // node's age. Without it the run-on age is divided by a
                    // rate this volume contributed to but its age did not.
                    auto& wo = ctx_.water_age_state.subcatch_outfall_age_vol;
                    if (ctx_.options.water_age && usc < wo.size() &&
                        uj < ctx_.water_age_state.node_age.size())
                        wo[usc] += q_in * dt_routing * ctx_.water_age_state.node_age[uj];
                    // H5a: and that node's temperature, at the same seam.
                    auto& ho = ctx_.heat_state.subcatch_outfall_temp_vol;
                    if (ctx_.options.heat_transport && usc < ho.size() &&
                        uj < ctx_.heat_state.node_temp.size())
                        ho[usc] += q_in * dt_routing * ctx_.heat_state.node_temp[uj];
                }
            }

            double q_sys = 0.0;
            if (uj < ctx_.surface_outfall_link_limit.size() &&
                std::isfinite(ctx_.surface_outfall_link_limit[uj])) {
                // Surface outfalls have one accepted, signed transfer. FV
                // can reverse within a routing step; DW can have incident
                // links flowing in both directions. Book the same NET as
                // OutfallExchange, including that simultaneous-flow case.
                q_sys = q_in - q_out;
                if (q_sys < 0.0)
                    ctx_.nodes.inflow[uj] = -q_sys;
            } else if (ctx_.options.routing_model == RoutingModel::FV) {
                // FV integrates each direction separately. A boundary can
                // reverse within a routing window, so both receipts can be
                // positive. Preserve the gross discharge for quality/heat
                // export and also book the accepted incoming water.
                if (q_in > 0.0 && q_out > 0.0) {
                    ctx_.mass_balance.routing_external += q_out * dt_routing;
                    ctx_.mass_balance.step_ext_inflow += q_out;
                    ctx_.outfall_exports.reverse_m3[uj] +=
                        q_out * dt_routing * ucf::FT3_TO_M3_EXACT;
                }
                if (q_out > 0.0 && q_in <= 0.0) {
                    q_sys = -q_out;
                    ctx_.nodes.inflow[uj] = q_out;
                } else {
                    q_sys = q_in;
                }
            } else if (q_out == 0.0) {
                q_sys = q_in;
            } else if (q_in == 0.0) {
                q_sys = -q_out;
                // Legacy node_getSystemOutflow (node.c:441-444): a backflowing
                // outfall reports its discharge magnitude as node inflow.
                ctx_.nodes.inflow[uj] = std::fabs(q_sys);
            }
            // Issue #304 (S6-17): the conduit storage a stage boundary added at this
            // outfall this step came in through it, and what the stage took went out
            // through it. Fold it into the system discharge the ledger books (dynamic
            // wave only); the reported node inflow above is left as it is.
            if (ctx_.options.routing_model == RoutingModel::DYNWAVE &&
                uj < ctx_.mass_balance.step_stage_storage.size()) {
                q_sys -= ctx_.mass_balance.step_stage_storage[uj] / dt_routing;
                ctx_.mass_balance.step_stage_storage[uj] = 0.0;
            }
            if (q_sys > 0.0) {
                // Publish the SAME committed discharge as continuity, before
                // report-window filtering. This is accounting only: no source
                // or hydraulic state is changed by an external consumer.
                auto& exports = ctx_.outfall_exports;
                const double volume = q_sys * dt_routing * ucf::FT3_TO_M3_EXACT;
                exports.water_m3[uj] += volume;
                if (ctx_.options.heat_transport && uj < ctx_.heat_state.node_temp.size())
                    exports.heat_j[uj] += volume * ctx_.heat_state.node_temp[uj] *
                                          ctx_.options.water_density *
                                          ctx_.options.water_specific_heat;
                for (int p = 0; p < np; ++p) {
                    const auto index = uj * np + static_cast<std::size_t>(p);
                    const auto units = ctx_.pollutants.units[p];
                    const double factor = units == MassUnits::MG_PER_L   ? 1.e-3
                                          : units == MassUnits::UG_PER_L ? 1.e-6
                                                                         : 1000.0;
                    exports.pollutant_amounts[index] += volume * ctx_.nodes.conc[index] * factor;
                }
                // Owned sources receive the same accepted system discharge as
                // hydraulic continuity. An inflow rewritten by outfall backflow
                // is not a new return. Ordinary legacy runon above is unchanged.
                const int row = ctx_.node_subtypes.outfall_row(static_cast<int>(uj));
                const int sc = row >= 0 ? ctx_.node_subtypes.outfalls.route_to[row] : -1;
                if (ownsSpatialSource(sc))
                    ctx_.subcatches.outfall_runon_vol[sc] += q_sys * dt_routing;
                quality_outflow = q_sys;
                ctx_.mass_balance.routing_outflow += q_sys * dt_routing;
                ctx_.mass_balance.step_outflow += q_sys;
            } else {
                // massbal_addInflowFlow(EXTERNAL_INFLOW, -q): step_* is added
                // here (after the step_ext_inflow consumption at the top of
                // this function) for the per-step snapshot only.
                ctx_.mass_balance.routing_external += -q_sys * dt_routing;
                ctx_.outfall_exports.reverse_m3[uj] += -q_sys * dt_routing * ucf::FT3_TO_M3_EXACT;
                ctx_.mass_balance.step_ext_inflow += -q_sys;
            }
            // Legacy node_getSystemOutflow zeroes an outfall's overflow and
            // volume every step (node.c:445-447) so an outfall never reports
            // flooding or stored volume. Applied for the tree-layout routers
            // only: KW/SF setNewNodeState computes a raw net-inflow overflow
            // at outfalls that legacy discards here. DW outfalls never
            // acquire overflow (boundary-condition depth path), so the DW
            // behavior is left untouched.
            if (!is_dw) {
                ctx_.nodes.overflow[uj] = 0.0;
                ctx_.nodes.volume[uj] = 0.0;
            }
        } else if (!is_dw && ctx_.nodes.degree[uj] == 0 && nt != NodeType::STORAGE) {
            // Non-DW terminal node (no OUTFLOW links — legacy KW degree):
            // its inflow is system outflow, and legacy node_getSystemOutflow
            // (node.c:453-459) zeroes its overflow and volume so it reports
            // neither flooding nor storage.
            if (ctx_.nodes.outflow[uj] == 0.0) {
                quality_outflow = ctx_.nodes.inflow[uj];
                ctx_.mass_balance.routing_outflow += ctx_.nodes.inflow[uj] * dt_routing;
                ctx_.mass_balance.step_outflow += ctx_.nodes.inflow[uj];
            }
            ctx_.nodes.overflow[uj] = 0.0;
            ctx_.nodes.volume[uj] = 0.0;
        } else {
            // Interior node (also DW terminal nodes): overflow counted as
            // flooding only if newVolume <= fullVolume (matching legacy). The
            // dynamic wave AND the tree routers book volume in the legacy
            // convention, whose full volume is rpt_full_volume (0 for a
            // junction, so a ponded one is never booked as flooding —
            // 304-nodes-234-subs under KW booked a ponded junction's
            // overflow as FLOOD_LOSSES against the MIN_SURFAREA full volume);
            // FV plugin backends book it against full_volume.
            //
            // The native FV solver books exactly the water it removed:
            // overflow at a node that cannot pond (sealed clamp, sealed
            // algebraic junction, non-pondable lateral spill) is a loss
            // whatever volume the step ended at, and a node that can pond keeps
            // every rim crossing as pond water, its overflow only a report
            // quantity (Node Flooding Summary). The volume test booked the kept
            // crossings of every step that ended at or below the rim (44,763 m3
            // of phantom Flooding Loss on the coupled Bellinge 48 h run, where
            // every junction can pond) and missed a sealed bucket clamped above
            // full volume by its surcharge depth.
            const double full_vol = (ctx_.options.routing_model == RoutingModel::FV)
                                        ? ctx_.nodes.full_volume[uj]
                                        : ctx_.nodes.rpt_full_volume[uj];
            // Issue #272: a junction an open channel joins keeps the water above the channel's
            // crown as volume, so its overflow is a loss whenever it cannot pond (legacy
            // node_overflowIsLoss).
            const bool is_loss = router_.fvNative() ? !router_.fvNodeKeepsOverflow(j)
                                                    : ctx_.nodes.volume[uj] <= full_vol ||
                                                          openCrownOverflowIsLoss(j);
            if (ctx_.nodes.overflow[uj] > 0.0 && is_loss) {
                quality_outflow = ctx_.nodes.overflow[uj];
                quality_flooding = true;
                ctx_.mass_balance.routing_flooding += ctx_.nodes.overflow[uj] * dt_routing;
                ctx_.mass_balance.step_flooding += ctx_.nodes.overflow[uj];
            }
        }

        // Legacy removeOutflows (routing.c:1016-1042) books quality through
        // the SAME system-outflow classification as water, including a
        // non-DW terminal junction and unponded flooding. An OUTFALL-only
        // pass discarded all exported mass from ejemplo-epa's terminal 50.
        if (quality_outflow > 0.0 && !quality_.fvTransportAccepted()) {
            auto& total = quality_flooding ? ctx_.mass_balance.qual_routing_flood
                                           : ctx_.mass_balance.qual_routing_outflow;
            for (int p = 0; p < np; ++p) {
                const auto up = static_cast<std::size_t>(p);
                total[up] += quality_outflow * ctx_.nodes.conc[uj * np + up] * dt_routing;
            }
            // Review B14: reaction species leave by the same classification.
            transport::bookMsxSystemOutflow(ctx_, j, quality_outflow, quality_flooding, dt_routing);
        }
        // Negative lateral flow withdraws the current mixed concentration.
        // Its water has already been booked by the inflow assembly. The 1D ->
        // 2D spill never entered the quality denominator, so it leaves in
        // full; the rest of the lateral flow keeps legacy's net rule.
        // With the gross queues the drain water joined the denominator in full, so the whole
        // 2D spill leaves here; the aquifer bed's recharge is booked as exfiltration by the 2D
        // router, not as a spill.
        const double spill =
            ctx_.nodes.coupling_gross && uj < ctx_.nodes.coupling_spill_outflow.size()
                ? ctx_.nodes.coupling_spill_outflow[uj]
                : std::max(0.0, -ctx_.nodes.coupling_inflow[uj]);
        const double lat_withdrawal =
            spill + std::max(0.0, -(ctx_.nodes.lat_flow[uj] - ctx_.nodes.coupling_inflow[uj]));
        if (lat_withdrawal > 0.0 && !quality_.fvTransportAccepted()) {
            for (int p = 0; p < np; ++p) {
                const auto up = static_cast<std::size_t>(p);
                ctx_.mass_balance.qual_routing_outflow[up] +=
                    lat_withdrawal * ctx_.nodes.conc[uj * np + up] * dt_routing;
            }
            transport::bookMsxSystemOutflow(ctx_, j, lat_withdrawal, false, dt_routing);
        }

        // Storage losses are separate volumes (legacy removeStorageLosses,
        // routing.c:927-951). nodes.losses combines their rates and would
        // mislabel all storage exfiltration as evaporation in the report.
        const int sr = ctx_.node_subtypes.storage_row(j);
        if (sr >= 0) {
            const auto us = static_cast<std::size_t>(sr);
            ctx_.mass_balance.routing_evap_loss += ctx_.node_subtypes.storages.evap_loss[us];
            ctx_.mass_balance.routing_seep_loss += ctx_.node_subtypes.storages.exfil_loss[us];
        }
        step_loss_rate += ctx_.nodes.losses[uj];
    }

    // A street inlet's capture node hands its overflow back to the corridor as
    // backflow, so that water never left the system and must come back out of
    // the flooding total just booked. Legacy's slot exactly: routing.c:259-260
    // runs removeSystemOutflows() then inlet_adjustQualOutflows(); the node
    // statistics (updateStatistics) run after both, as stats_updateFlowStats.
    inlet_.adjustFloodingTotals(ctx_, dt_routing,
                                [this](int j) { return router_.fvNodeKeepsOverflow(j); });
    // The captured share of a street node's negative lateral stays inside the
    // system (legacy inlet_adjustQualOutflows, routing.c:259-260); it was
    // booked as outflow with the lateral withdrawal above.
    if (ctx_.n_pollutants() > 0 && !ctx_.options.ignore_quality && !quality_.fvTransportAccepted())
        inlet_.adjustCapturedQualOutflows(ctx_, dt_routing);

    t_nodes.stop();
    perf::ProcessTimer t_links(perf::ProcessPhase::step_massbal_links);
    // Accumulate link evaporation and seepage losses
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx_.links.type[uj] == LinkType::CONDUIT) {
            const int cr = ctx_.link_subtypes.conduit_row(j);
            const auto& CD = ctx_.link_subtypes.conduits;
            const auto ucr = static_cast<std::size_t>(cr);
            int barrels = std::max((cr >= 0) ? CD.barrels[ucr] : 1, 1);
            ctx_.mass_balance.routing_evap_loss +=
                ((cr >= 0) ? CD.evap_loss_rate[ucr] : 0.0) * barrels * dt_routing;
            // G-X4: the seepage rate is SIGNED once a conduit is coupled to
            // the two-zone aquifer. The two halves are booked to opposite
            // sides of the balance — a loss to `routing_seep_loss`, a gain to
            // `routing_link_gw_inflow` — so neither term can be quietly
            // cancelled by the other and the .rpt shows what actually
            // happened on a reach that switched direction mid-storm.
            const double seep_rate_s = (cr >= 0) ? CD.seep_loss_rate[ucr] : 0.0;
            ctx_.mass_balance.routing_seep_loss +=
                std::max(seep_rate_s, 0.0) * barrels * dt_routing;
            ctx_.mass_balance.routing_link_gw_inflow +=
                std::max(-seep_rate_s, 0.0) * barrels * dt_routing;
            step_loss_rate +=
                ((cr >= 0) ? CD.evap_loss_rate[ucr] : 0.0) * barrels + seep_rate_s * barrels;
        }
    }

    t_links.stop();
    perf::ProcessTimer t_ww(perf::ProcessPhase::step_massbal_ww);
    // Wet weather inflow: computed directly from decomposed runoff_inflow array
    // (replaces the previous back-calculation: total_lat - DWF - GW - RDII - ext).
    {
        double runoff_q = 0.0;
        double user_q_total = 0.0;
        double coupling_out_q = 0.0; // 1D → 2D, absolute Σ over coupled nodes
        for (int j = 0; j < ctx_.n_nodes(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx_.nodes.runoff_inflow[uj] > 0.0)
                runoff_q += ctx_.nodes.runoff_inflow[uj];
            // LID drains to nodes are WET_WEATHER inflow in legacy
            // (lid_addDrainInflow → massbal_addInflowFlow(WET_WEATHER_INFLOW)).
            if (uj < lid_drain_q_interp_.size() && lid_drain_q_interp_[uj] > 0.0)
                runoff_q += lid_drain_q_interp_[uj];
            if (const double q_user = effectiveUserLatFlow(ctx_, uj); q_user > 0.0)
                user_q_total += q_user;
            if (ctx_.nodes.coupling_inflow[uj] < 0.0)
                coupling_out_q += -ctx_.nodes.coupling_inflow[uj];
        }
        // The ponds of lids capped before this step left like a spill (releaseCappedPonds).
        coupling_out_q += lid_release_ft3_ / dt_routing;
        lid_release_ft3_ = 0.0;
        if (runoff_q > 0.0) {
            ctx_.mass_balance.routing_wet_weather += runoff_q * dt_routing;
        }
        step_ww_rate = runoff_q;
        if (user_q_total > 0.0) {
            ctx_.mass_balance.routing_forcing_inflow += user_q_total * dt_routing;
        }
        // C2 (2026-09-07): the 1D → 2D spill gets its OWN outflow category.
        // It used to fold into routing_flooding, which reported a coupling
        // TRANSFER under "Flooding Loss": the water did not flood, it moved
        // to the 2D surface, where MassBalance2D::coupling_1d_to_2d_in books
        // it arriving. Both ledgers were individually right and the sum was
        // conserved — only the row a modeller reads was wrong.
        //
        // It is still an outflow of the 1D system, so routing_error() is
        // unchanged (routing_coupling_out joins total_out where the spill's
        // share of routing_flooding used to sit). The positive (2D → 1D) side
        // was already added to step_ext_inflow → routing_external by
        // assembleLateralInflows. See review §11.
        //
        // step_flooding keeps the spill in BOTH groupings: it drives the
        // per-step flood reporting and node flooding statistics, which are
        // about "water leaving the node upward" — and a spill is that,
        // whatever row the continuity table puts it in.
        if (coupling_out_q > 0.0) {
#ifdef OPENSWMM_HAS_2D
            const bool as_flooding =
                ctx_.twod_io.options && ctx_.twod_io.options->coupling_in_flooding;
#else
            // No surface coupling exists in a build without the 2D feature.
            const bool as_flooding = false;
#endif
            if (as_flooding)
                ctx_.mass_balance.routing_flooding += coupling_out_q * dt_routing;
            else
                ctx_.mass_balance.routing_coupling_out += coupling_out_q * dt_routing;
            ctx_.mass_balance.step_flooding += coupling_out_q;
        }
    }

    // legacy massbal_getStepFlowError on THIS step's StepFlowTotals, read
    // by isInSteadyState at the start of the next step (routing.c:234,
    // before massbal_initTimeStepTotals clears them).
    {
        const auto& mb = ctx_.mass_balance;
        const double total_in = mb.step_dw_inflow + step_ww_rate + mb.step_gw_inflow +
                                mb.step_rdii_inflow + mb.step_ext_inflow;
        const double total_out = mb.step_flooding + mb.step_outflow + step_loss_rate;
        double err = 0.0;
        if (std::fabs(total_in) > 0.0)
            err = 1.0 - total_out / total_in;
        else if (std::fabs(total_out) > 0.0)
            err = total_in / total_out - 1.0;
        ctx_.mass_balance.last_step_flow_error = err;
    }
}

// ============================================================================
// computeFinalStorage() — final storage volumes for mass balance
// ============================================================================

/**
 * @brief Compute final storage volumes for runoff and routing mass balance.
 *
 * @details Computes runoff final storage from ponded depth on subareas,
 *          and routing final storage from node + link volumes.
 */
void SWMMEngine::computeFinalStorage() noexcept {
    perf::ProcessTimer t_runoff(perf::ProcessPhase::step_final_runoff);
    // B8a. Compute runoff final storage: ponded depth × subarea area (ft³)
    //      Matches legacy subcatch_getStorage()
    {
        const auto& soa = runoff_.soa();
        const int n_sub = ctx_.n_subcatches();
        final_store_terms_.resize(static_cast<std::size_t>(std::max(n_sub, ctx_.n_nodes())));
        // Each subcatchment's ponded storage, formed in parallel when the count
        // warrants it (Track 1A, 2026-11-26); the total is summed below in index
        // order, the same chain of additions whatever the thread count. A
        // subcatchment owned by a spatial source marks its term as not-a-number.
        [[maybe_unused]] const int sub_threads = perObjectThreads(ctx_, n_sub);
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(sub_threads) if (sub_threads > 1)
#endif
        for (int i = 0; i < n_sub; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ownsSpatialSource(i)) {
                final_store_terms_[ui] = std::numeric_limits<double>::quiet_NaN();
                continue;
            }
            double fi = soa.imperv_pct[ui];
            double fp = 1.0 - fi;
            double f0 = soa.frac_imperv0[ui];
            double f1 = soa.frac_imperv1[ui];
            double area = soa.area[ui]; // ft²
            final_store_terms_[ui] = (soa.depth_imperv0[ui] * f0 + soa.depth_imperv1[ui] * f1 +
                                      soa.depth_perv[ui] * fp) *
                                     area;
        }
        ctx_.mass_balance.runoff_final_store = 0.0;
        for (int i = 0; i < n_sub; ++i) {
            const double term = final_store_terms_[static_cast<std::size_t>(i)];
            if (!std::isnan(term))
                ctx_.mass_balance.runoff_final_store += term;
        }
        // Water still held in LID units is runoff-system storage (legacy
        // massbal counts lid_getStoredVolume() in final storage).
        ctx_.mass_balance.runoff_final_store += lid_.storedVolume(ordinarySourceOwners());
#ifdef OPENSWMM_HAS_2D
        if (source_delivery_)
            ctx_.mass_balance.runoff_final_store += spatialSourceStorage(source_stage_->sources());
        else if (split_ && split_->spatial_sources && split_->role == SWMM_SPLIT_NETWORK)
            ctx_.mass_balance.runoff_final_store += split_->source_storage;
#endif

        // F8 — the pack still standing, and the snow ploughed out of the
        // system. Legacy massbal.c:671-679.
        ctx_.mass_balance.runoff_final_snow = snowCoverVolumeFt3(ctx_, snow_.state());
        // `runoff_snowremov` HAD NO WRITER ANYWHERE. It was declared, exposed
        // through `SWMM_RUNOFF_SNOWREMOV`, returned by the mass-balance API
        // and read by callers — and nothing ever assigned it, so every deck
        // that ploughs snow reported zero removal while `SnowSoA::removed`
        // accumulated the real figure with no consumer. Same shape as F1
        // (`setMeltCoeffs` with no caller) and as the snapshot quality
        // vectors that wrote every pollutant column as zero: a field that
        // exists, is exposed, is read, and is never written.
        ctx_.mass_balance.runoff_snowremov = snow_.state().removed;
#ifdef OPENSWMM_HAS_2D
        if (source_delivery_ && source_stage_->sources().snow().active()) {
            const auto& source = source_stage_->sources();
            for (const auto& book : source.snow().ledgers()) {
                ctx_.mass_balance.runoff_final_snow += book.stored;
                ctx_.mass_balance.runoff_snowremov += book.removed;
            }
            for (int sc = 0; sc < ctx_.n_subcatches(); ++sc)
                if (ownsSpatialSource(sc)) {
                    const double depth = surface::nativeSnowDepth(source.snow().state(), sc);
                    // A completed source has its own clock. Publish held accepted
                    // state, avoiding interpolation against ordinary runoff time.
                    ctx_.subcatches.snow_depth[sc] = ctx_.subcatches.old_snow_depth[sc] = depth;
                }
        }
#endif
    }

    // (LID exfiltration / evaporation are folded into the runoff-continuity
    //  infil / evap terms per-step in accumulateRunoffMassBalance — this
    //  function is called every routing step, so cumulative terms cannot be
    //  added here.)

    t_runoff.stop();
    perf::ProcessTimer t_routing(perf::ProcessPhase::step_final_routing);
    // B8. Compute routing final storage for mass balance
    //     Sum node volumes + link volumes (matching legacy). Nodes use the
    //     legacy-convention reported volume (junctions contribute 0, as in
    //     legacy node_getVolume) so the continuity error matches legacy rather
    //     than crediting the MIN_SURFAREA junction-state volume as storage.
    // Each node's reported volume in parallel when the count warrants it, the
    // sum in node order (Track 1A, as above).
    const int n_nodes = ctx_.n_nodes();
    [[maybe_unused]] const int node_threads = perObjectThreads(ctx_, n_nodes);
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(node_threads) if (node_threads > 1)
#endif
    for (int j = 0; j < n_nodes; ++j)
        final_store_terms_[static_cast<std::size_t>(j)] = reportedNodeVolume(j);
    ctx_.mass_balance.routing_final_storage = 0.0;
    for (int j = 0; j < n_nodes; ++j)
        ctx_.mass_balance.routing_final_storage += final_store_terms_[static_cast<std::size_t>(j)];
    // Steady Flow routing stores nothing in its links at the close (legacy
    // massbal_getStorage skips them there, though massbal_open counts them).
    if (ctx_.options.routing_model != RoutingModel::STEADY)
        for (int j = 0; j < ctx_.n_links(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            ctx_.mass_balance.routing_final_storage += ctx_.links.volume[uj];
        }

    // B8a. Final stored pollutant mass — the closing term of the quality
    //      ledger, mirroring the opening term recorded in initMassBalance().
    //      Without it every quality continuity error was reported as the whole
    //      of the mass still in the system (~51 % on a steady feed).
    //      Legacy: massbal_getStoredMass().
    {
        const int np = ctx_.n_pollutants();
        const bool steady = ctx_.options.routing_model == RoutingModel::STEADY;
        for (int p = 0; p < np; ++p) {
            const auto up = static_cast<std::size_t>(p);
            if (up >= ctx_.mass_balance.qual_routing_final.size())
                break;
            double m = 0.0;
            for (int j = 0; j < ctx_.n_nodes(); ++j) {
                const auto idx = static_cast<std::size_t>(j) * static_cast<std::size_t>(np) + up;
                // A ponding FV junction's published volume carries its pond
                // base, which is not water (see reportedNodeVolume); the
                // conservative transport mixed the pond alone.
                double volume = ctx_.nodes.volume[j];
                if (const double base = router_.fvPondBase(j); base > 0.0 && volume >= base)
                    volume -= base;
                // Plus the surcharge water a SEMI_IMPLICIT junction holds, which its mix holds.
                volume += ctx_.nodes.held_volume[j];
                if (idx < ctx_.nodes.conc.size())
                    m += ctx_.nodes.conc[idx] * volume + lidnode::heldMass(ctx_, j, p);
            }
            // Not the links' mass under Steady Flow routing, as at the opening.
            for (int j = 0; j < ctx_.n_links() && !steady; ++j) {
                const auto uj = static_cast<std::size_t>(j);
                const auto idx = uj * static_cast<std::size_t>(np) + up;
                if (idx < ctx_.links.conc.size())
                    m += ctx_.links.conc[idx] * ctx_.links.volume[uj];
            }
            // Legacy adds the stored mass ON TOP of what
            // massbal_addToFinalStorage booked as links went dry during the
            // run (massbal.c:885); without that term the litre-or-less each
            // drying conduit gives up surfaces as continuity error.
            if (up < ctx_.mass_balance.qual_routing_final_dry.size())
                m += ctx_.mass_balance.qual_routing_final_dry[up];
            ctx_.mass_balance.qual_routing_final[up] = m;
        }
    }
}

// ============================================================================
// computeFinalQualityMassBalance() — final quality buildup mass balance
// ============================================================================

/**
 * @brief Compute final quality buildup mass for quality mass balance.
 *
 * @details Sums the current buildup across all subcatchments for each
 *          pollutant and stores it in the mass balance final buildup array.
 */
void SWMMEngine::computeFinalQualityMassBalance() noexcept {
    // B9. Quality mass balance: compute final buildup (sum over land uses)
    // Matches legacy massbal_getBuildup: sum landFactor[lu].buildup[p] * norm
    if (ctx_.n_pollutants() > 0) {
        int np = ctx_.n_pollutants();
        int nlu = std::max(ctx_.n_landuses(), 1);
        const auto mcf = pollutantSurfaceMcf(ctx_);
        for (int p = 0; p < np; ++p) {
            double total = 0.0;
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                double area_ac = ctx_.subcatches.area[ui];
                for (int lu = 0; lu < nlu; ++lu) {
                    auto cov_idx =
                        ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
                    double frac = (cov_idx < ctx_.subcatches.coverage.size())
                                      ? ctx_.subcatches.coverage[cov_idx] / 100.0
                                      : 0.0;
                    if (frac <= 0.0)
                        continue;

                    auto k = static_cast<std::size_t>(lu * np + p);
                    const auto& bp = landuse_solver_.buildup_params[k];
                    double norm = (bp.normalizer == 0) ? frac * area_ac
                                                       : frac * ctx_.subcatches.curb_length[ui];

                    auto bu = surface_quality_.bu_idx(i, lu, p);
                    if (bu < surface_quality_.buildup.size())
                        total += surface_quality_.buildup[bu] * norm;
                }
                // legacy massbal_getBuildup: the mass still in ponded water
                // is part of what remains on the land.
                const auto sq = ui * static_cast<std::size_t>(np) + static_cast<std::size_t>(p);
                if (sq < ctx_.subcatches.ponded_qual.size())
                    total += ctx_.subcatches.ponded_qual[sq] * mcf[static_cast<std::size_t>(p)];
            }
            // …plus every pond written off as it dried (legacy FINAL_LOAD).
            if (static_cast<std::size_t>(p) < ctx_.mass_balance.qual_ponded_lost.size())
                total += ctx_.mass_balance.qual_ponded_lost[static_cast<std::size_t>(p)];
            ctx_.mass_balance.qual_final_buildup[static_cast<std::size_t>(p)] = total;
        }
    }
}

// ============================================================================
// Legacy hotstart runoff section (hotstart.c saveRunoff / readRunoff)
// ============================================================================

namespace {
/**
 * @brief Reorder six native infiltration-state slots into the legacy runoff layout.
 *
 * Horton copies slots0..2; Green-Ampt maps timer/saturation; curve number permutes all six. No unit
 * conversion or finite/domain validation; unused legacy slots remain0.
 *
 * @param[in] model HORTON/MOD_HORTON, GREEN_AMPT/MOD_GREEN_AMPT or CURVE_NUM code; unknown yields
 *     zeros.
 * @param[in] v6 Readable six-double source in native method-dependent feet/time conventions.
 * @param[out] lg Writable six-double destination, must not overlap source; zero-filled first.
 */
void infilToLegacy(int model, const double v6[6], double lg[6]) {
    std::fill(lg, lg + 6, 0.0);
    switch (static_cast<InfilModel>(model)) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON:
        lg[0] = v6[0];
        lg[1] = v6[1];
        lg[2] = v6[2];
        break;
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT:
        // legacy {IMD, F, Fu, Sat, T}; v6 {IMD, F, Fu, T, sat}
        lg[0] = v6[0];
        lg[1] = v6[1];
        lg[2] = v6[2];
        lg[3] = v6[4];
        lg[4] = v6[3];
        break;
    case InfilModel::CURVE_NUM:
        // legacy {S, P, F, T, Se, f}; v6 {S, Se, P, F, f, T}
        lg[0] = v6[0];
        lg[1] = v6[2];
        lg[2] = v6[3];
        lg[3] = v6[5];
        lg[4] = v6[1];
        lg[5] = v6[4];
        break;
    default:
        break;
    }
}
/**
 * @brief Reorder legacy runoff infiltration slots into native six-slot state.
 *
 * Copies Horton first three, remaps Green-Ampt timer/saturation and permutes curve-number slots.
 * Does not validate material identity, finite values or apply unit conversion.
 *
 * @param[in] model Supported infiltration method code; unknown leaves destination zeros.
 * @param[in] lg Readable six-double legacy source; Green-Ampt saturation must be representable as
 *     char before bool conversion.
 * @param[out] v6 Writable six-double destination with no source overlap; zero-filled before
 *     mapping.
 */
void infilFromLegacy(int model, const double lg[6], double v6[6]) {
    std::fill(v6, v6 + 6, 0.0);
    switch (static_cast<InfilModel>(model)) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON:
        v6[0] = lg[0];
        v6[1] = lg[1];
        v6[2] = lg[2];
        break;
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT:
        // legacy grnampt_setState: Sat = (char)x[3]
        v6[0] = lg[0];
        v6[1] = lg[1];
        v6[2] = lg[2];
        v6[3] = lg[4];
        v6[4] = static_cast<char>(lg[3]) != 0 ? 1.0 : 0.0;
        break;
    case InfilModel::CURVE_NUM:
        v6[0] = lg[0];
        v6[1] = lg[4];
        v6[2] = lg[1];
        v6[3] = lg[2];
        v6[4] = lg[5];
        v6[5] = lg[3];
        break;
    default:
        break;
    }
}
} // namespace

/**
 * @brief Compute a land-use coverage-weighted buildup normalizer.
 *
 * Caller validates indices/products. Returns the scalar multiplying the per-unit buildup store; no
 * concentration-mass or length conversion occurs here.
 *
 * @param[in] ctx Borrowed model counts, subcatchment area/curb length and coverage percentage
 *     matrix.
 * @param[in] ls Initialized land-use solver with aligned [landuse*pollutant_count+pollutant]
 *     buildup parameters.
 * @param[in] ui Existing subcatchment index.
 * @param[in] lu Existing land-use index.
 * @param[in] p Existing pollutant index.
 * @return Coverage fraction times project land area for PER_AREA, otherwise times stored curb
 *     length; zero for absent/nonpositive coverage.
 */
static double buildupNorm(const SimulationContext& ctx, const landuse::LanduseSolver& ls,
                          std::size_t ui, int lu, int p) {
    const int nlu = ctx.n_landuses(), np = ctx.n_pollutants();
    const auto cov = ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
    const double frac =
        cov < ctx.subcatches.coverage.size() ? ctx.subcatches.coverage[cov] / 100.0 : 0.0;
    if (frac <= 0.0)
        return 0.0;
    const auto& bp = ls.buildup_params[static_cast<std::size_t>(lu * np + p)];
    return bp.normalizer == 0 ? frac * ctx.subcatches.area[ui]
                              : frac * ctx.subcatches.curb_length[ui];
}

std::vector<double> SWMMEngine::legacyRunoffSection() const {
    const int nsc = ctx_.n_subcatches(), np = ctx_.n_pollutants(), nlu = ctx_.n_landuses();
    std::vector<double> x;
    x.reserve(HotStartManager::legacy_runoff_size(ctx_, nlu));
    const auto& sub = ctx_.subcatches;
    const auto& soa = runoff_.soa();
    const auto& gw = groundwater_.state();
    const auto& sn = snow_.state();
    for (int i = 0; i < nsc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        x.push_back(soa.depth_imperv0[ui]);
        x.push_back(soa.depth_imperv1[ui]);
        x.push_back(soa.depth_perv[ui]);
        x.push_back(sub.runoff[ui]);
        int model = 0;
        double v6[6], lg[6];
        runoff_.infil_get_state(i, model, v6);
        infilToLegacy(model, v6, lg);
        x.insert(x.end(), lg, lg + 6);
        if (ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0) {
            // legacy gwater_getState: theta, water table elevation, flow, maxInfilVol
            x.push_back(gw.theta[ui]);
            x.push_back(gw.bottom_elev[ui] + gw.lower_depth[ui]);
            x.push_back(gw.gw_flow[ui]);
            x.push_back(gw.max_infil_vol[ui]);
        }
        if (ui < sub.snowpack.size() && sub.snowpack[ui] >= 0) {
            for (int j = 0; j < snow::N_SUBAREAS; ++j) {
                const auto pk = ui * snow::N_SUBAREAS + static_cast<std::size_t>(j);
                const bool has = pk < sn.wsnow.size();
                x.push_back(has ? sn.wsnow[pk] : 0.0);
                x.push_back(has ? sn.fw[pk] : 0.0);
                x.push_back(has ? sn.coldc[pk] : 0.0);
                x.push_back(has ? sn.ati[pk] : 0.0);
                x.push_back(has ? sn.awe[pk] : 0.0);
            }
        }
        if (np > 0) {
            for (int p = 0; p < np; ++p)
                x.push_back(sub.conc[ui * np + p]);
            for (int p = 0; p < np; ++p)
                x.push_back(sub.ponded_qual[ui * np + p]);
            for (int lu = 0; lu < nlu; ++lu) {
                for (int p = 0; p < np; ++p) {
                    const auto bu = surface_quality_.bu_idx(i, lu, p);
                    x.push_back(bu < surface_quality_.buildup.size()
                                    ? surface_quality_.buildup[bu] *
                                          buildupNorm(ctx_, landuse_solver_, ui, lu, p)
                                    : 0.0);
                }
                // legacy lastSwept is a date: StartDateTime - SweepDays0 until swept
                const auto sw = ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
                x.push_back(sw < sub.sweep_last_date.size() ? sub.sweep_last_date[sw]
                            : sw < sub.sweep_last_swept.size()
                                ? ctx_.options.start_date - sub.sweep_last_swept[sw]
                                : ctx_.options.start_date);
            }
        }
    }
    return x;
}

// ============================================================================
// Native hot start V16 — subcatchment surface state, keyed by name
// ============================================================================
//
// Layout (native endianness, as the rest of the file): tag "OSWSURF1"; the
// pollutant, land use and reaction species names; then per subcatchment its
// id, the three subarea ponded depths, its groundwater flow (per area) and
// maximum infiltration volume when it has groundwater, the pollutants' runoff
// concentration and ponded mass and each land use's buildup (per normalizer
// unit, the store's own value, so the round trip is exact), each land use's
// last-swept date, and the same three quantities for reaction species.

namespace {
constexpr char kSurfaceBlobTag[8] = {'O', 'S', 'W', 'S', 'U', 'R', 'F', '1'};
struct SurfaceBlobWriter {
    std::string b;
    /**
     * @brief Append one native object representation to the surface-state byte buffer.
     *
     * Copies sizeof(T) bytes without endian/padding normalization or type validation; caller uses
     * appropriate trivially copyable fields. Buffer allocation can throw.
     *
     * @param[in] v Borrowed arithmetic/POD value whose native representation matches the reader.
     */
    template <class T> void put(const T& v) {
        b.append(reinterpret_cast<const char*>(&v), sizeof(T));
    }
    /**
     * @brief Append a uint32 byte length and the complete string bytes.
     *
     * Writes native length representation then bytes without terminator. Length bound is a caller
     * precondition; allocation failure can leave only prefix/partial record.
     *
     * @param[in] s Borrowed binary string with length<=UINT32_MAX; embedded NUL retained.
     */
    void str(const std::string& s) {
        put(static_cast<uint32_t>(s.size()));
        b.append(s);
    }
};
struct SurfaceBlobReader {
    const std::string& b;
    std::size_t at = 0;
    bool ok = true;
    /**
     * @brief Read one compatible native object representation or latch invalid state.
     *
     * Requires at<=b.size(), live borrowed b and arithmetic/POD T with compatible host representation.
     * Successful read advances at; refusal sets ok=false without advancing. No semantic enum/finite
     * validation.
     * @return Decoded T, or value-initialized T when already invalid/short; check ok to distinguish
     *     legitimate zero.
     */
    template <class T> T get() {
        T v{};
        if (!ok || sizeof(T) > b.size() - at) {
            ok = false;
            return v;
        }
        std::memcpy(&v, b.data() + at, sizeof(T));
        at += sizeof(T);
        return v;
    }
    /**
     * @brief Read one native double using the latched-error byte reader.
     * @return Decoded double or0 on short/already-invalid input; check ok, no finite validation.
     */
    double d() { return get<double>(); }
    /**
     * @brief Read a native uint32-length-prefixed binary string.
     *
     * Length prefix is consumed first; excessive length latches ok=false without consuming body.
     * Allocation can throw after prefix consumption; borrowed input remains unchanged.
     * @return Owned decoded bytes, or empty on invalid/truncated record; check ok to distinguish empty
     *     string.
     */
    std::string str() {
        const auto n = get<uint32_t>();
        if (!ok || n > b.size() - at) {
            ok = false;
            return {};
        }
        std::string s = b.substr(at, n);
        at += n;
        return s;
    }
    /**
     * @brief Read a length-prefixed sequence of binary name strings.
     *
     * Rejects count>b.size() as a coarse bound, then reads strings until count exhausted or ok false.
     * No UTF-8/name uniqueness/registry validation. Allocation exceptions propagate with advanced
     * cursor.
     * @return Owned vector, possibly a partial prefix if a later string fails; check ok for complete
     *     success.
     */
    std::vector<std::string> names() {
        const auto n = get<uint32_t>();
        std::vector<std::string> v;
        if (!ok || n > b.size()) {
            ok = false;
            return v;
        }
        for (uint32_t k = 0; k < n && ok; ++k)
            v.push_back(str());
        return v;
    }
};
} // namespace

std::string SWMMEngine::nativeSurfaceState() const {
    const int nsc = ctx_.n_subcatches();
    if (nsc <= 0)
        return {};
    const int np = ctx_.n_pollutants(), nlu = ctx_.n_landuses();
    const auto& sub = ctx_.subcatches;
    const auto& soa = runoff_.soa();
    const auto& gw = groundwater_.state();
    const auto& ms = ctx_.reactions.surface;
    const int nm = (ms.active() && ms.n_subcatch == nsc && ms.n_landuses == nlu) ? ms.n_species : 0;
    const bool pollut_store = np > 0 && nlu > 0 && !surface_quality_.buildup.empty();

    SurfaceBlobWriter w;
    w.b.append(kSurfaceBlobTag, 8);
    w.put(static_cast<uint32_t>(np));
    for (int p = 0; p < np; ++p)
        w.str(ctx_.pollutant_names.name_of(p));
    w.put(static_cast<uint32_t>(nlu));
    for (int lu = 0; lu < nlu; ++lu)
        w.str(ctx_.landuse_names.name_of(lu));
    w.put(static_cast<uint32_t>(nm));
    for (int m = 0; m < nm; ++m)
        w.str(ctx_.reactions.species_name[static_cast<std::size_t>(m)]);
    w.put(static_cast<uint32_t>(nsc));
    for (int i = 0; i < nsc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        w.str(ctx_.subcatch_names.name_of(i));
        w.put(soa.depth_imperv0[ui]);
        w.put(soa.depth_imperv1[ui]);
        w.put(soa.depth_perv[ui]);
        const bool has_gw =
            ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0 && ui < gw.gw_flow.size();
        w.put(static_cast<uint8_t>(has_gw ? 1 : 0));
        if (has_gw) {
            w.put(gw.gw_flow[ui]);
            w.put(gw.max_infil_vol[ui]);
        }
        for (int p = 0; p < np; ++p)
            w.put(sub.conc[ui * np + p]);
        for (int p = 0; p < np; ++p)
            w.put(sub.ponded_qual[ui * np + p]);
        for (int lu = 0; lu < nlu && np > 0; ++lu)
            for (int p = 0; p < np; ++p)
                w.put(pollut_store ? surface_quality_.buildup[surface_quality_.bu_idx(i, lu, p)]
                                   : 0.0);
        for (int lu = 0; lu < nlu; ++lu) {
            const auto sw = ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
            w.put(sw < sub.sweep_last_date.size() ? sub.sweep_last_date[sw]
                  : sw < sub.sweep_last_swept.size()
                      ? ctx_.options.start_date - sub.sweep_last_swept[sw]
                      : ctx_.options.start_date);
        }
        for (int m = 0; m < nm; ++m)
            w.put(ms.washoff_conc[ms.sidx(i, m)]);
        for (int m = 0; m < nm; ++m)
            w.put(ms.ponded_qual[ms.sidx(i, m)]);
        for (int lu = 0; lu < nlu && nm > 0; ++lu)
            for (int m = 0; m < nm; ++m)
                w.put(ms.buildup[ms.bu_idx(i, lu, m)]);
    }
    return w.b;
}

std::string SWMMEngine::applyNativeSurfaceState(const std::string& blob, bool apply) {
    const std::string bad = "Hot start subcatchment surface state is malformed.";
    if (blob.size() < 8 || std::memcmp(blob.data(), kSurfaceBlobTag, 8) != 0)
        return "Hot start subcatchment surface state has an unknown layout.";
    SurfaceBlobReader r{blob};
    r.at = 8;
    const auto pn = r.names(), ln = r.names(), sn = r.names();
    const auto nsub = r.get<uint32_t>();
    if (!r.ok)
        return bad;
    const int np = ctx_.n_pollutants(), nlu = ctx_.n_landuses();
    auto& sub = ctx_.subcatches;
    auto& soa = runoff_.soa();
    auto& gw = groundwater_.state();
    auto& ms = ctx_.reactions.surface;
    const bool msx = ms.active() && ms.n_subcatch == ctx_.n_subcatches() && ms.n_landuses == nlu;
    auto warn = [&](const std::string& m) {
        if (apply)
            ctx_.warnings.push_back("USE HOTSTART: " + m);
    };
    auto map = [&](const std::vector<std::string>& names, auto find, const char* kind) {
        std::vector<int> idx(names.size(), -1);
        for (std::size_t k = 0; k < names.size(); ++k) {
            idx[k] = find(names[k]);
            if (idx[k] < 0)
                warn(std::string(kind) + " '" + names[k] +
                     "' is not in the model; its surface state is skipped");
        }
        return idx;
    };
    const auto pmap =
        map(pn, [&](const std::string& n) { return ctx_.pollutant_names.find(n); }, "pollutant");
    const auto lmap =
        map(ln, [&](const std::string& n) { return ctx_.landuse_names.find(n); }, "land use");
    const auto smap = map(
        sn, [&](const std::string& n) { return msx ? ctx_.reactions.find_species(n) : -1; },
        "reaction species");
    const std::size_t fp = pn.size(), fl = ln.size(), fs = sn.size();
    const bool pollut_store = np > 0 && nlu > 0 && !surface_quality_.buildup.empty();

    std::vector<double> conc(fp), pond(fp), bu(fl * fp), sweep(fl), wc(fs), wp(fs), wb(fl * fs);
    for (uint32_t k = 0; k < nsub; ++k) {
        const std::string id = r.str();
        const double d0 = r.d(), d1 = r.d(), dp = r.d();
        const bool has_gw = r.get<uint8_t>() != 0;
        double gwf = 0.0, gwmax = 0.0;
        if (has_gw) {
            gwf = r.d();
            gwmax = r.d();
        }
        for (auto& v : conc)
            v = r.d();
        for (auto& v : pond)
            v = r.d();
        for (auto& v : bu)
            v = r.d();
        for (auto& v : sweep)
            v = r.d();
        for (auto& v : wc)
            v = r.d();
        for (auto& v : wp)
            v = r.d();
        for (auto& v : wb)
            v = r.d();
        if (!r.ok)
            return bad;
        const int i = ctx_.subcatch_names.find(id);
        if (i < 0) {
            warn("subcatchment '" + id + "' is not in the model; its surface state is skipped");
            continue;
        }
        if (!apply)
            continue;
        const auto ui = static_cast<std::size_t>(i);
        soa.depth_imperv0[ui] = d0;
        soa.depth_imperv1[ui] = d1;
        soa.depth_perv[ui] = dp;
        sub.ponded_depth[ui] =
            d0 * soa.frac_imperv0[ui] + d1 * soa.frac_imperv1[ui] + dp * (1.0 - soa.imperv_pct[ui]);
        if (has_gw && ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0 &&
            ui < gw.gw_flow.size()) {
            // The saved flow is both ends of the first step's trapezoid.
            gw.gw_flow[ui] = gw.old_flow[ui] = gwf;
            gw.max_infil_vol[ui] = gwmax;
        }
        for (std::size_t q = 0; q < fp; ++q) {
            const int p = pmap[q];
            if (p < 0)
                continue;
            const auto k2 = ui * static_cast<std::size_t>(np) + static_cast<std::size_t>(p);
            sub.conc[k2] = sub.conc_old[k2] = conc[q];
            sub.ponded_qual[k2] = pond[q];
            for (std::size_t l = 0; l < fl && pollut_store; ++l)
                if (lmap[l] >= 0)
                    surface_quality_.buildup[surface_quality_.bu_idx(i, lmap[l], p)] =
                        bu[l * fp + q];
        }
        for (std::size_t l = 0; l < fl; ++l) {
            if (lmap[l] < 0)
                continue;
            const auto sw = ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lmap[l]);
            if (sw >= sub.sweep_last_swept.size())
                continue;
            sub.sweep_last_date.resize(sub.sweep_last_swept.size(), ctx_.options.start_date);
            sub.sweep_last_date[sw] = sweep[l];
            sub.sweep_last_swept[sw] = ctx_.options.start_date - sweep[l];
        }
        for (std::size_t q = 0; q < fs; ++q) {
            const int m = smap[q];
            if (m < 0)
                continue;
            const auto sk = ms.sidx(i, m);
            ms.washoff_conc[sk] = wc[q];
            if (sk < ms.washoff_conc_old.size())
                ms.washoff_conc_old[sk] = wc[q];
            ms.ponded_qual[sk] = wp[q];
            for (std::size_t l = 0; l < fl; ++l)
                if (lmap[l] >= 0)
                    ms.buildup[ms.bu_idx(i, lmap[l], m)] = wb[l * fs + q];
        }
    }
    if (r.at != blob.size())
        return bad;
    if (apply) {
        // The surface the run starts from is the restored one (legacy
        // massbal_open after readRunoff); reopenMassBalance() then restates
        // the water ledgers.
        if (np > 0) {
            computeFinalQualityMassBalance();
            ctx_.mass_balance.qual_init_buildup = ctx_.mass_balance.qual_final_buildup;
        }
        if (msx)
            for (int m = 0; m < ms.n_species; ++m)
                ms.led_init_buildup[static_cast<std::size_t>(m)] =
                    msxsurf::remainingBuildup(ctx_, m);
    }
    return {};
}

void SWMMEngine::reopenMassBalance() noexcept {
    initMassBalance();
}

void SWMMEngine::applyLegacyRunoffSection() noexcept {
    const int nsc = ctx_.n_subcatches(), np = ctx_.n_pollutants(), nlu = ctx_.n_landuses();
    if (hotstart_runoff_.size() != HotStartManager::legacy_runoff_size(ctx_, nlu)) {
        hotstart_runoff_.clear();
        return;
    }
    auto& sub = ctx_.subcatches;
    auto& soa = runoff_.soa();
    auto& gw = groundwater_.state();
    auto& sn = snow_.state();
    const double* x = hotstart_runoff_.data();
    for (int i = 0; i < nsc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        soa.depth_imperv0[ui] = *x++;
        soa.depth_imperv1[ui] = *x++;
        soa.depth_perv[ui] = *x++;
        sub.runoff[ui] = *x++;
        sub.ponded_depth[ui] = soa.depth_imperv0[ui] * soa.frac_imperv0[ui] +
                               soa.depth_imperv1[ui] * soa.frac_imperv1[ui] +
                               soa.depth_perv[ui] * (1.0 - soa.imperv_pct[ui]);
        int model = 0;
        double v6[6];
        runoff_.infil_get_state(i, model, v6);
        infilFromLegacy(model, x, v6);
        runoff_.infil_set_state(i, model, v6);
        x += 6;
        if (ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0) {
            // legacy gwater_setState
            gw.theta[ui] = x[0];
            gw.lower_depth[ui] = x[1] - gw.bottom_elev[ui];
            gw.old_flow[ui] = x[2];
            if (x[3] != -1.0e10)
                gw.max_infil_vol[ui] = x[3];
            x += 4;
        }
        if (ui < sub.snowpack.size() && sub.snowpack[ui] >= 0) {
            for (int j = 0; j < snow::N_SUBAREAS; ++j, x += 5) {
                const auto pk = ui * snow::N_SUBAREAS + static_cast<std::size_t>(j);
                if (pk >= sn.wsnow.size())
                    continue;
                sn.wsnow[pk] = x[0];
                sn.fw[pk] = x[1];
                sn.coldc[pk] = x[2];
                sn.ati[pk] = x[3];
                sn.awe[pk] = x[4];
            }
        }
        if (np > 0) {
            for (int p = 0; p < np; ++p)
                sub.conc[ui * np + p] = sub.conc_old[ui * np + p] = *x++;
            for (int p = 0; p < np; ++p)
                sub.ponded_qual[ui * np + p] = *x++;
            for (int lu = 0; lu < nlu; ++lu) {
                for (int p = 0; p < np; ++p, ++x) {
                    const auto bu = surface_quality_.bu_idx(i, lu, p);
                    const double norm = buildupNorm(ctx_, landuse_solver_, ui, lu, p);
                    if (bu < surface_quality_.buildup.size())
                        surface_quality_.buildup[bu] = norm > 0.0 ? *x / norm : 0.0;
                }
                const auto sw = ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
                if (sw < sub.sweep_last_swept.size()) {
                    sub.sweep_last_date.resize(sub.sweep_last_swept.size(),
                                               ctx_.options.start_date);
                    sub.sweep_last_date[sw] = *x;
                    sub.sweep_last_swept[sw] = ctx_.options.start_date - *x;
                }
                ++x;
            }
        }
    }
    // legacy massbal_open runs after readRunoff: the initial load is what
    // the hot start left on the land, ponded mass included.
    if (np > 0) {
        computeFinalQualityMassBalance();
        ctx_.mass_balance.qual_init_buildup = ctx_.mass_balance.qual_final_buildup;
    }
    hotstart_runoff_.clear();
}

// ============================================================================
// postOutputSnapshot() — post snapshot to IO thread if output is due
// ============================================================================

namespace {
/**
 * @brief Convert native1D hydraulic snapshot fields to project display units in place.
 *
 * Scales catchment rainfall/depth/evap/infil/runoff/GW, node depth/head/volume/flows, link
 * flow/depth/velocity/volume and system scalars. System temperature converts only when
 * has_subcatchments.2D SI fields, declared-unit concentrations, capacity and soil moisture retain
 * their conventions. Repeated calls double-convert; no finite checks or allocation.
 *
 * @param[in,out] s Borrowed snapshot still in native ft/cfs/ft3 and native weather units; call
 *     exactly once before display-unit output.
 * @param[in] du Borrowed valid native-to-display conversion factors and affine temperature
 *     converter.
 */
void convertSnapshotToDisplay(SimulationSnapshot& s, const ucf::DisplayUnits& du) {
    auto scale = [](std::vector<double>& v, double f) {
        if (f == 1.0)
            return;
        for (auto& x : v)
            x *= f;
    };
    // Subcatchments (legacy subcatch_getResults field order)
    scale(s.subcatch.rainfall, du.rainfall);
    scale(s.subcatch.snow_depth, du.raindepth);
    scale(s.subcatch.evap, du.evaprate);
    scale(s.subcatch.infil, du.rainfall);
    scale(s.subcatch.runoff, du.flow);
    scale(s.subcatch.gw_flow, du.flow);
    scale(s.subcatch.gw_elev, du.length);
    // Nodes (legacy node_getResults field order)
    scale(s.nodes.depth, du.length);
    scale(s.nodes.head, du.length);
    scale(s.nodes.volume, du.volume);
    scale(s.nodes.lateral_inflow, du.flow);
    scale(s.nodes.total_inflow, du.flow);
    scale(s.nodes.overflow, du.flow);
    // Links (legacy link_getResults field order)
    scale(s.links.flow, du.flow);
    scale(s.links.depth, du.length);
    scale(s.links.velocity, du.length);
    scale(s.links.volume, du.volume);
    // System scalars (legacy SysResults order).
    // The temperature conversion is AFFINE, so it must be skipped — not merely
    // fed a zero — on a model with no subcatchments; see
    // SimulationSnapshot::has_subcatchments.
    if (s.has_subcatchments)
        s.sys_temperature = du.temperature(s.sys_temperature);
    s.sys_rainfall *= du.rainfall;
    s.sys_snow_depth *= du.raindepth;
    s.sys_infil *= du.rainfall;
    s.sys_runoff *= du.flow;
    s.sys_dw_inflow *= du.flow;
    s.sys_gw_inflow *= du.flow;
    s.sys_ii_inflow *= du.flow;
    s.sys_ext_inflow *= du.flow;
    s.sys_flooding *= du.flow;
    s.sys_outflow *= du.flow;
    s.sys_storage *= du.volume;
    s.sys_evap *= du.evaprate;
    s.sys_pet *= du.evaprate;
}
} // namespace

/**
 * @brief Post a snapshot to the IO thread if output is due.
 *
 * @details Checks the output timer and, if a report interval has elapsed,
 *          builds a SimulationSnapshot from the current context state and
 *          posts it to the IO thread for asynchronous writing.
 */
void SWMMEngine::postOutputSnapshot(double /*dt_step*/) {
    // Legacy-parity interpolation weight at the report instant (output.c:650):
    // f = (reportTime - OldRoutingTime) / (NewRoutingTime - OldRoutingTime).
    // One report is emitted per routing step, so a REPORT_STEP shorter than the
    // ROUTING_STEP leaves the report grid behind the routing clock and the
    // legacy formula EXTRAPOLATES: on the mixed-flow study's water-hammer
    // deck (REPORT_STEP 0.001 under ROUTING_STEP 0.002) f reached -20 and the
    // binary output carried 770 m of head where the solution peaked at 99.5 m.
    // Such a deck is refused at initialization (ERROR 195, as legacy's
    // project_readInput refuses it), but a REPORT_STEP changed through the
    // options API after initialization can still put the grid behind, so the
    // weight stays clamped: a lagging report carries the step's own start
    // state instead of an extrapolation. Inert wherever the grid keeps up
    // (f already in (0, 1]).
    auto reportWeight = [this](double span) {
        const double f = (span > 0.0) ? (ctx_.next_report_ms - ctx_.old_elapsed_ms) / span : 1.0;
        return std::clamp(f, 0.0, 1.0);
    };
    if (split_ && split_->role == SWMM_SPLIT_SURFACE && split_->settled_reports &&
        !split_->reporting) {
        split_->awaiting_report = hydraulics::TimestepController::output_due(ctx_);
        return;
    }
    // Post snapshot to IO thread if output is due (Phase 5)
    // Called AFTER advance(). State arrays (lat_flow, depth, flow, infil etc.)
    // still reflect the just-completed routing step. current_date is at the
    // report boundary.
    if (hydraulics::TimestepController::output_due(ctx_)) {
#ifdef OPENSWMM_HAS_2D
        if (split_ && split_->role == SWMM_SPLIT_NETWORK && split_->settled_reports)
            splitExchange(SplitExecution::REPORT, 0);
#endif
        // Legacy-parity report datestamp: getDateTime(ReportTime) ==
        // datetime_addSeconds(StartDateTime, (elapsedMsec + 1) / 1000.0)
        // (swmm5.c:3543-3546 — note the legacy +1 ms fudge, visible as the
        // ".001" in every legacy .out datestamp).
        const double report_date =
            datetime::addSeconds(ctx_.options.start_date, (ctx_.next_report_ms + 1.0) / 1000.0);

        // REPORT_START gate — legacy output_saveResults() (output.c:481):
        // periods before ReportStart are not written (no bytes, no Nperiods,
        // no interface row), but the report grid still advances.
        if (report_date < ctx_.options.report_start) {
            hydraulics::TimestepController::reset_output_timer(ctx_);
            return;
        }

        // legacy output_saveNodeResults -> stats_updateMaxNodeDepth: the
        // largest REPORTED depth of every node — interpolated to the report
        // time, in display units, as the REAL4 the .out stores. Under
        // [REPORT] AVERAGES the .out stores the period's average depth, and
        // legacy output_saveAvgResults takes the maximum of those.
        {
            const double span = ctx_.elapsed_ms - ctx_.old_elapsed_ms;
            const double f = reportWeight(span);
            const double f1 = 1.0 - f;
            const double ucf_len = ucf::UCF(ucf::LENGTH, ctx_.options);
            const bool averaged = ctx_.options.rpt_averages && avg_.n_steps > 0;
            const float n_avg = static_cast<float>(avg_.n_steps);
            for (int i = 0; i < ctx_.n_nodes(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                const float z =
                    averaged
                        ? avg_.node_depth[ui] / n_avg
                        : static_cast<float>(
                              (f1 * ctx_.nodes.old_depth[ui] + f * ctx_.nodes.depth[ui]) * ucf_len);
                if (z > ctx_.nodes.stat_max_rpt_depth[ui])
                    ctx_.nodes.stat_max_rpt_depth[ui] = z;
            }
            // No snapshot will take (and reset) this period's averages.
            if (ctx_.options.rpt_averages && !(save_results_ && !plugins_.empty()))
                avg_.reset();
        }

        // Routing interface file: write one outfall row per reporting step
        // (legacy output_saveResults() → iface_saveOutletResults()). Not
        // gated on save_results_ — the interface file is a model-coupling
        // artifact, independent of .out persistence. IGNORE_ROUTING suppresses
        // it (legacy saves outflows only when !IgnoreRouting, output.c:519).
        if (do_routing_) {
            iface_.writeOutfallResults(ctx_, report_date);
        }

#ifdef OPENSWMM_HAS_2D
        // 2D ROM quantiles for this frame, against the depth it writes.
        surface_router_.refreshROMQuantiles();

        // Compute 1D ROM head quantiles once per report boundary. This is
        // done up front (not inside the plugin-gated snapshot block below)
        // so the CSV sidecar is written correctly even when no output plugin
        // is attached. Quantiles are anchored to the current DynWave heads
        // (deviation form: reconstruction = h_det + P*delta_a, clamped at
        // the node invert).
        if (rom1d_ && rom1d_->is_ready()) {
            const int n_active = static_cast<int>(rom1d_active_map_.size());
            for (int ai = 0; ai < n_active; ++ai) {
                const auto ui = static_cast<std::size_t>(
                    rom1d_active_map_[static_cast<std::size_t>(ai)]);
                rom1d_h_buf_[static_cast<std::size_t>(ai)] = ctx_.nodes.head[ui];
            }
            // The member floor is the node invert, but never above the
            // deterministic head: FLOW_ROUTING FV can publish an upstream
            // node's head below its invert (the first cell inside a steep
            // pipe), and clamping there would collapse the band to a point
            // above the deterministic value. Under dynamic wave head >= invert,
            // so this is the invert exactly.
            rom1d_floor_buf_.resize(rom1d_invert_buf_.size());
            for (std::size_t a = 0; a < rom1d_invert_buf_.size(); ++a)
                rom1d_floor_buf_[a] = std::min(rom1d_invert_buf_[a], rom1d_h_buf_[a]);
            rom1d_->computeQuantiles(rom1d_h_buf_.data(), rom1d_floor_buf_.data());

            // PR H3: H_skew trust diagnostic. The Picard operator carries one
            // dqdh per link applied antisymmetrically, so the assembled H is
            // symmetric by construction — an entrywise skew ratio is always
            // zero (upstream audit finding, §0.5.4). The honest computable
            // signal for band-trust degradation is Froude-based instead: the
            // O(Fr^2) gap between the Picard surrogate and the true
            // Saint-Venant Jacobian grows with the advective terms the
            // surrogate drops.
            if (rom_diag_csv_.is_open()) {
                const auto snap = router_.dwSolver().lastConvergedH();
                double fr_trust = 0.0;
                if (snap.valid && snap.link_froude != nullptr) {
                    const int n_links = std::min(ctx_.n_links(), snap.n_links);
                    std::vector<uint8_t> eligible(static_cast<std::size_t>(n_links));
                    for (int j = 0; j < n_links; ++j) {
                        const auto uj = static_cast<std::size_t>(j);
                        eligible[uj] = (ctx_.links.type[uj] == LinkType::CONDUIT &&
                                        !router_.dwSolver().isBypassed(j)) ? 1 : 0;
                    }
                    fr_trust = uncertainty::computeFrTrust(
                        ctx_.links.flow.data(), snap.link_froude,
                        eligible.data(), n_links);
                }

                double surcharge_frac = 0.0;
                if (snap.valid && snap.node_surcharged != nullptr) {
                    surcharge_frac = uncertainty::computeSurchargeFrac(
                        snap.node_surcharged, snap.n_nodes,
                        rom1d_active_map_.data(), n_active);
                }

                // basis_age_s/basis_rebuilds/cold_restarts/cache_hits: 0 until
                // H1 (cold-restart tracking) and H2 (basis cache) land — see
                // this PR's spec.
                rom_diag_csv_ << ctx_.current_time << ','
                              << fr_trust           << ','
                              << surcharge_frac     << ','
                              << 0.0 << ',' << 0 << ',' << 0 << ',' << 0 << '\n';
            }

            // PR H10: threshold-crossing probability + bimodality flag.
            // Reads the member values computeQuantiles() just reconstructed
            // AND SORTED (sortedMemberValues(), node-major) — no second
            // reconstruction, no second sort. Nodes with no resolvable
            // threshold emit no row at all.
            if (rom_threshold_csv_.is_open() &&
                rom1d_thresholds_.size() == rom1d_active_map_.size()) {
                const auto& mv = rom1d_->sortedMemberValues();
                const int M = rom1d_->n_ensemble;
                const int n_act = static_cast<int>(rom1d_active_map_.size());
                if (static_cast<int>(mv.size()) >= n_act * M) {
                    for (int ai = 0; ai < n_act; ++ai) {
                        const auto& th = rom1d_thresholds_[static_cast<std::size_t>(ai)];
                        if (th.kind == uncertainty::ThresholdKind::NONE) continue;

                        const double* row = &mv[static_cast<std::size_t>(ai) *
                                                static_cast<std::size_t>(M)];
                        const double p_exceed =
                            uncertainty::exceedanceFraction(row, M, th.head);
                        const double p_ctrl = th.has_ctrl
                            ? uncertainty::exceedanceFraction(row, M, th.ctrl_head)
                            : 0.0;
                        // A spilling node is above its rim in every member by
                        // definition (its head is pinned there, see
                        // SpectralROM1D::setPinnedNodes); a strict comparison
                        // of equal heads would call that zero risk.
                        const bool spilling = static_cast<std::size_t>(ai) < rom1d_fs_pinned_.size()
                                              && rom1d_fs_pinned_[static_cast<std::size_t>(ai)] != 0;
                        const double p_rim = th.has_rim
                            ? (spilling ? 1.0 : uncertainty::exceedanceFraction(row, M, th.rim_head))
                            : std::numeric_limits<double>::quiet_NaN();
                        const auto mod = uncertainty::gapModality(
                            row, M, rom1d_modality_gap_ratio_, rom1d_modality_min_side_);

                        const auto ui = static_cast<std::size_t>(
                            rom1d_active_map_[static_cast<std::size_t>(ai)]);
                        rom_threshold_csv_
                            << ctx_.current_time                                 << ','
                            << ctx_.node_names.name_of(static_cast<int>(ui))     << ','
                            << uncertainty::thresholdKindName(th.kind)           << ','
                            << th.head                                           << ','
                            << p_exceed                                          << ','
                            << p_ctrl                                            << ','
                            << (mod.flagged ? 1 : 0)                             << ','
                            << (th.has_rim ? th.rim_head
                                           : std::numeric_limits<double>::quiet_NaN()) << ','
                            << p_rim                                             << '\n';
                    }
                }
            }
        }
#endif

        if (save_results_ && !plugins_.empty()) {
            // Build a SimulationSnapshot from the current context.
            // Vector assignments are O(n) memcpy; the I/O thread consumes
            // and destroys the snapshot after processing.
            SimulationSnapshot snap;
            snap.sim_time = report_date;
            snap.node_count = ctx_.n_nodes();
            snap.link_count = ctx_.n_links();
            snap.subcatch_count = ctx_.n_subcatches();
            snap.gage_count = ctx_.n_gages();
            // A2b: the reported species block is pollutants + the water-age
            // pseudo-column, so consumers stride by the REPORTED count.
            snap.pollut_count = ctx_.n_reported_species();
            snap.flow_units_code = static_cast<int>(ctx_.options.flow_units);

            // Legacy-parity interpolation weight at the report instant
            // (output.c:650/682): f = (reportTime - OldRoutingTime) /
            //                         (NewRoutingTime - OldRoutingTime),
            // all on the ms clock. The routing step brackets the report time
            // (elapsed_ms >= next_report_ms > old_elapsed_ms) so f ∈ (0, 1].
            const double route_span = ctx_.elapsed_ms - ctx_.old_elapsed_ms;
            const double f_rt = reportWeight(route_span);
            const double f1_rt = 1.0 - f_rt;

            // Node results — legacy node_getResults (node.c:483-494):
            // depth/volume/latflow/inflow time-weighted between old and new;
            // overflow is point-in-time. Volume interpolates the legacy-mapped
            // old/new volumes (junctions => 0, storage => curve volume).
            {
                const int nN = ctx_.n_nodes();
                snap.nodes.depth.resize(static_cast<std::size_t>(nN));
                snap.nodes.head.resize(static_cast<std::size_t>(nN));
                snap.nodes.volume.resize(static_cast<std::size_t>(nN));
                snap.nodes.lateral_inflow.resize(static_cast<std::size_t>(nN));
                snap.nodes.total_inflow.resize(static_cast<std::size_t>(nN));
                for (int i = 0; i < nN; ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    const double y = f1_rt * ctx_.nodes.old_depth[ui] + f_rt * ctx_.nodes.depth[ui];
                    snap.nodes.depth[ui] = y;
                    // Placeholder; rewritten below in float32 arithmetic to
                    // reproduce legacy NODE_HEAD bit-for-bit. Under
                    // REPORT_SIGNED_HEADS (issue #156 O-6) the HEAD field
                    // carries the TRUE signed head, interpolated like every
                    // other snapshot field via the SIGNED offset head−invert
                    // (== depth exactly for any node at/above its invert, so
                    // never-negative decks differ from the legacy rewrite by
                    // float32 rounding only). There is no old_head array; the
                    // old endpoint uses the floored old_depth, so a sub-invert
                    // excursion is attenuated toward the invert only when the
                    // report instant falls strictly inside a routing span.
                    // DEPTH stays floored either way. (A point-in-time head
                    // was measured 2.175 ft off the interpolated series on a
                    // never-negative FV corpus deck — P5 task-2 finding.)
                    snap.nodes.head[ui] =
                        ctx_.options.report_signed_heads
                            ? ctx_.nodes.invert_elev[ui] + f1_rt * ctx_.nodes.old_depth[ui] +
                                  f_rt * (ctx_.nodes.head[ui] - ctx_.nodes.invert_elev[ui])
                            : ctx_.nodes.invert_elev[ui] + y;
                    snap.nodes.volume[ui] =
                        f1_rt * (reportedNodeVolume(i, ctx_.nodes.old_depth[ui],
                                                    ctx_.nodes.old_volume[ui]) +
                                 ctx_.nodes.old_held_volume[ui]) +
                        f_rt * (reportedNodeVolume(i, ctx_.nodes.depth[ui], ctx_.nodes.volume[ui]) +
                                ctx_.nodes.held_volume[ui]);
                    snap.nodes.lateral_inflow[ui] =
                        f1_rt * ctx_.nodes.old_lat_flow[ui] + f_rt * ctx_.nodes.lat_flow[ui];
                    snap.nodes.total_inflow[ui] =
                        f1_rt * ctx_.nodes.old_inflow[ui] + f_rt * ctx_.nodes.inflow[ui];
                }
            }
            snap.nodes.overflow = ctx_.nodes.overflow;

            // Link results — legacy link_getResults (link.c:693-720):
            // depth/flow/volume time-weighted between old and new; velocity
            // computed FROM the interpolated q and y (not interpolated
            // itself); capacity from the interpolated depth; pump flow snaps
            // to old/new across on/off transitions; direction applied last.
            {
                const int nL = ctx_.n_links();
                snap.links.flow.resize(static_cast<std::size_t>(nL));
                snap.links.depth.resize(static_cast<std::size_t>(nL));
                snap.links.volume.resize(static_cast<std::size_t>(nL));
                snap.links.velocity.resize(static_cast<std::size_t>(nL));
                snap.links.capacity.resize(static_cast<std::size_t>(nL));
                ensureXspCache();
                for (int j = 0; j < nL; ++j) {
                    auto uj = static_cast<std::size_t>(j);
                    double y = f1_rt * ctx_.links.old_depth[uj] + f_rt * ctx_.links.depth[uj];
                    double q = f1_rt * ctx_.links.old_flow[uj] + f_rt * ctx_.links.flow[uj];
                    double v = f1_rt * ctx_.links.old_volume[uj] + f_rt * ctx_.links.volume[uj];
                    double veloc = 0.0;
                    double cap = 0.0;

                    auto lt = ctx_.links.type[uj];
                    if (lt == LinkType::CONDUIT) {
                        const XSectParams& xs = xsp_cache_[uj];
                        const int cr = ctx_.link_subtypes.conduit_row(j);
                        const int nb =
                            (cr >= 0)
                                ? ctx_.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)]
                                : 1;
                        veloc = link::getVelocity(xs, q, y, nb);
                        cap = link::getCapacity(xs, y);
                    } else {
                        cap = ctx_.links.setting[uj];
                    }

                    // Pump on/off override (link.c:706-710): no time-weighting
                    // across a start/stop — snap to the nearer state's flow.
                    if (lt == LinkType::PUMP &&
                        ctx_.links.old_flow[uj] * ctx_.links.flow[uj] == 0.0) {
                        q = (f_rt >= f1_rt) ? ctx_.links.flow[uj] : ctx_.links.old_flow[uj];
                    }

                    // Apply link direction (matching legacy link_getResults)
                    int dir = ctx_.links.direction[uj];
                    snap.links.depth[uj] = y;
                    snap.links.flow[uj] = q * dir;
                    snap.links.velocity[uj] = veloc * dir;
                    snap.links.volume[uj] = v;
                    snap.links.capacity[uj] = cap;
                }
            }

            // When rpt_averages is enabled, the node/link snapshot arrays are
            // overwritten with time-step averages AFTER the display-unit
            // conversion below (the accumulators hold float32 DISPLAY values,
            // legacy output.c:72). The averaging machinery covers ONLY nodes
            // and links — legacy writes subcatchment results via
            // subcatch_getResults(j, f) unconditionally (output.c:479-490),
            // so the interpolated subcatch blocks below run in ALL modes.

            // Copy subcatchment state
            // Rainfall, infil, and evap all come from the most recent runoff
            // evaluation and are self-consistent. Using ctx_.subcatches.rainfall
            // (set during runoff) rather than querying the gage at report time
            // ensures rain and infil are time-aligned.
            snap.subcatch.rainfall = ctx_.subcatches.rainfall;
            snap.subcatch.evap = ctx_.subcatches.evap_loss;
            snap.subcatch.infil = ctx_.subcatches.infil_loss;
            snap.subcatch.runoff = ctx_.subcatches.runoff;
            snap.subcatch.gw_flow = ctx_.subcatches.gw_flow;

            // Legacy-parity reported losses on LID subcatchments. Legacy
            // (subcatch.c:740-744) reports rates averaged over the FULL
            // subcatchment area and includes the LID units' own losses:
            //   evapLoss  = Vevap / tStep / area   (Vevap includes LID evap)
            //   infilLoss = (Vinfil + VlidInfil) / tStep / area
            // This engine keeps evap_loss/infil_loss averaged over the
            // NON-LID area with the LID losses ledgered separately (see
            // accumulateRunoffMassBalance) — coherent internally, but the
            // reported value must be legacy's. Rebuild it here from the
            // non-LID rate and the LID units' last-step losses (per-step
            // depths over each unit's area; the last runoff step's span is
            // the divisor legacy used when it formed the rate).
            {
                const double land2ft2 = 1.0 / ucf::UCF(ucf::LANDAREA, ctx_.options);
                const double dt_last = (new_runoff_ms_ - old_runoff_ms_) / 1000.0;
                const auto& rsoa = runoff_.soa();
                std::vector<double> lid_evap_cfs, lid_infil_cfs;
                for (int t = 0; t < lid_.numGroups(); ++t) {
                    const auto& g = lid_.group(t);
                    for (int u = 0; u < g.count; ++u) {
                        auto uu = static_cast<std::size_t>(u);
                        int sc = g.subcatch_idx[uu];
                        if (sc < 0 || sc >= ctx_.n_subcatches() || dt_last <= 0.0)
                            continue;
                        if (lid_evap_cfs.empty()) {
                            auto un = static_cast<std::size_t>(ctx_.n_subcatches());
                            lid_evap_cfs.assign(un, 0.0);
                            lid_infil_cfs.assign(un, 0.0);
                        }
                        auto usc = static_cast<std::size_t>(sc);
                        lid_evap_cfs[usc] += g.evap_loss[uu] * g.area[uu] / dt_last;
                        lid_infil_cfs[usc] += g.infil_loss[uu] * g.area[uu] / dt_last;
                    }
                }
                for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    if (ctx_.subcatches.total_lid_area_ft2[ui] <= 0.0)
                        continue;
                    const double full_ft2 = ctx_.subcatches.area[ui] * land2ft2;
                    if (full_ft2 <= 0.0)
                        continue;
                    const double nonlid_ft2 = rsoa.area[ui];
                    const double ev = lid_evap_cfs.empty() ? 0.0 : lid_evap_cfs[ui];
                    const double in = lid_infil_cfs.empty() ? 0.0 : lid_infil_cfs[ui];
                    snap.subcatch.evap[ui] =
                        (ctx_.subcatches.evap_loss[ui] * nonlid_ft2 + ev) / full_ft2;
                    snap.subcatch.infil[ui] =
                        (ctx_.subcatches.infil_loss[ui] * nonlid_ft2 + in) / full_ft2;
                }
            }

            // Snow owns a separate accepted clock. Store it beside the SI
            // process samples so histories never label a runoff-boundary state
            // as if it were evaluated at the hydraulic report instant.
            if (surface::hasUebSnow(ctx_)) {
                snap.subcatch.snow_process.resize(ctx_.n_subcatches() *
                                                  SubcatchSnapshot::snow_process_count);
                for (int sc = 0; sc < ctx_.n_subcatches(); ++sc) {
                    const auto* c = &ctx_;
                    const auto* snow = &snow_.state();
#ifdef OPENSWMM_HAS_2D
                    if (const auto* source = completedSourceDriver();
                        source && source->snow().active() &&
                        source->clocks().groupForSubcatch(sc) >= 0) {
                        c = &source->context();
                        snow = &source->snow().state();
                    }
#endif
                    const auto row = surface::nativeSnowResults(*c, *snow, sc);
                    std::copy(row.begin(), row.end(),
                              snap.subcatch.snow_process.begin() + sc * row.size());
                }
            }

            // Frozen-ground slab state; a subcatchment without a row stays NaN.
            if (ctx_.frozen_ground.enabled()) {
                const auto& fg = ctx_.frozen_ground;
                snap.subcatch.frozen_ground.assign(static_cast<std::size_t>(ctx_.n_subcatches()) *
                                                       SubcatchSnapshot::frozen_ground_count,
                                                   std::numeric_limits<double>::quiet_NaN());
                for (std::size_t sc = 0; sc < fg.active.size(); ++sc)
                    if (fg.active[sc]) {
                        snap.subcatch.frozen_ground[sc * SubcatchSnapshot::frozen_ground_count] =
                            fg.frozen[sc];
                        snap.subcatch
                            .frozen_ground[sc * SubcatchSnapshot::frozen_ground_count + 1] =
                            fg.temperature[sc];
                    }
            }

            // Report subcatchment RUNOFF time-interpolated between the old/new
            // WET_STEP values, matching legacy subcatch_getResults (subcatch.c:865)
            // + output.c:323 which use f = (reportTime-OldRunoffTime)/span. The
            // routing lateral inflow already applies this interpolation; the .out
            // column previously used the raw constant new value, so the reported
            // runoff stepped instead of ramping within a WET_STEP. This is
            // OUTPUT-ONLY (the applied routing inflow is unchanged). Legacy also
            // zeroes runoff below MIN_RUNOFF * area_ft2. Runs in ALL report
            // modes — the averages machinery covers only nodes/links; legacy
            // interpolates subcatchments unconditionally (output.c:479-490).
            {
                constexpr double MIN_RUNOFF = 2.31481e-8; // ft/s (legacy consts.h)
                // Weight at the REPORT instant (legacy output.c:593):
                // f = (reportTime - OldRunoffTime)/(NewRunoffTime - OldRunoffTime).
                // PARITY: formed entirely in the MILLISECOND clock domain —
                // next_report_ms is the legacy report grid (ms) and the
                // runoff clock ms mirrors accumulate with the legacy ops.
                // No [0,1] clamp (legacy has none; the runoff window brackets
                // the report time).
                const double span = new_runoff_ms_ - old_runoff_ms_;
                double f = (span > 0.0) ? (ctx_.next_report_ms - old_runoff_ms_) / span : 1.0;
                const double f1 = 1.0 - f;
                const double land2ft2 = 1.0 / ucf::UCF(ucf::LANDAREA, ctx_.options);
                for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    double ro =
                        f1 * ctx_.subcatches.old_runoff[ui] + f * ctx_.subcatches.runoff[ui];
                    // Legacy adds the interpolated LID drain to reported
                    // runoff BEFORE the MIN_RUNOFF cutoff, gated on
                    // lidArea > 0 (subcatch.c:897-905).
                    if (ctx_.subcatches.total_lid_area_ft2[ui] > 0.0)
                        ro += f1 * ctx_.subcatches.old_lid_drain_flow[ui] +
                              f * ctx_.subcatches.lid_drain_flow[ui];
                    if (ro < MIN_RUNOFF * (ctx_.subcatches.area[ui] * land2ft2))
                        ro = 0.0;
                    snap.subcatch.runoff[ui] = ro;
                    // Legacy interpolates GW flow on the same runoff-clock
                    // weight (subcatch.c:909-910); the raw copy above only
                    // sized the array.
                    // subcatch.c:912 interpolates the RATE, then multiplies
                    // by the subcatchment area (same op order as the routing
                    // inflow above).
                    {
                        const double a_ft2 =
                            ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
                        const double r_new = (ui < groundwater_.state().gw_flow.size())
                                                 ? groundwater_.state().gw_flow[ui]
                                                 : 0.0;
                        const double r_old = (ui < old_gw_rate_.size()) ? old_gw_rate_[ui] : 0.0;
                        snap.subcatch.gw_flow[ui] = (f1 * r_old + f * r_new) * a_ft2;
                    }
                }
            }

            // GW elevation and soil moisture (matching legacy subcatch_getResults):
            //   gw_elev   = (bottomElev + lowerDepth) * UCF(LENGTH)
            //   soil_moist = theta (upper zone moisture content)
            {
                const int nS = ctx_.n_subcatches();
                snap.subcatch.gw_elev.resize(static_cast<std::size_t>(nS), 0.0);
                snap.subcatch.soil_moist.resize(static_cast<std::size_t>(nS), 0.0);
                const auto& gw = groundwater_.state();
                for (int s = 0; s < nS; ++s) {
                    auto us = static_cast<std::size_t>(s);
                    int aq = ctx_.subcatches.gw_aquifer[us];
                    if (aq >= 0) {
                        // legacy subcatch_getResults: (lowerDepth + bottomElev)
                        // with both in ft (the row's Ebot when given).
                        snap.subcatch.gw_elev[us] = gw.bottom_elev[us] + gw.lower_depth[us];
                        snap.subcatch.soil_moist[us] = gw.theta[us];
                    }
                }
            }

            // Per-subcatch snow depth: legacy interpolates oldSnowDepth/
            // newSnowDepth to the report instant on the runoff-clock weight
            // (subcatch.c:888-890) — in ALL report modes. The per-step SWE
            // recompute now lives in stepRunoff (ctx_.subcatches.snow_depth).
            {
                const int nS = ctx_.n_subcatches();
                snap.subcatch.snow_depth.resize(static_cast<std::size_t>(nS), 0.0);
                const double span = new_runoff_ms_ - old_runoff_ms_;
                const double f = (span > 0.0) ? (ctx_.next_report_ms - old_runoff_ms_) / span : 1.0;
                const double f1 = 1.0 - f;
                for (int s = 0; s < nS; ++s) {
                    auto us = static_cast<std::size_t>(s);
                    snap.subcatch.snow_depth[us] = f1 * ctx_.subcatches.old_snow_depth[us] +
                                                   f * ctx_.subcatches.snow_depth[us];
                }
            }

            // System-level results.
            //
            // Legacy assigns SYS_TEMPERATURE and SYS_PET at the END of
            // output_saveSubcatchResults, and that function is called only
            // behind `if (Nobjects[SUBCATCH] > 0)` (output.c:489-490). On a
            // deck with NO subcatchments both therefore stay at the
            // zero-initialised value of SysResults — regardless of the
            // temperature data or the unit system. Reproducing that is not
            // cosmetic: on an SI model this engine correctly converts its
            // 0 degF to -17.78 degC, which is a defensible number and a parity
            // failure on every period (extran-family and other pipe-only decks
            // are exactly this shape).
            const bool has_subcatchments = ctx_.n_subcatches() > 0;
            snap.has_subcatchments = has_subcatchments;
            snap.sys_temperature = has_subcatchments ? ctx_.climate_state.temperature : 0.0;

            // The subcatchment-derived system results (rainfall, snow depth,
            // evap, infil, runoff) are computed AFTER the unit-conversion
            // boundary from the reported per-subcatch float32 values — see the
            // legacy-REAL4 accumulation block below. Zero them here so a deck
            // with no subcatchments writes legacy's zero-initialised
            // SysResults and the conversion boundary scales inert values.
            snap.sys_rainfall = 0.0;
            snap.sys_snow_depth = 0.0;
            snap.sys_evap = 0.0;
            snap.sys_infil = 0.0;
            snap.sys_runoff = 0.0;
            snap.sys_pet = has_subcatchments ? ctx_.climate_state.evap_rate : 0.0;

            snap.sys_dw_inflow = ctx_.mass_balance.step_dw_inflow;
            snap.sys_gw_inflow = ctx_.mass_balance.step_gw_inflow;
            snap.sys_ii_inflow = ctx_.mass_balance.step_rdii_inflow;
            snap.sys_ext_inflow = ctx_.mass_balance.step_ext_inflow;
            snap.sys_flooding = ctx_.mass_balance.step_flooding;
            snap.sys_outflow = ctx_.mass_balance.step_outflow;

            // Total storage volume — the SUM OF THE REPORTED node and link
            // volumes, not of the raw end-of-step state. Legacy accumulates
            // SYS_STORAGE from the routing-time-INTERPOLATED NodeResults /
            // LinkResults it is writing (output.c:667, 700), in a REAL4
            // accumulator (element-by-element float rounding). Summing the
            // un-interpolated ctx state diverged from the per-element output
            // during transients (deadend repro: 1.0127 vs 1.0046 at period 0)
            // even though every element cell matched. snap.nodes/links.volume
            // are internal-unit; legacy accumulates display-unit REAL4 —
            // convert per element before the float add, then return to
            // internal units (convertSnapshotToDisplay scales sys_storage).
            {
                const double vol_ucf =
                    ucf::Ucf[ucf::VOLUME]
                            [ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units))];
                float tot_store = 0.0f;
                if (ctx_.options.rpt_averages) {
                    // Averages mode: legacy output_saveAvgResults sums the
                    // RAW end-of-step volumes over ALL nodes then ALL links
                    // (output.c:926-948, Node/Link newVolume), not the
                    // averaged or interpolated report values.
                    for (int j = 0; j < ctx_.n_nodes(); ++j)
                        tot_store += static_cast<float>(reportedNodeVolume(j) * vol_ucf);
                    for (std::size_t uj = 0; uj < ctx_.links.volume.size(); ++uj)
                        tot_store += static_cast<float>(ctx_.links.volume[uj] * vol_ucf);
                } else {
                    for (std::size_t uj = 0; uj < snap.nodes.volume.size(); ++uj)
                        tot_store += static_cast<float>(snap.nodes.volume[uj] * vol_ucf);
                    for (std::size_t uj = 0; uj < snap.links.volume.size(); ++uj)
                        tot_store += static_cast<float>(snap.links.volume[uj] * vol_ucf);
                }
                snap.sys_storage = static_cast<double>(tot_store) / vol_ucf;
            }

            // 2D surface routing state (deep-copied; empty when 2D inactive,
            // and Default2DOutputPlugin::update() short-circuits on
            // surface_tri_count == 0). The render fields refresh on the
            // REPORT_STEP grid; bring them up to date first for the case where
            // the report instant does not land on a co-advance batch boundary.
#ifdef OPENSWMM_HAS_2D
            if (surface_router_.isActive() &&
                (!checkpoint_output_ || !checkpoint_enabled_ || surface_output_plugin_)) {
                // Close any pending (COUPLING_SYNC-batched) 2D window first
                // so the report-time blend brackets the report instant; a
                // no-op under default per-routing-step coupling.
                // The private binary-only restart profile has no mesh writer:
                // leave its accepted source/batch schedule unchanged.
                if (!checkpoint_surface_output_ || !checkpoint_enabled_)
                    surface_router_.flushPendingBatch(ctx_);
                surface_router_.refreshRenderFieldsIfStale();
            }
#endif
            fillSurfaceSnapshot(snap);

            // Single conversion boundary: convert the 1D snapshot to project
            // display units once here so all output plugins consume display
            // data directly (2D surface_* fields stay SI-native, untouched).
            const auto du = ucf::DisplayUnits::from(ctx_.options);
            convertSnapshotToDisplay(snap, du);

            // Averages mode: overwrite node/link arrays with the float32
            // display-unit averages (legacy output_saveAvgResults). Must be
            // after the conversion boundary — the accumulators already hold
            // display values.
            if (ctx_.options.rpt_averages) {
                applyAvgResults(snap);
            }

            // Reproduce legacy node_getResults() NODE_HEAD bit-for-bit (node.c:484-486):
            //   x[NODE_DEPTH] = (float)(depth_disp);
            //   x[NODE_HEAD]  = x[NODE_DEPTH] + (float)(invertElev * UCF(LENGTH));
            // i.e. head = f32( f32(depth_disp) + f32(invert_disp) ): two SEPARATELY
            // float32-rounded terms summed in float arithmetic (double-rounded depth).
            // Our routed head double is the more-accurate single-rounded
            // f32(invert+depth); that differs from legacy by +/-1 ULP on ~15% of rows.
            // This is an OUTPUT-ONLY rewrite of snap.nodes.head: it touches neither
            // ctx_.nodes.head nor depth/flow/volume, so routing parity is preserved.
            // Term-by-term (not via head-depth subtraction) so it is exact in every
            // unit system, including SI where du.length != 1.0. Skipped under
            // rpt_averages (that path averages the double head; legacy averages the
            // per-step float32 head — a separate concern from this 1-ULP instant bug).
            // Skipped under REPORT_SIGNED_HEADS (issue #156 O-6): the parity
            // rewrite derives head from the FLOORED depth, which is exactly
            // what the option exists to bypass.
            if (!ctx_.options.rpt_averages && !ctx_.options.report_signed_heads) {
                const std::size_t nn =
                    std::min<std::size_t>(snap.nodes.head.size(), snap.nodes.depth.size());
                for (std::size_t i = 0; i < nn; ++i) {
                    const float depth_f32 = static_cast<float>(snap.nodes.depth[i]);
                    const float invert_f32 =
                        static_cast<float>(ctx_.nodes.invert_elev[i] * du.length);
                    snap.nodes.head[i] = static_cast<double>(depth_f32 + invert_f32);
                }
            }

            // Legacy-parity subcatchment RAINFALL: legacy reports the gage's
            // report-time rainfall (gage_setReportRainfall at the report
            // instant, output.c:587-590; subcatch.c:853-855) in the gage's
            // NATIVE intensity units with no UCF applied. Overwrite the
            // display-converted runoff-step rainfall AFTER the unit-conversion
            // boundary so the value reaches the writer exactly as legacy's —
            // no internal-unit round trip.
            {
                const int nG = ctx_.n_gages();
                std::vector<double> gage_report(static_cast<std::size_t>(nG), 0.0);
                for (int g = 0; g < nG; ++g)
                    gage_report[static_cast<std::size_t>(g)] =
                        gage::getReportRainfall(ctx_, g, report_date);
                const std::size_t nS = snap.subcatch.rainfall.size();
                for (std::size_t s = 0; s < nS; ++s) {
                    int g = ctx_.subcatches.gage[s];
                    snap.subcatch.rainfall[s] =
                        (g >= 0 && g < nG) ? gage_report[static_cast<std::size_t>(g)] : 0.0;
                }
            }

            // Legacy-parity subcatchment-derived system results. Legacy
            // accumulates SysResults (a REAL4 array) from the REPORTED
            // per-subcatch float32 display-unit values as it writes them
            // (output.c:596-630): SYS_RUNOFF is a plain float sum of
            // SUBCATCH_RUNOFF, the others are area-weighted with a REAL4
            // running totalArea and divided in float at the end. Summing the
            // raw double state diverged three ways: no report-time
            // interpolation, no MIN_RUNOFF zeroing (an LID draining to
            // pervious keeps a sub-threshold trickle alive that legacy
            // reports as 0.0 system runoff for the rest of the run), and
            // double instead of float32 rounding. The writer's SYS_INFLOW
            // (reader name TOTAL_LATFLOW) is a float sum that includes
            // SYS_RUNOFF, so it inherits this fix. Placed after the
            // conversion boundary (and after the gage report-rainfall
            // overwrite) so the accumulation sees exactly the float32 values
            // the writer emits; ctx_.subcatches.area is already in display
            // land-area units (legacy's Subcatch[j].area * UCF(LANDAREA)).
            if (has_subcatchments) {
                float total_area = 0.0f;
                float a_rain = 0.0f, a_snow = 0.0f, a_evap = 0.0f;
                float a_infil = 0.0f, a_runoff = 0.0f;
                const auto& gw = groundwater_.state();
                // legacy's area operand here is a ROUND TRIP, not the authored
                // number: [SUBCATCHMENTS] stores `area = x[3] / UCF(LANDAREA)`
                // (subcatch.c:197) and output_saveSubcatchResults multiplies it
                // straight back, `area = Subcatch[j].area * UCF(LANDAREA)`
                // (output.c:608). Division then multiplication in double is not
                // the identity, and this engine keeps the authored value, so
                // the two operands differed in the last place — enough to tip
                // the float32 rounding of `reported * area` by one ulp and put
                // the area-weighted system rows one ulp out. usgs-5-pollutants
                // read 0.63000005 of system rainfall where legacy reads 0.63,
                // on a deck where every subcatchment sees the same gage.
                const double ucf_land = ucf::UCF(ucf::LANDAREA, ctx_.options);
                for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    const double area = (ctx_.subcatches.area[ui] / ucf_land) * ucf_land;
                    total_area += static_cast<float>(area);
                    a_rain +=
                        static_cast<float>(static_cast<float>(snap.subcatch.rainfall[ui]) * area);
                    a_snow +=
                        static_cast<float>(static_cast<float>(snap.subcatch.snow_depth[ui]) * area);
                    a_evap += static_cast<float>(static_cast<float>(snap.subcatch.evap[ui]) * area);
                    // Legacy adds GW evaporation un-rounded (output.c:616-617):
                    // SYS_EVAP += (REAL4)(gw->evapLoss * UCF(EVAPRATE) * area)
                    if (ctx_.subcatches.gw_aquifer[ui] >= 0 && ui < gw.upper_evap.size()) {
                        a_evap += static_cast<float>((gw.upper_evap[ui] + gw.lower_evap[ui]) *
                                                     du.evaprate * area);
                    }
                    a_infil +=
                        static_cast<float>(static_cast<float>(snap.subcatch.infil[ui]) * area);
                    a_runoff += static_cast<float>(snap.subcatch.runoff[ui]);
                }
                if (total_area > 0.0) {
                    a_evap /= total_area;
                    a_rain /= total_area;
                    a_snow /= total_area;
                    a_infil /= total_area;
                }
                snap.sys_rainfall = static_cast<double>(a_rain);
                snap.sys_snow_depth = static_cast<double>(a_snow);
                snap.sys_evap = static_cast<double>(a_evap);
                snap.sys_infil = static_cast<double>(a_infil);
                snap.sys_runoff = static_cast<double>(a_runoff);
            }

            // ---------------------------------------------------------------
            // Pollutant concentrations.
            //
            // These three vectors are what DefaultOutputPlugin (binary .out)
            // and GeoPackageOutputPlugin write into their pollutant columns.
            // NOTHING populated them: both readers guard with
            // `qi < size()` and fall back to 0.0, so every pollutant column
            // in every .out file was written as ZERO while the header
            // advertised the column count and unit codes. The engine's own
            // state was correct throughout (nodes.conc / links.conc carry
            // the routed values, which is why the transport gates — all of
            // which read the arrays directly — never saw it).
            //
            // Interpolation matches the neighbouring fields AND legacy:
            //   node.c:502    z = f1*oldQual[p] + wt*newQual[p]
            //   link.c:724    c = f1*oldQual[p] + f *newQual[p]
            //   subcatch.c:929-930  runoff == 0 ? 0 : f1*old + wt*new
            // Concentrations are already in user units (no UCF applies).
            // IGNORE_QUALITY leaves the vectors EMPTY, which is also what
            // the writer wants (it sets n_polluts_ = 0 in that mode).
            //
            // A2b: the reported block is (pollutants, then water age when
            // enabled) — see ctx_.reported_species_names. TWO strides are in
            // play and must not be confused (lessons 14/15): the SOURCE
            // arrays are np-strided (nodes.conc etc.), the REPORTED arrays
            // are nr-strided. Age converts SECONDS → HOURS here, the unit
            // the plan reports it in (§1).
            if (!ctx_.options.ignore_quality && ctx_.n_reported_species() > 0) {
                const auto np_s = static_cast<std::size_t>(ctx_.n_pollutants());
                const auto nr_s = static_cast<std::size_t>(ctx_.n_reported_species());
                const auto nN_s = static_cast<std::size_t>(ctx_.n_nodes());
                const auto nL_s = static_cast<std::size_t>(ctx_.n_links());
                const auto nS_s = static_cast<std::size_t>(ctx_.n_subcatches());
                const bool age_col = ctx_.options.water_age && nr_s > np_s;
                // H1: temperature is the trailing column, after age when
                // both are on. Its index is derived from the SAME toggle
                // that built reported_species_names, so the two cannot
                // disagree without the species-name gate catching it.
                const bool temp_col = ctx_.options.heat_transport;
                const std::size_t temp_i = np_s + (ctx_.options.water_age ? 1u : 0u);
                // E1: reactions-component species trail the reserved rows
                // (see the reported list built in open()). msx_*_conc are
                // [element * nm + m]; the guard on size() covers a deck
                // whose binding never sized them (no engine ran reactions).
                const auto& rx = ctx_.reactions;
                const auto unm = static_cast<std::size_t>(rx.n_species() > 0 ? rx.n_species() : 0);
                const std::size_t msx_i0 = temp_i + (ctx_.options.heat_transport ? 1u : 0u);
                constexpr double kSecPerHour = 3600.0;
                // Reported-depth threshold for "this element holds water".
                // Deliberately tiny: the intent is to exclude elements the
                // report itself shows as empty, not to impose a physical
                // wetting depth.
                constexpr double kDryReportDepth = 1.0e-9;

                snap.node_quality.assign(nN_s * nr_s, 0.0);
                for (std::size_t n = 0; n < nN_s; ++n) {
                    for (std::size_t p = 0; p < np_s; ++p) {
                        const std::size_t src = n * np_s + p;
                        if (src < ctx_.nodes.conc.size() && src < ctx_.nodes.conc_old.size())
                            snap.node_quality[n * nr_s + p] =
                                f1_rt * ctx_.nodes.conc_old[src] + f_rt * ctx_.nodes.conc[src];
                    }
                    // Age is a published state (already the step's value),
                    // so it takes no old/new interpolation — there is no
                    // node_age_old to weight against.
                    //
                    // DRY-ELEMENT MASK (A2b carry c). An element with no
                    // water still ages in the STATE — it has to, or a
                    // refilling pipe would jump discontinuously and a
                    // hotstart would lose the age it must restore — but
                    // REPORTING that age is nonsense: validation saw links
                    // publish exactly 6.000000 h of age on water that never
                    // existed. The mask lives at the report boundary only,
                    // keyed on the element's own REPORTED depth, so the
                    // record is internally consistent (a reader seeing
                    // depth 0 sees age 0) and the state is untouched. Same
                    // shape as legacy's washoff runoff gate
                    // (subcatch.c:929), which reports 0 rather than a
                    // residual concentration.
                    //
                    // Keyed on DEPTH, not reported volume: legacy maps a
                    // junction's reported volume to 0 by convention, so a
                    // volume test would mask every junction age in the
                    // model.
                    if (age_col && n < ctx_.water_age_state.node_age.size()) {
                        const bool wet =
                            (n < snap.nodes.depth.size() && snap.nodes.depth[n] > kDryReportDepth);
                        snap.node_quality[n * nr_s + np_s] =
                            wet ? ctx_.water_age_state.node_age[n] / kSecPerHour : 0.0;
                    }
                    // H1 temperature. NOTE THE OPPOSITE CALL from age above,
                    // and it is deliberate: there is NO dry-element mask on
                    // temperature. The age mask can write 0 because zero age
                    // is unambiguous — no water has ever been 0 h old and
                    // present. Zero DEGREES is an ordinary temperature, so a
                    // mask here would publish "freezing" for "empty" and a
                    // reader could not tell the two apart. Reporting the
                    // carried state is the lesser of the two wrongs; it is
                    // recorded as a convention rather than defended as
                    // correct, and the honest fix is a per-column no-data
                    // convention the .out format does not currently have.
                    if (temp_col && n < ctx_.heat_state.node_temp.size())
                        snap.node_quality[n * nr_s + temp_i] = ctx_.heat_state.node_temp[n];
                    // E1: MSX species — the published element state, as a
                    // pollutant column. No old/new blend (there is no
                    // msx_node_conc_old) and no dry mask (pollutants carry
                    // none either: a residual concentration is reported).
                    for (std::size_t r = 0; r < rx.reported_species.size(); ++r) {
                        const auto m = static_cast<std::size_t>(rx.reported_species[r]);
                        const std::size_t src = n * unm + m;
                        if (src < rx.msx_node_conc.size())
                            snap.node_quality[n * nr_s + msx_i0 + r] = rx.msx_node_conc[src];
                    }
                }

                snap.link_quality.assign(nL_s * nr_s, 0.0);
                for (std::size_t l = 0; l < nL_s; ++l) {
                    for (std::size_t p = 0; p < np_s; ++p) {
                        const std::size_t src = l * np_s + p;
                        if (src < ctx_.links.conc.size() && src < ctx_.links.conc_old.size())
                            snap.link_quality[l * nr_s + p] =
                                f1_rt * ctx_.links.conc_old[src] + f_rt * ctx_.links.conc[src];
                    }
                    // Dry-element mask — see the node comment above, but note
                    // the test differs, and has to. A node reports depth 0
                    // when empty; a LINK never does, because the dynamic-wave
                    // router floors a dry conduit at FUDGE (1e-4 ft). That is
                    // 1e5 times any "tiny" depth threshold, so a depth test
                    // cannot fire on the very case this mask exists for —
                    // measured on the bone-dry gate deck: depth
                    // 9.99999975e-05 and age 6.166667 h, the original defect
                    // untouched.
                    //
                    // Links therefore key on VOLUME (the field that IS
                    // meaningful for them — the inverse of the node trap),
                    // against the volume the quality subsystem itself calls
                    // empty. Read from INTERNAL state so the comparison is
                    // unit-safe: snap volumes are in user units, ZERO_VOLUME
                    // is ft3. Using the transport's own criterion means the
                    // age is reported exactly when the age was routed.
                    //
                    // ...OR the link is CONVEYING water. A pump, orifice or
                    // weir stores nothing — volume is 0 by construction — but
                    // it carries flow, and its link_age is its upstream
                    // node's age, which is a real number a user wants
                    // (measured: pump 0.124060 h against node J1's 0.124060).
                    // A volume-only test would blank the age of every
                    // regulator in every model, which is the node trap again
                    // with the fields exchanged. An idle regulator has
                    // neither volume nor flow and is still masked.
                    if (age_col && l < ctx_.water_age_state.link_age.size()) {
                        const bool holds = (l < ctx_.links.volume.size() &&
                                            ctx_.links.volume[l] > quality::ZERO_VOLUME);
                        const bool conveys = (l < ctx_.links.flow.size() &&
                                              std::fabs(ctx_.links.flow[l]) > constants::TINY);
                        const bool wet = holds || conveys;
                        snap.link_quality[l * nr_s + np_s] =
                            wet ? ctx_.water_age_state.link_age[l] / kSecPerHour : 0.0;
                    }
                    // H1 temperature — unmasked, for the reason given in the
                    // node loop (0 degC is a real temperature, so it cannot
                    // double as "no water").
                    if (temp_col && l < ctx_.heat_state.link_temp.size())
                        snap.link_quality[l * nr_s + temp_i] = ctx_.heat_state.link_temp[l];
                    // E1: MSX species — see the node loop.
                    for (std::size_t r = 0; r < rx.reported_species.size(); ++r) {
                        const auto m = static_cast<std::size_t>(rx.reported_species[r]);
                        const std::size_t src = l * unm + m;
                        if (src < rx.msx_link_conc.size())
                            snap.link_quality[l * nr_s + msx_i0 + r] = rx.msx_link_conc[src];
                    }
                }

                // Subcatchment washoff carries legacy's runoff gate: a
                // subcatchment with no runoff reports 0, not its residual
                // concentration (subcatch.c:929). A3 landed the watershed
                // age states, so the age column below now reports the age of
                // the water being shed rather than the placeholder 0 this
                // comment used to promise.
                snap.subcatch_quality.assign(nS_s * nr_s, 0.0);
                // The washoff blend below rides the RUNOFF clock, not the
                // routing clock. legacy keeps two separate report weights —
                // output_saveSubcatchResults forms
                //   f = (reportTime - OldRunoffTime)/(NewRunoffTime - OldRunoffTime)
                // (output.c:593) and hands it to subcatch_getResults, while
                // output_saveNodeResults forms its own from the ROUTING
                // times. This block used the routing weight (f_rt), which
                // inside a 15-minute runoff step sits near 1 on every routing
                // step, so the reported concentration was essentially the new
                // value every period instead of sweeping old -> new across
                // the runoff step. greenroofs' subcatchment 9 published 1983
                // mg/L of TSS on the first wet period where legacy publishes
                // 92, then decayed ~3.5x per period against legacy's ~0.85 —
                // a front-loaded first flush that never happened. The mass
                // was never affected, which is why the deck's washoff total
                // matched legacy exactly while its time series did not.
                const double ro_span_q = new_runoff_ms_ - old_runoff_ms_;
                const double f_ro_q =
                    (ro_span_q > 0.0) ? (ctx_.next_report_ms - old_runoff_ms_) / ro_span_q : 1.0;
                const double f1_ro_q = 1.0 - f_ro_q;
                for (std::size_t s = 0; s < nS_s; ++s) {
                    // H5a temperature — written BEFORE the runoff gate, and
                    // unmasked, exactly as the node and link loops above do.
                    //
                    // Until 2026-08-22 there was no writer here at all: the
                    // age row below had one and temperature did not, so
                    // subcatch_quality kept the assign(…, 0.0) and the output
                    // plugin faithfully wrote the zero. Measured on
                    // tests/parity/transport/heat_parity.inp — nodes and links
                    // carried −4.147…17.66 °C while every subcatchment read
                    // exactly 0.0 for the whole run. The column existed in the
                    // header the whole time, which is why a column-presence
                    // check passed over it.
                    //
                    // It is OUTSIDE the has_runoff gate on purpose, and that
                    // is a deliberate divergence from the age column beside
                    // it. Age is gated because legacy's washoff convention
                    // says a subcatchment producing nothing reports nothing.
                    // Temperature cannot use that convention: 0 °C is a real
                    // temperature and cannot double as "no water" — the same
                    // reasoning H1 applied at nodes and links. D-H5c exists
                    // precisely so the dry-element value is the deck's choice
                    // (HOLD | AIR | DEFAULT) rather than an accident, so the
                    // state carries a meaningful number when dry and blanking
                    // it here would throw that away.
                    if (temp_col && s < ctx_.heat_state.subcatch_runoff_temp.size())
                        snap.subcatch_quality[s * nr_s + temp_i] =
                            ctx_.heat_state.subcatch_runoff_temp[s];

                    // The gate is legacy's OWN reported runoff — the one
                    // interpolated onto the report instant, with the LID
                    // drain added and the MIN_RUNOFF * area cutoff applied
                    // (subcatch.c:894-905, then :927-931 `if (runoff ==
                    // 0.0) z = 0.0`). Testing the raw NEW state instead let
                    // a subcatchment whose reported runoff had been zeroed
                    // publish a washoff concentration anyway: every EMC
                    // deck reported its full concentration at period 0,
                    // where legacy reports 0 because no water has left yet.
                    const bool has_runoff =
                        (s < snap.subcatch.runoff.size() && snap.subcatch.runoff[s] != 0.0);
                    if (!has_runoff)
                        continue;
                    for (std::size_t p = 0; p < np_s; ++p) {
                        const std::size_t src = s * np_s + p;
                        if (src < ctx_.subcatches.conc.size() &&
                            src < ctx_.subcatches.conc_old.size())
                            snap.subcatch_quality[s * nr_s + p] =
                                f1_ro_q * ctx_.subcatches.conc_old[src] +
                                f_ro_q * ctx_.subcatches.conc[src];
                    }
                    // E1: BW-MSX washoff concentration, blended on the
                    // runoff clock exactly like the pollutant rows above and
                    // inside the same has_runoff gate. Decks without
                    // [BUILDUP]/[WASHOFF] rows for MSX species leave the
                    // arrays empty and the column reads 0.
                    for (std::size_t r = 0; r < rx.reported_species.size(); ++r) {
                        const auto m = static_cast<std::size_t>(rx.reported_species[r]);
                        const std::size_t src = s * unm + m;
                        if (src < rx.surface.washoff_conc.size() &&
                            src < rx.surface.washoff_conc_old.size())
                            snap.subcatch_quality[s * nr_s + msx_i0 + r] =
                                f1_ro_q * rx.surface.washoff_conc_old[src] +
                                f_ro_q * rx.surface.washoff_conc[src];
                    }
                    // A3 retires the placeholder that reported 0 here: the
                    // subcatchment now publishes the age of the water it is
                    // shedding, in HOURS like every other age column. Gated
                    // on has_runoff above, which is legacy's own washoff
                    // convention — a subcatchment producing nothing reports
                    // nothing rather than the age of a puddle it is keeping.
                    if (age_col && s < ctx_.water_age_state.subcatch_runoff_age.size())
                        snap.subcatch_quality[s * nr_s + np_s] =
                            ctx_.water_age_state.subcatch_runoff_age[s] / kSecPerHour;
                }
            }

            // Attach name table pointers (valid for lifetime of ctx_)
            snap.node_ids = &ctx_.node_names.names();
            snap.link_ids = &ctx_.link_names.names();
            snap.subcatch_ids = &ctx_.subcatch_names.names();
            snap.gage_ids = &ctx_.gage_names.names();
            snap.pollut_names = &ctx_.reported_species_names;

            io_thread_.post(std::move(snap));
        }
#ifdef OPENSWMM_HAS_2D
        else if (surface_router_.isActive() &&
                 ((surface_output_plugin_ != nullptr && !plugins_.empty()) ||
                  (split_ && split_->role == SWMM_SPLIT_SURFACE && split_->report_flush))) {
            // 2D output is configured but the 1D binary .out is not being saved
            // (no .out path → no 1D output writer registered). Post a snapshot
            // carrying only the surface state so the 2D HDF5 still writes. The
            // 1D writers are absent in this mode, so the empty 1D arrays are
            // never consumed; DefaultReportPlugin::update() is a no-op.
            if (!checkpoint_surface_output_ || !checkpoint_enabled_)
                surface_router_.flushPendingBatch(ctx_);
            surface_router_.refreshRenderFieldsIfStale();
            // A split network saving binary results retains the native report
            // flush even when its surface peer has no mesh writer.
            if (surface_output_plugin_ != nullptr) {
                SimulationSnapshot snap;
                snap.sim_time = report_date;
                fillSurfaceSnapshot(snap);
                io_thread_.post(std::move(snap));
            }
        }

        // Flush the 1D ROM quantile CSV row for every active node. Deviation
        // form: quantiles are natively anchored to the deterministic DynWave
        // head (reconstruction = h_det + P*delta_a, clamped at the node
        // invert), so q05/q50/q95 are written directly — no manual
        // re-anchoring. Quantiles were already computed above; reuse them.
        if (rom1d_ && rom1d_->is_ready()) refreshRom1dBandFlags();
        if (rom1d_ && rom1d_->is_ready() && rom1d_csv_.is_open()) {
            const int n_active = static_cast<int>(rom1d_active_map_.size());
            for (int ai = 0; ai < n_active; ++ai) {
                const auto ui  = static_cast<std::size_t>(rom1d_active_map_[static_cast<std::size_t>(ai)]);
                const auto uai = static_cast<std::size_t>(ai);
                rom1d_csv_ << ctx_.current_time                              << ','
                           << ctx_.node_names.name_of(static_cast<int>(ui))  << ','
                           << rom1d_->q05[uai]                               << ','
                           << rom1d_->q50[uai]                               << ','
                           << rom1d_->q95[uai]                               << ','
                           << rom1dBandFlagName(uai < rom1d_flag_.size() ? rom1d_flag_[uai] : 0) << '\n';
            }
        }

        // PR 13b / H6: WQ decay-rate band for every node x configured
        // pollutant, anchored on the concentration at the START of this
        // report interval; then roll the anchor forward. NOT nested under
        // the ROM condition -- the WQ layer runs without any ROM.
        if (wq_unc_active_ && wq_csv_.is_open()) {
            const int    n_nodes        = ctx_.nodes.count();
            const int    n_polluts      = ctx_.n_pollutants();
            const double report_dt_days = ctx_.options.report_step / 86400.0;
            constexpr int kWqMembers = 50;
            if (wq_conc_prev_.size() != ctx_.nodes.conc.size())
                wq_conc_prev_ = ctx_.nodes.conc;   // defensive: layout changed under us
            for (int i = 0; i < n_nodes; ++i) {
                const auto ui = static_cast<std::size_t>(i);
                const double* conc_prev = wq_conc_prev_.data() + ui * static_cast<std::size_t>(n_polluts);
                for (std::size_t s = 0; s < wq_pollut_indices_.size(); ++s) {
                    const int p = wq_pollut_indices_[s];
                    if (p < 0 || p >= n_polluts) continue;   // unresolved name, warned at init
                    wq_bounds_.decay_pert = wq_pollut_perturbations_[s];
                    wq_bounds_.dist       = wq_pollut_dists_[s];
                    // Units: QualityHandler stores Kdecay in 1/s (upstream
                    // KD1, as legacy landuse.c does: /SECperDAY at parse),
                    // and the band pairs a per-day rate with dt in days.
                    // Before the 2026-10 rebase this line stored 1/day and
                    // read it unconverted; dropping the factor shrinks every
                    // band 86,400x.
                    // EngineWQUncertaintyContent.RealLoadGivesOrderedNonZeroBands
                    // pins the physical width and fails if this drifts.
                    const double k_per_day =
                        ctx_.pollutants.k_decay[static_cast<std::size_t>(p)]
                        * constants::SEC_PER_DAY;
                    const auto b = wq_bounds_.compute(conc_prev[p], k_per_day,
                                                      report_dt_days, kWqMembers);
                    wq_csv_ << ctx_.current_time                 << ','
                            << ctx_.node_names.name_of(i)        << ','
                            << ctx_.pollutant_names.name_of(p)   << ','
                            << b.q05 << ',' << b.q50 << ',' << b.q95 << '\n';
                }
            }
            wq_conc_prev_ = ctx_.nodes.conc;
        }
#endif
        hydraulics::TimestepController::reset_output_timer(ctx_);
    }
}

void SWMMEngine::fillSurfaceSnapshot(SimulationSnapshot& snap) const noexcept {
#ifdef OPENSWMM_HAS_2D
    if (!surface_router_.isActive())
        return;
    surface_router_.ensureHostSurface(
        twoD::ISurfaceSolver::kHostAll); // the report reads everything
    const auto& st = surface_router_.state();
    const auto& msh = surface_router_.mesh();
    snap.surface_tri_count = msh.n_triangles();
    snap.surface_vert_count = msh.n_vertices();
    snap.surface_quad_count = msh.n_quads();
    snap.surface_edge_stride = msh.edge_stride();
    if (snap.surface_quad_count > 0)
        snap.surface_cell_nv = msh.cell_nv;
    else
        snap.surface_cell_nv.clear();
    snap.surface_level = surface_router_.amrPublishedLevel();
    snap.surface_depth = st.depth;
    snap.surface_head = st.head;
    // Report-time blend (the 2D analogue of the 1D old/new interpolation):
    // continuous cell state — depth and head only — is blended to the exact
    // report instant, so snap.sim_time is truthful for these fields instead
    // of carrying window-end state stamped with the report date. Derived and
    // forcing fields (gradients, vertex/render fields, rainfall, coupling
    // flux, loss cumulatives, edge flux, species) stay current-valued: they are
    // instantaneous forcings, window-mean contracts, or reconstruction
    // outputs whose recompute on blended copies would be a full extra
    // machinery pass (mixed time base, documented — same spirit as legacy's
    // derived quantities). Internal state, coupling heads, and the API
    // getters are untouched; the blend lives in the snapshot COPIES only.
    {
        const double f = surface_router_.reportWeight(ctx_.next_report_ms);
        if (f < 1.0) {
            const double f1 = 1.0 - f;
            const auto& od = surface_router_.reportOldDepth();
            const auto& oh = surface_router_.reportOldHead();
            const std::size_t n = std::min(snap.surface_depth.size(), od.size());
            for (std::size_t i = 0; i < n; ++i) {
                snap.surface_depth[i] = f1 * od[i] + f * snap.surface_depth[i];
                snap.surface_head[i] = f1 * oh[i] + f * snap.surface_head[i];
            }
        }
    }
    snap.surface_grad_hx = st.grad_hx;
    snap.surface_grad_hy = st.grad_hy;
    snap.surface_grad_hx_lim = st.grad_hx_lim;
    snap.surface_grad_hy_lim = st.grad_hy_lim;
    // Rainfall is reported as the .out reports subcatchment rainfall: the
    // gage rate current at the report instant (the rate that starts there),
    // not the rate applied over the window that ended there. The applied
    // volume is Mesh2_face_rain_cum.
    surface_router_.reportRainfall(ctx_, snap.sim_time, snap.surface_rainfall);
    for (auto& field : snap.surface_snow)
        field.clear();
    if (st.snow.active()) {
        const int cells = msh.n_cells();
        const double missing = std::numeric_limits<double>::quiet_NaN();
        for (auto& field : snap.surface_snow)
            field.assign(cells, missing);
        for (int i = 0; i < cells; ++i) {
            snap.surface_snow[0][i] = -1;
            if (!st.snow.owns(i))
                continue;
            const auto& out = st.snow.outputs()[i];
            const auto& book = st.snow.ledgers()[i];
            const double dt = st.snow.lastSeconds();
            const double age = st.snow.kind(i) == surface::SnowKind::Ueb
                                   ? st.snow.columns()[i].accepted.point.age
                                   : missing;
            const std::array<double, meshSnowFields.size()> values{
                double(st.snow.kind(i)),
                st.snow.completedEnd(),
                out.swe_m,
                out.cover_frac,
                dt > 0 ? out.melt_m / dt : 0,
                st.snow.liquidRates()[i],
                dt > 0 ? out.sublim_m / dt : 0,
                out.energy_kJm2,
                out.Ts_C,
                out.T_C,
                out.albedo,
                age,
                book.initial,
                book.raw_precipitation,
                book.precipitation,
                book.liquid,
                book.sublimation,
                book.stored,
                book.residual(),
                st.snow.kind(i) == surface::SnowKind::Ueb ? book.net_energy : missing,
                st.snow.kind(i) == surface::SnowKind::Ueb ? book.initial_energy : missing,
                st.snow.kind(i) == surface::SnowKind::Ueb ? book.stored_energy : missing,
                st.snow.kind(i) == surface::SnowKind::Ueb ? book.energyResidual() : missing};
            for (std::size_t k = 0; k < values.size(); ++k)
                snap.surface_snow[k][i] = values[k];
        }
    }

    // Native node exchange is integrated inside the marcher; it must never
    // be written back into coupling_flux, which is a prescribed solver RHS.
    snap.surface_coupling_flux.resize(msh.n_cells());
    snap.surface_net_source.resize(msh.n_cells());
    surface_router_.copyCouplingFluxes(snap.surface_coupling_flux.data());
    surface_router_.copyNetSources(snap.surface_net_source.data());
    // Per-cell infiltration (plan §5.5.6). The held rate lives on the surface
    // state; the cumulative depth comes from the ROUTER's applied-loss
    // accumulator (SurfaceRouter2D::infilCumulative) rather than
    // Infil2D::cumulative(), so sum(infil_cum * area) equals the ledger's
    // infil_out exactly. It is empty when no [2D_INFILTRATION*] model
    // resolved — publish zeros then, so both sidecar variables always carry
    // one full [nFace] row per time step.
    snap.surface_infil_rate = st.infil_rate;
    // Mesh frozen-ground slab state; a cell no [2D_FROZEN_GROUND] row covers stays NaN.
    if (!st.frost_enthalpy.empty()) {
        const auto cells = st.frost_enthalpy.size();
        snap.surface_frozen_fraction.assign(cells, std::numeric_limits<double>::quiet_NaN());
        snap.surface_frozen_ground_temperature.assign(cells,
                                                      std::numeric_limits<double>::quiet_NaN());
        for (std::size_t i = 0; i < cells; ++i)
            if (const frost::Slab* slab = surface_router_.frozenGroundSlab(i)) {
                snap.surface_frozen_fraction[i] =
                    frost::frozenFraction(*slab, st.frost_enthalpy[i]);
                snap.surface_frozen_ground_temperature[i] =
                    frost::temperatureOf(*slab, st.frost_enthalpy[i]);
            }
    }
    // Sealed lids of the coupled nodes (SurDepth > 0), in ascending node order.
    snap.coupling_lid_state.clear();
    snap.coupling_lid_node_names = nullptr;
    if (!ctx_.coupled_lid_nodes.empty()) {
        for (const int n : ctx_.coupled_lid_nodes)
            snap.coupling_lid_state.push_back(ctx_.lidStateCode(n));
        snap.coupling_lid_node_names = &surface_router_.lidNodeNames();
    }
    // Overland transport S1: species concentration per cell, derived from the
    // mass store behind the hydraulics' own dry threshold. Species-major, one
    // block per species, so the plugin can write a [time, species, face]
    // dataset with a single extend.
    {
        const auto& tr = st.transport;
        snap.surface_species_count = tr.n_species;
        snap.surface_species_names = tr.active() ? &tr.row_names : nullptr;
        if (tr.active()) {
            const auto& mesh = surface_router_.mesh();
            const double dry_depth = surface_router_.options().dry_depth;
            const auto nt = static_cast<std::size_t>(tr.n_cells);
            snap.surface_species_conc.assign(static_cast<std::size_t>(tr.n_species) * nt, 0.0);
            for (int sp = 0; sp < tr.n_species; ++sp) {
                // S4b: the age row is an age-volume in SECONDS; every other
                // age column the engine reports is in HOURS (the .out node /
                // link / subcatchment columns above), so the 2D file is too.
                const double scale = (sp == tr.age_row) ? 1.0 / 3600.0 : 1.0;
                for (int c = 0; c < tr.n_cells; ++c) {
                    const double v_dry = dry_depth * mesh.tri_area[c];
                    snap.surface_species_conc[static_cast<std::size_t>(sp) * nt +
                                              static_cast<std::size_t>(c)] =
                        scale * tr.concentration(sp, c, st.volume[c], v_dry);
                }
            }
            // S4b: per-row unit labels so the file is self-describing —
            // pollutant units from [POLLUTANTS], MSX units from the reactions
            // component, hours for age, degC for temperature.
            std::vector<std::string> units(static_cast<std::size_t>(tr.n_species));
            for (int sp = 0; sp < tr.n_species; ++sp) {
                std::string& u = units[static_cast<std::size_t>(sp)];
                if (sp == tr.age_row)
                    u = "hours";
                else if (sp == tr.temp_row)
                    u = "degC";
                else if (sp < tr.n_pollut) {
                    const auto up = static_cast<std::size_t>(sp);
                    u = "MG/L";
                    if (up < ctx_.pollutants.units.size()) {
                        if (ctx_.pollutants.units[up] == MassUnits::UG_PER_L)
                            u = "UG/L";
                        if (ctx_.pollutants.units[up] == MassUnits::COUNTS_PER_L)
                            u = "#/L";
                    }
                } else {
                    const auto um = static_cast<std::size_t>(sp - tr.n_pollut);
                    u = (um < ctx_.reactions.species_units.size())
                            ? ctx_.reactions.species_units[um]
                            : std::string{"1"};
                }
            }
            // The snapshot only points at these labels, and the IO thread reads
            // them while this thread fills the next snapshot. They are fixed for
            // a run, so replace them only when they change (at the first report),
            // never in place under a queued snapshot.
            if (surface_species_units_ != units)
                surface_species_units_ = std::move(units);
            snap.surface_species_units = &surface_species_units_;
        } else {
            snap.surface_species_conc.clear();
            snap.surface_species_units = nullptr;
        }
        // S7: the cells' buildup store, per surface species, user mass per
        // unit land area — the same number the .rpt and the C API report.
        const auto& sq = surface_router_.surfaceQuality();
        if (sq.active()) {
            const auto nt = static_cast<std::size_t>(sq.nCells());
            snap.surface_buildup_count = sq.nSpecies();
            snap.surface_buildup.assign(static_cast<std::size_t>(sq.nSpecies()) * nt, 0.0);
            for (int s = 0; s < sq.nSpecies(); ++s)
                for (int c = 0; c < sq.nCells(); ++c)
                    snap.surface_buildup[static_cast<std::size_t>(s) * nt +
                                         static_cast<std::size_t>(c)] = sq.buildupPerArea(c, s);
        } else {
            snap.surface_buildup_count = 0;
            snap.surface_buildup.clear();
        }
    }
    const auto& infil_cum = surface_router_.infilCumulative();
    if (infil_cum.size() == st.infil_rate.size())
        snap.surface_infil_cum = infil_cum;
    else
        snap.surface_infil_cum.assign(st.infil_rate.size(), 0.0);
    // Rain integrates the gage step function to the report boundary, even
    // when the routing window extends past it (depth/head use a blend).
    snap.surface_rain_cum = surface_router_.reportRainCumulative(ctx_.next_report_ms);
    // Output sign convention: the integrator stores edge_flux and the face
    // velocity INFLOW-positive (a positive edge_flux raises the cell — see
    // SurfaceFluxCalculator), whereas the documented public/HDF5 convention
    // (openswmm_2d.h) is OUTWARD-positive: positive flux leaves the cell and the
    // reported velocity is the physical down-gradient flow. Flip the sign here,
    // at the output boundary only; the internal state is untouched so the volume
    // update and mass balance are unaffected.
    // Public stride: pack the internal kMaxCellVerts-stride slots down to 3
    // for an all-triangle mesh so pre-quad consumers see the historical
    // [tri*3+edge] layout; mixed meshes publish the full stride.
    {
        const int stride = snap.surface_edge_stride;
        const int nc = snap.surface_tri_count;
        snap.surface_edge_flux.assign(static_cast<std::size_t>(nc) * stride, 0.0);
        for (int c = 0; c < nc; ++c)
            for (int k = 0; k < stride; ++k)
                snap.surface_edge_flux[static_cast<std::size_t>(c) * stride + k] =
                    -st.edge_flux[static_cast<std::size_t>(twoD::MeshData::slot(c, k))];
    }
    snap.surface_vert_head = st.vert_head;
    snap.surface_vert_depth = st.vert_depth_signed;
    snap.surface_face_vx = st.face_vx;
    snap.surface_face_vy = st.face_vy;
    for (double& v : snap.surface_face_vx)
        v = -v;
    for (double& v : snap.surface_face_vy)
        v = -v;
    snap.surface_continuity_err = st.cell_continuity_err;
    // Cumulative rendering envelopes (SI-native; not display-converted).
    snap.surface_stat_max_depth = st.stat_max_depth;
    snap.surface_stat_max_velocity = st.stat_max_velocity;
    snap.surface_stat_max_cont_err = st.stat_max_cont_err;
    snap.surface_stat_max_head = st.stat_max_head;
    snap.surface_stat_min_head = st.stat_min_head;
    {
        // Means divide the time integrals by the time they cover; velocities take the output
        // sign, like surface_face_vx/vy above; times are hours from the start.
        const std::size_t n = st.stat_depth_time.size();
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const double span = st.stat_elapsed;
        snap.surface_stat_mean_depth.assign(n, nan);
        snap.surface_stat_mean_vx.assign(n, nan);
        snap.surface_stat_mean_vy.assign(n, nan);
        if (span > 0)
            for (std::size_t c = 0; c < n; ++c) {
                snap.surface_stat_mean_depth[c] = st.stat_depth_time[c] / span;
                snap.surface_stat_mean_vx[c] = -st.stat_vx_time[c] / span;
                snap.surface_stat_mean_vy[c] = -st.stat_vy_time[c] / span;
            }
        snap.surface_stat_peak_vx = st.stat_peak_vx;
        snap.surface_stat_peak_vy = st.stat_peak_vy;
        for (double& v : snap.surface_stat_peak_vx)
            v = -v;
        for (double& v : snap.surface_stat_peak_vy)
            v = -v;
        snap.surface_stat_time_max_depth = st.stat_time_max_depth;
        snap.surface_stat_time_max_velocity = st.stat_time_max_velocity;
        for (auto* times :
             {&snap.surface_stat_time_max_depth, &snap.surface_stat_time_max_velocity})
            for (double& t : *times)
                t /= 3600.0;
    }
    // G-O: the two-zone aquifer's per-cell state and ledgers, SI, straight
    // from the kernel's state (the same arrays swmm_gw2d_get_cell_bulk reads).
    {
        const auto& gw = surface_router_.subsurface();
        snap.gw2d_active = gw.active();
        if (gw.active()) {
            const auto& g = gw.state();
            const auto n = static_cast<std::size_t>(g.n_cells);
            snap.gw2d_table_elev.assign(n, 0.0);
            for (std::size_t c = 0; c < n; ++c)
                snap.gw2d_table_elev[c] = g.z_bed[c] + g.hg[c];
            snap.gw2d_infil_capacity = g.infil_capacity;
            snap.gw2d_infil_remaining = g.infil_remaining;
            snap.gw2d_infil_refresh = g.infil_refresh;
            snap.gw2d_infil_pending = g.xacc_from_surface;
            snap.gw2d_reject = g.reject_last;
            snap.gw2d_reject_cum = g.reject_cumulative;
            snap.gw2d_dunne_cum = g.dunne_cumulative;
            snap.gw2d_et_pending = g.et_pending;
            snap.gw2d_et_potential_cum = g.et_potential_cumulative;
            snap.gw2d_et_surface_cum = g.et_surface_cumulative;
            snap.gw2d_et_soil_cum = g.et_soil_cumulative;
            snap.gw2d_et_unused_cum = g.et_unused_cumulative;
            snap.gw2d_et_surface = g.et_surface_last;
            snap.gw2d_et_potential = g.et_potential_last;
            snap.gw2d_et_stress = g.et_stress;
            snap.gw2d_et_refresh = g.et_refresh;
            snap.gw2d_hg = g.hg;
            snap.gw2d_hu = g.hu;
            snap.gw2d_recharge = g.q0_last;
            snap.gw2d_lateral = g.qlat_last;
            snap.gw2d_qx = g.qx_last;
            snap.gw2d_qy = g.qy_last;
            snap.gw2d_node_exchange = g.qnode_last;
            snap.gw2d_deep = g.qdeep_last;
            snap.gw2d_et = g.qet_last;
            snap.gw2d_dunne = g.dunne_last;
            snap.gw2d_infil_in = g.qplus_last;
            snap.gw2d_link_seepage = g.qlink_last; // G-X3
            // T7.5: concentrations, derived from the stores and the zone
            // water volumes the kernel already knows.
            {
                const auto& tr = gw.transport();
                snap.gw2d_species_count = tr.active() ? tr.n_species : 0;
                snap.gw2d_species_names = tr.active() ? &tr.row_names : nullptr;
                snap.gw2d_transport_layers = tr.n_layers;
                snap.gw2d_layer_mass.resize(tr.layer_mass.size());
                snap.gw2d_layer_concentration.assign(tr.layer_mass.size(), 0);
                for (int sp = 0; sp < tr.n_species; ++sp)
                    for (int layer = 0; layer < tr.n_layers; ++layer)
                        for (int cell = 0; cell < g.n_cells; ++cell) {
                            const double bulk =
                                g.area[cell] * std::max(0., g.zs[cell] - g.hg[cell]) / tr.n_layers;
                            const double partition = (sp == tr.age_row || sp == tr.temp_row)
                                                         ? 0
                                                         : tr.kd[tr.idx(sp, cell)] * tr.rho_b[cell];
                            const double capacity =
                                bulk *
                                (g.theta_sigma[std::size_t(layer) * g.n_cells + cell] + partition);
                            const auto k = tr.layerIdx(sp, layer, cell);
                            // Keep the public snapshot/HDF axes species, layer, face.
                            const auto output_index =
                                (std::size_t(sp) * tr.n_layers + layer) * g.n_cells + cell;
                            snap.gw2d_layer_mass[output_index] = tr.layer_mass[k];
                            if (capacity > 0)
                                snap.gw2d_layer_concentration[output_index] =
                                    tr.layer_mass[k] / capacity;
                        }
                const auto& boundaries = gw.boundaries();
                snap.gw2d_boundary_count = int(boundaries.size());
                snap.gw2d_boundary_water.clear();
                snap.gw2d_boundary_cell_edge.clear();
                snap.gw2d_boundary_species.assign(std::size_t(tr.n_species) * boundaries.size() * 4,
                                                  0);
                for (std::size_t row = 0; row < boundaries.size(); ++row) {
                    const auto& edge = boundaries[row];
                    snap.gw2d_boundary_water.insert(
                        snap.gw2d_boundary_water.end(),
                        {edge.requested_in, edge.requested_out, edge.applied_in, edge.applied_out});
                    snap.gw2d_boundary_cell_edge.insert(snap.gw2d_boundary_cell_edge.end(),
                                                        {edge.cell, edge.edge});
                    for (int sp = 0; sp < tr.n_species; ++sp) {
                        auto* values = &snap.gw2d_boundary_species
                                            [(std::size_t(sp) * boundaries.size() + row) * 4];
                        values[0] = edge.mass_in[sp];
                        values[1] = edge.mass_out[sp];
                        values[2] = edge.flux_in[sp];
                        values[3] = edge.flux_out[sp];
                    }
                }
                snap.gw2d_transport_ledger.clear();
                if (gw.needsTransportRestart() && tr.active()) {
                    snap.gw2d_transport_ledger.assign(std::size_t(tr.n_species) * 20, 0);
                    for (int sp = 0; sp < tr.n_species; ++sp) {
                        auto* values = &snap.gw2d_transport_ledger[std::size_t(sp) * 20];
                        values[15] = tr.boundary_in[sp];
                        values[16] = tr.boundary_out[sp];
                        values[17] = tr.boundary_flux_in[sp];
                        values[18] = tr.boundary_flux_out[sp];
                        values[19] = tr.generated_age.empty() ? 0 : tr.generated_age[sp];
                    }
                }

                if (tr.active()) {
                    const auto nn =
                        static_cast<std::size_t>(tr.n_species) * static_cast<std::size_t>(n);
                    snap.gw2d_sat_conc.assign(nn, 0.0);
                    snap.gw2d_unsat_conc.assign(nn, 0.0);
                    for (int c = 0; c < n; ++c) {
                        for (int sp = 0; sp < tr.n_species; ++sp) {
                            const auto k = tr.idx(sp, c);
                            snap.gw2d_sat_conc[k] =
                                twoD::groundwaterZoneConcentration(gw, c, sp, true);
                            snap.gw2d_unsat_conc[k] =
                                twoD::groundwaterZoneConcentration(gw, c, sp, false);
                        }
                    }
                    snap.gw2d_species_ledger.assign(static_cast<std::size_t>(tr.n_species) * 15,
                                                    0.0);
                    for (int sp = 0; sp < tr.n_species; ++sp) {
                        const auto u = static_cast<std::size_t>(sp);
                        double* d = &snap.gw2d_species_ledger[u * 15];
                        d[0] = tr.init_mass[u];
                        d[1] = tr.ledgeredStorage(sp);
                        d[2] = tr.gained_infil[u];
                        d[3] = tr.gained_node[u];
                        d[4] = tr.gained_link[u];
                        d[5] = tr.net_lateral[u];
                        d[6] = tr.lost_deep[u];
                        d[7] = tr.lost_node[u];
                        d[8] = tr.lost_link[u];
                        d[9] = tr.lost_dunne[u];
                        d[10] = tr.lost_et[u];
                        d[11] = tr.lost_reaction[u];
                        d[12] = tr.residual(sp);
                        d[13] = tr.gained_source[u];
                        d[14] = tr.lost_source[u];
                        if (!snap.gw2d_transport_ledger.empty())
                            std::copy(d, d + 15, &snap.gw2d_transport_ledger[u * 20]);
                    }
                } else {
                    snap.gw2d_sat_conc.clear();
                    snap.gw2d_unsat_conc.clear();
                    snap.gw2d_species_ledger.clear();
                }
            }
            snap.gw2d_bed_elev = g.z_bed;
            snap.gw2d_closure.assign(n, 0);
            for (std::size_t c = 0; c < n; ++c)
                snap.gw2d_closure[c] = static_cast<int>(g.closure[c]);
            snap.gw2d_m_layers = g.m_layers;
            snap.gw2d_theta_sigma = g.theta_sigma;
            snap.gw2d_ledger = {g.led_recharge,
                                g.led_lateral,
                                g.led_deep,
                                g.led_node,
                                g.led_dunne,
                                g.led_caprise,
                                g.led_et,
                                g.led_infil_in,
                                g.led_init_storage,
                                g.liveStorage(),
                                g.led_link, // G-X3
                                g.continuityResidual(),
                                g.led_source_in,
                                g.led_source_out,
                                g.led_reject};
            snap.gw2d_bed_exchange_cum = gw.bedExchangeCumulative();
            snap.gw2d_node_names = surface_router_.aquiferNodeNames().empty()
                                       ? nullptr
                                       : &surface_router_.aquiferNodeNames();
        } else {
            snap.gw2d_transport_layers = 0;
            snap.gw2d_boundary_count = 0;
            snap.gw2d_layer_mass.clear();
            snap.gw2d_layer_concentration.clear();
            snap.gw2d_boundary_water.clear();
            snap.gw2d_boundary_species.clear();
            snap.gw2d_boundary_cell_edge.clear();
            snap.gw2d_transport_ledger.clear();
            snap.gw2d_infil_capacity.clear();
            snap.gw2d_infil_remaining.clear();
            snap.gw2d_infil_refresh.clear();
            snap.gw2d_infil_pending.clear();
            snap.gw2d_reject.clear();
            snap.gw2d_reject_cum.clear();
            snap.gw2d_dunne_cum.clear();
            snap.gw2d_table_elev.clear();
            snap.gw2d_hg.clear();
            snap.gw2d_hu.clear();
            snap.gw2d_recharge.clear();
            snap.gw2d_lateral.clear();
            snap.gw2d_qx.clear();
            snap.gw2d_qy.clear();
            snap.gw2d_node_exchange.clear();
            snap.gw2d_deep.clear();
            snap.gw2d_et.clear();
            snap.gw2d_dunne.clear();
            snap.gw2d_infil_in.clear();
            snap.gw2d_link_seepage.clear(); // G-X3
            snap.gw2d_sat_conc.clear();
            snap.gw2d_unsat_conc.clear(); // T7.5
            snap.gw2d_species_ledger.clear();
            snap.gw2d_species_count = 0;
            snap.gw2d_species_names = nullptr;
            snap.gw2d_bed_elev.clear();
            snap.gw2d_closure.clear();
            snap.gw2d_theta_sigma.clear();
            snap.gw2d_m_layers = 0;
            snap.gw2d_ledger.clear();
            snap.gw2d_bed_exchange_cum.clear();
            snap.gw2d_node_names = nullptr;
        }
    }

    // P9: copy the canonical thermal owners into the immutable output
    // snapshot. Reports use the accepted, cumulative joule receipts already
    // maintained by the mesh/aquifer kernels; no flux is reconstructed from
    // report-time temperatures.
    {
        const std::size_t n = static_cast<std::size_t>(msh.n_cells());
        const double missing = std::numeric_limits<double>::quiet_NaN();
        const auto& heat = st.heat;
        const auto& transport = st.transport;
        snap.thermal2d_active =
            heat.enabled || surface_router_.subsurface().heat().active() || transport.temp_row >= 0;

        if (transport.temp_row >= 0 && transport.n_cells == static_cast<int>(n)) {
            snap.thermal2d_water_temperature.assign(n, missing);
            for (std::size_t i = 0; i < n; ++i) {
                const double volume = i < st.volume.size() ? st.volume[i] : 0.0;
                if (volume > 0.0) {
                    const auto k = transport.idx(transport.temp_row, static_cast<int>(i));
                    if (k < transport.cell_mass.size())
                        snap.thermal2d_water_temperature[i] = transport.cell_mass[k] / volume;
                } else if (heat.enabled && i < heat.reported_temperature.size()) {
                    snap.thermal2d_water_temperature[i] = heat.reported_temperature[i];
                }
            }
        } else {
            snap.thermal2d_water_temperature.clear();
        }

        if (heat.enabled) {
            if (heat.bed && heat.bed_energy.size() == n && heat.bed_capacity.size() == n) {
                snap.thermal2d_bed_energy = heat.bed_energy;
                snap.thermal2d_bed_capacity = heat.bed_capacity;
                snap.thermal2d_bed_temperature.assign(n, missing);
                for (std::size_t i = 0; i < n; ++i)
                    if (heat.bed_capacity[i] > 0.0)
                        snap.thermal2d_bed_temperature[i] =
                            heat.bed_energy[i] / heat.bed_capacity[i];
            } else {
                snap.thermal2d_bed_energy.clear();
                snap.thermal2d_bed_capacity.clear();
                snap.thermal2d_bed_temperature.clear();
            }
            snap.thermal2d_bed_initial_energy =
                heat.bed && !heat.ground_column && heat.initial_bed_energy.size() == n
                    ? heat.initial_bed_energy
                    : std::vector<double>{};
            snap.thermal2d_bed_species_count = 0;
            snap.thermal2d_bed_species_names.clear();
            snap.thermal2d_bed_species_units.clear();
            snap.thermal2d_bed_pore_volume.clear();
            snap.thermal2d_bed_species_concentration.clear();
            snap.thermal2d_bed_species_initial_amount.clear();
            snap.thermal2d_bed_species_exchange.clear();
            snap.thermal2d_bed_age_generation.clear();
            if (heat.bed && !heat.ground_column && heat.bed_pore_volume.size() == n) {
                snap.thermal2d_bed_pore_volume.assign(n, missing);
                for (std::size_t cell = 0; cell < n; ++cell)
                    if (std::isfinite(heat.bed_pore_volume[cell]) &&
                        heat.bed_pore_volume[cell] >= 0.0)
                        snap.thermal2d_bed_pore_volume[cell] = heat.bed_pore_volume[cell];
            }
            if (heat.bed && !heat.ground_column && heat.bed_species > 0 &&
                heat.bed_pore_volume.size() == n &&
                heat.bed_carried_mass.size() == n * static_cast<std::size_t>(heat.bed_species) &&
                heat.bed_initial_mass.size() == heat.bed_carried_mass.size() &&
                heat.bed_exchange_mass.size() == heat.bed_carried_mass.size() &&
                transport.row_names.size() == static_cast<std::size_t>(heat.bed_species)) {
                std::vector<int> bed_rows;
                bed_rows.reserve(static_cast<std::size_t>(heat.bed_species));
                for (int row = 0; row < heat.bed_species; ++row) {
                    if (row == heat.bed_temp_row)
                        continue;
                    bed_rows.push_back(row);
                    snap.thermal2d_bed_species_names.push_back(
                        transport.row_names[static_cast<std::size_t>(row)]);
                    snap.thermal2d_bed_species_units.push_back(
                        static_cast<std::size_t>(row) < surface_species_units_.size()
                            ? surface_species_units_[static_cast<std::size_t>(row)]
                            : std::string{"1"});
                }
                snap.thermal2d_bed_species_count = static_cast<int>(bed_rows.size());
                snap.thermal2d_bed_species_concentration.assign(bed_rows.size() * n, missing);
                snap.thermal2d_bed_species_initial_amount.assign(bed_rows.size() * n, missing);
                snap.thermal2d_bed_species_exchange.assign(bed_rows.size() * n, missing);
                if (heat.bed_age_row >= 0 && heat.bed_age_row < heat.bed_species)
                    snap.thermal2d_bed_age_generation.assign(n, missing);
                for (std::size_t cell = 0; cell < n; ++cell) {
                    const double pore_volume = heat.bed_pore_volume[cell];
                    if (!(pore_volume > 0.0) || !std::isfinite(pore_volume))
                        continue;
                    snap.thermal2d_bed_pore_volume[cell] = pore_volume;
                    for (std::size_t out_row = 0; out_row < bed_rows.size(); ++out_row) {
                        const int row = bed_rows[out_row];
                        const auto source = static_cast<std::size_t>(row) * n + cell;
                        const double scale = row == heat.bed_age_row ? 1.0 / 3600.0 : 1.0;
                        snap.thermal2d_bed_species_concentration[out_row * n + cell] =
                            scale * heat.bed_carried_mass[source] / pore_volume;
                        snap.thermal2d_bed_species_initial_amount[out_row * n + cell] =
                            scale * heat.bed_initial_mass[source];
                        snap.thermal2d_bed_species_exchange[out_row * n + cell] =
                            scale * heat.bed_exchange_mass[source];
                    }
                    if (!snap.thermal2d_bed_age_generation.empty())
                        snap.thermal2d_bed_age_generation[cell] =
                            heat.bed_generated_age[cell] / 3600.0;
                }
            }
            snap.thermal2d_surface_budget.assign(n * 6, 0.0);
            const std::vector<double>* terms[] = {&heat.radiative_j, &heat.sensible_j,
                                                  &heat.latent_j,    &heat.ground_j,
                                                  &heat.water_bed_j, &heat.water_j};
            for (std::size_t term = 0; term < 6; ++term)
                if (terms[term]->size() == n)
                    for (std::size_t i = 0; i < n; ++i)
                        snap.thermal2d_surface_budget[i * 6 + term] = (*terms[term])[i];
            snap.thermal2d_evaporation_m3 =
                heat.evaporated_m3.size() == n ? heat.evaporated_m3 : std::vector<double>{};
        } else {
            snap.thermal2d_bed_energy.clear();
            snap.thermal2d_bed_capacity.clear();
            snap.thermal2d_bed_temperature.clear();
            snap.thermal2d_bed_initial_energy.clear();
            snap.thermal2d_bed_species_count = 0;
            snap.thermal2d_bed_species_names.clear();
            snap.thermal2d_bed_species_units.clear();
            snap.thermal2d_bed_pore_volume.clear();
            snap.thermal2d_bed_species_concentration.clear();
            snap.thermal2d_bed_species_initial_amount.clear();
            snap.thermal2d_bed_species_exchange.clear();
            snap.thermal2d_bed_age_generation.clear();
            snap.thermal2d_surface_budget.clear();
            snap.thermal2d_evaporation_m3.clear();
        }

        const auto& aquifer_heat = surface_router_.subsurface().heat();
        std::vector<const twoD::GroundThermalCell*> cells(n, nullptr);
        std::vector<const twoD::GroundHeatState*> owners(n, nullptr);
        std::vector<const twoD::PorousHeatColumn*> columns(n, nullptr);
        int layers = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const twoD::GroundHeatState* owner = nullptr;
            if (heat.ground_column) {
                if (i < heat.aquifer_owned.size() && heat.aquifer_owned[i] && heat.aquifer_ground)
                    owner = heat.aquifer_ground;
                else
                    owner = &heat.standalone_ground;
            } else if (aquifer_heat.active()) {
                owner = &aquifer_heat;
            }
            if (!owner || i >= owner->cells.size() || owner->cells[i].column.energy.empty())
                continue;
            owners[i] = owner;
            cells[i] = &owner->cells[i];
            columns[i] = &owner->cells[i].column;
            layers = std::max(layers, static_cast<int>(columns[i]->energy.size()));
        }
        if (layers > 0) {
            snap.thermal2d_layer_count = layers;
            snap.thermal2d_ground_temperature.assign(n, missing);
            snap.thermal2d_ground_energy.assign(n, missing);
            snap.thermal2d_ground_capacity.assign(n, missing);
            const auto layer_size = static_cast<std::size_t>(layers) * n;
            snap.thermal2d_ground_layer_center_m.assign(layer_size, missing);
            snap.thermal2d_ground_layer_temperature.assign(layer_size, missing);
            snap.thermal2d_ground_layer_energy.assign(layer_size, missing);
            snap.thermal2d_ground_layer_capacity.assign(layer_size, missing);
            snap.thermal2d_ground_budget.assign(n * 12, missing);
            for (std::size_t i = 0; i < n; ++i) {
                if (!cells[i])
                    continue;
                const auto& cell = *cells[i];
                const auto& column = *columns[i];
                double total_energy = 0.0, total_capacity = 0.0;
                for (std::size_t j = 0; j < column.energy.size(); ++j) {
                    const auto k = j * n + i;
                    const double capacity = owners[i]->activeCapacity(static_cast<int>(i), j);
                    snap.thermal2d_ground_layer_center_m[k] =
                        0.5 * (column.depth_edges[j + 1] + column.depth_edges[j]);
                    snap.thermal2d_ground_layer_energy[k] = column.energy[j];
                    snap.thermal2d_ground_layer_capacity[k] = capacity;
                    snap.thermal2d_ground_layer_temperature[k] = column.energy[j] / capacity;
                    total_energy += column.energy[j];
                    total_capacity += capacity;
                }
                if (total_capacity > 0.0) {
                    snap.thermal2d_ground_energy[i] = total_energy;
                    snap.thermal2d_ground_capacity[i] = total_capacity;
                    snap.thermal2d_ground_temperature[i] = total_energy / total_capacity;
                }
                const double residual = total_energy - cell.initial_j - cell.advective_j -
                                        cell.source_j - cell.surface_j - cell.deep_j -
                                        cell.latent_j - cell.lateral_j - cell.water_contact_j -
                                        cell.channel_contact_j;
                const double pending =
                    surface_router_.subsurface().pendingHeat(static_cast<int>(i));
                const double values[12] = {cell.initial_j,
                                           cell.advective_j,
                                           cell.source_j,
                                           cell.surface_j,
                                           cell.deep_j,
                                           cell.latent_j,
                                           cell.lateral_j,
                                           cell.water_contact_j,
                                           cell.channel_contact_j,
                                           residual,
                                           pending,
                                           cell.lid_contact_j};
                std::copy(values, values + 12,
                          snap.thermal2d_ground_budget.begin() +
                              static_cast<std::ptrdiff_t>(i * 12));
            }
        } else {
            snap.thermal2d_layer_count = 0;
            snap.thermal2d_ground_temperature.clear();
            snap.thermal2d_ground_energy.clear();
            snap.thermal2d_ground_capacity.clear();
            snap.thermal2d_ground_layer_center_m.clear();
            snap.thermal2d_ground_layer_temperature.clear();
            snap.thermal2d_ground_layer_energy.clear();
            snap.thermal2d_ground_layer_capacity.clear();
            snap.thermal2d_ground_budget.clear();
        }

        // Publish the LID-side stores paired with ground_heat_budget's signed
        // lid_contact_j receipt. Keep the static mapping in the snapshot so
        // asynchronous output never has to consult mutable simulation state.
        snap.thermal2d_lid_layer_count = 0;
        snap.thermal2d_lid_layer_node_index.clear();
        snap.thermal2d_lid_layer_face_index.clear();
        snap.thermal2d_lid_layer_physical_index.clear();
        snap.thermal2d_lid_layer_control_index.clear();
        snap.thermal2d_lid_layer_authored_index.clear();
        snap.thermal2d_lid_layer_node_id.clear();
        snap.thermal2d_lid_layer_top_m.clear();
        snap.thermal2d_lid_layer_bottom_m.clear();
        snap.thermal2d_lid_layer_area_m2.clear();
        snap.thermal2d_lid_layer_temperature.clear();
        snap.thermal2d_lid_layer_energy.clear();
        snap.thermal2d_lid_layer_capacity.clear();
        snap.thermal2d_lid_layer_ground_contact_j.clear();
        const auto& storage = ctx_.node_subtypes.storages;
        const double initial_lid_temperature =
            ctx_.heat_config.global_temp[static_cast<int>(HeatSource::INITIAL_STATE)];
        for (std::size_t face = 0; face < owners.size(); ++face) {
            const auto* owner = owners[face];
            if (!owner || face >= owner->lid_owners.size())
                continue;
            for (const auto& binding : owner->lid_owners[face]) {
                if (binding.row < 0 ||
                    static_cast<std::size_t>(binding.row) >= storage.lid_state.size() ||
                    static_cast<std::size_t>(binding.row) >= storage.lid.size() ||
                    binding.node < 0 || binding.node >= ctx_.n_nodes())
                    continue;
                const auto& lid = storage.lid_state[static_cast<std::size_t>(binding.row)];
                twoD::LidNodeThermalGraph graph;
                if (!twoD::buildLidNodeThermalGraph(lid, 0.0, owner->water_capacity,
                                                    ctx_.heat_config.conduction,
                                                    initial_lid_temperature, graph)
                         .empty())
                    continue;
                std::vector<double> layer_energy(lid.cells.size(), 0.0);
                std::vector<double> layer_capacity(lid.cells.size(), 0.0);
                for (std::size_t k = 0; k < graph.cells.size(); ++k) {
                    const auto physical = graph.cells[k];
                    if (physical >= lid.cells.size() || k >= graph.stores.size())
                        continue;
                    layer_energy[physical] = graph.stores[k].energy;
                    layer_capacity[physical] = graph.stores[k].capacity;
                }
                for (std::size_t physical = 0; physical < lid.cells.size(); ++physical) {
                    const auto& cell = lid.cells[physical];
                    const double capacity = layer_capacity[physical];
                    const double energy = layer_energy[physical];
                    if (!std::isfinite(capacity) || !std::isfinite(energy))
                        continue;
                    snap.thermal2d_lid_layer_node_index.push_back(binding.node);
                    snap.thermal2d_lid_layer_face_index.push_back(static_cast<int>(face));
                    snap.thermal2d_lid_layer_physical_index.push_back(static_cast<int>(physical));
                    snap.thermal2d_lid_layer_control_index.push_back(
                        storage.lid[static_cast<std::size_t>(binding.row)].control);
                    snap.thermal2d_lid_layer_authored_index.push_back(cell.layer);
                    snap.thermal2d_lid_layer_node_id.push_back(
                        ctx_.node_names.name_of(binding.node));
                    snap.thermal2d_lid_layer_top_m.push_back(cell.top * ucf::FT_TO_M);
                    snap.thermal2d_lid_layer_bottom_m.push_back(cell.bottom * ucf::FT_TO_M);
                    snap.thermal2d_lid_layer_area_m2.push_back(graph.physical_area_m2[physical]);
                    snap.thermal2d_lid_layer_temperature.push_back(
                        capacity > 0.0 ? energy / capacity : missing);
                    snap.thermal2d_lid_layer_energy.push_back(energy);
                    snap.thermal2d_lid_layer_capacity.push_back(capacity);
                    snap.thermal2d_lid_layer_ground_contact_j.push_back(
                        lid.thermal_ground_contact_j.empty()
                            ? 0.0
                            : lid.thermal_ground_contact_j[physical]);
                }
            }
        }
        snap.thermal2d_lid_layer_count = static_cast<int>(snap.thermal2d_lid_layer_energy.size());
    }
    // Optional 2D ROM uncertainty quantiles — copied only when a 2D ROM is
    // active and has produced per-face quantiles (refreshed at report cadence).
    // Additive: q50 tracks the deterministic depth by construction, so this
    // leaves every deterministic output field and the mass balance untouched.
    if (const auto* rom = surface_router_.rom();
        rom && rom->q05.size() == static_cast<std::size_t>(snap.surface_tri_count)) {
        snap.surface_rom_q05 = rom->q05;
        snap.surface_rom_q50 = rom->q50;
        snap.surface_rom_q95 = rom->q95;
        if (rom->p_exceed.size() == rom->q05.size()) {
            snap.surface_rom_p_exceed = rom->p_exceed;
            snap.surface_rom_exceed_depth = rom->exceed_depth;
        }
    }
#else
    (void)snap;
#endif
}

// ============================================================================
// accumulateAvgResults() — accumulate node/link state for time-step averaging
// ============================================================================

void SWMMEngine::accumulateAvgResults() noexcept {
    // Legacy output_updateAvgResults (output.c:853-901): per routing step it
    // evaluates node_getResults/link_getResults at f = 1.0 — the REAL4
    // DISPLAY-unit report values — and adds them into REAL4 xAvg slots. The
    // whole chain is float32 arithmetic on display values; reproduce it
    // exactly (see AvgAccumulator). Quality columns are NOT averaged yet —
    // legacy also averages NODE_QUAL/LINK_QUAL; documented follow-up.
    const auto du = ucf::DisplayUnits::from(ctx_.options);

    // Node slots — legacy node_getResults at f = 1 (node.c:481-505):
    // head = f32(depth_display) + f32(invert_display), summed in float.
    for (int j = 0; j < ctx_.n_nodes(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        const float dd = static_cast<float>(ctx_.nodes.depth[uj] * du.length);
        avg_.node_depth[uj] += dd;
        avg_.node_head[uj] += dd + static_cast<float>(ctx_.nodes.invert_elev[uj] * du.length);
        avg_.node_volume[uj] += static_cast<float>(reportedNodeVolume(j) * du.volume);
        avg_.node_lat_inflow[uj] += static_cast<float>(ctx_.nodes.lat_flow[uj] * du.flow);
        avg_.node_total_inflow[uj] += static_cast<float>(ctx_.nodes.inflow[uj] * du.flow);
        avg_.node_overflow[uj] += static_cast<float>(ctx_.nodes.overflow[uj] * du.flow);
    }

    // Link slots — legacy link_getResults at f = 1 (link.c:677-727):
    // flow/velocity carry direction; velocity converts with UCF(LENGTH).
    ensureXspCache();
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        double q = ctx_.links.flow[uj];
        double d = ctx_.links.depth[uj];
        const double dir = static_cast<double>(ctx_.links.direction[uj]);

        avg_.link_flow[uj] += static_cast<float>(q * du.flow * dir);
        avg_.link_depth[uj] += static_cast<float>(d * du.length);
        avg_.link_volume[uj] += static_cast<float>(ctx_.links.volume[uj] * du.volume);

        auto lt = ctx_.links.type[uj];
        if (lt == LinkType::CONDUIT) {
            const XSectParams& xs = xsp_cache_[uj];
            const int cr = ctx_.link_subtypes.conduit_row(j);
            const int nb =
                (cr >= 0) ? ctx_.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] : 1;
            avg_.link_velocity[uj] +=
                static_cast<float>(link::getVelocity(xs, q, d, nb) * du.length * dir);
            avg_.link_capacity[uj] += static_cast<float>(link::getCapacity(xs, d));
        } else {
            // Non-conduit capacity (pump speed, regulator opening):
            // Legacy preserves last value — multiply by (n_steps+1) so that
            // division by n_steps in applyAvgResults yields the last value
            // (output.c:889-895; float times int, in float).
            avg_.link_capacity[uj] =
                static_cast<float>(ctx_.links.setting[uj]) * static_cast<float>(avg_.n_steps + 1);
        }
    }

    ++avg_.n_steps;
}

// ============================================================================
// applyAvgResults() — write averaged node/link values into a snapshot
// ============================================================================

void SWMMEngine::applyAvgResults(SimulationSnapshot& snap) noexcept {
    if (avg_.n_steps <= 0)
        return;
    // Legacy output_saveAvgResults (output.c:907-951): REAL4 slot divided by
    // Nsteps in float arithmetic. The results are DISPLAY-unit values, so
    // this must run AFTER convertSnapshotToDisplay — the doubles written
    // here hold exact float32 values that the writer's final float cast
    // reproduces bit-for-bit.
    const float n = static_cast<float>(avg_.n_steps);

    // Average node results (direction/units already in the accumulators)
    for (int j = 0; j < ctx_.n_nodes(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        snap.nodes.depth[uj] = avg_.node_depth[uj] / n;
        snap.nodes.head[uj] = avg_.node_head[uj] / n;
        snap.nodes.volume[uj] = avg_.node_volume[uj] / n;
        snap.nodes.lateral_inflow[uj] = avg_.node_lat_inflow[uj] / n;
        snap.nodes.total_inflow[uj] = avg_.node_total_inflow[uj] / n;
        snap.nodes.overflow[uj] = avg_.node_overflow[uj] / n;
    }

    // Average link results
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        snap.links.flow[uj] = avg_.link_flow[uj] / n;
        snap.links.depth[uj] = avg_.link_depth[uj] / n;
        snap.links.velocity[uj] = avg_.link_velocity[uj] / n;
        snap.links.volume[uj] = avg_.link_volume[uj] / n;
        snap.links.capacity[uj] = avg_.link_capacity[uj] / n;
    }

    // Reset for next report period
    avg_.reset();
}

int SWMMEngine::end() noexcept {
    if (split_ && split_->material_pair && split_->material_pair->transporting)
        return SWMM_ERR_LIFECYCLE;
    if (split_ && split_->material && split_->material_finalized && !split_->failed &&
        (!split_->material_issuer || !split_->material_issuer->failed()) &&
        (!split_->material_producer || !split_->material_producer->failed()))
        return SWMM_OK;
    if (materialEndBlocked())
        return SWMM_ERR_LIFECYCLE;
    if (split_ && split_->settled_reports &&
        (split_->failed || split_->awaiting_report || split_->reporting))
        return SWMM_ERR_LIFECYCLE;
#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_ && live_passive_exchange_->failed())
        return ctx_.error_code != SWMM_OK ? ctx_.error_code : SWMM_ERR_WRONG_STATE;
#endif
    if (ctx_.state != EngineState::RUNNING && ctx_.state != EngineState::ENDED) {
        // A failed run sits in ERROR_STATE holding the root-cause message.
        // Callers (GUI, CLI, swmm_engine_run) call end() unconditionally on
        // their teardown path, so a wrong-state set_error here would clobber
        // the reason swmm_get_last_error_msg reports. Preserve it.
        if (ctx_.state == EngineState::ERROR_STATE)
            return (ctx_.error_code != SWMM_OK) ? ctx_.error_code : SWMM_ERR_WRONG_STATE;
        set_error(SWMM_ERR_WRONG_STATE, "swmm_engine_end: engine must be running or ended");
        return SWMM_ERR_WRONG_STATE;
    }

#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_ && live_passive_exchange_->preflightsHistory()) {
        try {
            checkLivePassiveExchange();
        } catch (const std::exception& error) {
            live_passive_exchange_->fail("Live history preflight final profile changed.");
            set_error(SWMM_ERR_WRONG_STATE, error.what());
            return SWMM_ERR_WRONG_STATE;
        }
        if (surface_router_.pending_dt_ > 0 &&
            !live_passive_exchange_->preflightHistory(ctx_, false))
            return SWMM_ERR_WRONG_STATE;
    }
#endif

    if (process_component_host_) {
        try {
            process_component_host_->finish();
        } catch (const std::exception& error) {
            set_error(SWMM_ERR_PLUGIN, error.what());
            return SWMM_ERR_PLUGIN;
        }
    }
    // A SAVE HOTSTART row that cannot be written fails the run once teardown is done.
    std::string hotstart_error;
    // A run ended before the step that finds it complete writes its
    // checkpoint-based end-of-run saves here, before teardown's partial 2D
    // flush, so clocks, water and energy describe the same accepted boundary.
    if (ctx_.state == EngineState::RUNNING)
        hotstart_error = writeEndOfRunCheckpointSaves();

#ifdef OPENSWMM_HAS_2D
    // Histories close at the last accepted engine checkpoint. Teardown may
    // flush a remaining surface batch, outside the accepted-step timeline.
    detachEngineSourceHistory();
#endif
    // Compute final GW storage for mass balance reporting
    {
        auto& gw = groundwater_.state();
        ctx_.mass_balance.gw_final_storage = 0.0;
        for (int i = 0; i < gw.n_subcatch; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (gw.total_depth[ui] <= 0.0)
                continue;
            double upper_d = gw.total_depth[ui] - gw.lower_depth[ui];
            double vol = gw.theta[ui] * upper_d + gw.porosity[ui] * gw.lower_depth[ui];
            double area = ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
            ctx_.mass_balance.gw_final_storage += vol * area;
        }
    }

    // D-NS1 (X6): summarize extraction clamps before the report renders,
    // so the counts reach the .rpt warning block (gates read
    // ctx.warnings directly, so .rpt ordering is not load-bearing).
    quality::summarizeNegativeSourceClamps(ctx_);

    // Routing time step histogram: only as the fallback for a run whose
    // intervals were never set. Rebuilding from the observed min/max relabels
    // bins the counts were not taken with; legacy prints stats_open's.
    if (ctx_.routing_stats.step_intervals[0] <= 0.0)
        ctx_.routing_stats.build_histogram();

    // Publish the FV solver's cumulative counters into the context so the
    // report plugin can print them — IReportPlugin only ever sees a
    // SimulationContext, never the Router. Exactly the 2D pattern
    // (SurfaceRouter2D::finalize -> mass_balance_2d.solver_*), except the FV
    // solver's counters survive finalize(), so ordering here is free.
    // The nsteps > 0 test is load-bearing: INetworkSolver::run_stats() defaults
    // to a ZEROED struct, so a backend carrying no counters returns nsteps == 0
    // — not the -1 the report block treats as "skip me". Leaving the sentinel
    // in place for that case is what keeps the block from printing a row of
    // zeros, which reads as "the solver did nothing" instead of "nobody
    // counted".
    if (const auto* fv = router_.fvSolver(); fv != nullptr && fv->run_stats().nsteps > 0) {
        const auto s = fv->run_stats();
        auto& rs = ctx_.routing_stats;
        rs.fv_backend = router_.fvBackend();
        if (const std::string fallback = router_.fvDeviceFallbackSummary(); !fallback.empty())
            push_report_warning(fallback, WARN_FV_OPTION_INERT);
        rs.fv_nsteps = s.nsteps;
        rs.fv_nflux = s.nflux;
        rs.fv_avg_h = s.avg_h;
        rs.fv_last_h = s.last_h;
        rs.fv_min_h = s.min_h;
        rs.fv_active_min = s.active_frac_min;
        rs.fv_active_mean = s.active_frac_mean;
        rs.fv_active_max = s.active_frac_max;
        rs.fv_n_tiers = s.n_tiers;
        for (int k = 0; k < s.n_tiers && k < 8; ++k)
            rs.fv_tier_cells[k] = s.tier_cells[k];
        rs.fv_dt_argmin_pressurized = s.dt_argmin_pressurized;
        rs.fv_dt_argmin_band = s.dt_argmin_band;
        rs.fv_dt_argmin_free = s.dt_argmin_free;
        rs.fv_dt_argmin_node = s.dt_argmin_node;
        rs.fv_macro_cycles = s.n_macro_cycles;
        rs.fv_macro_rejected = s.n_macro_rejected;
    }

    // Finalize per-element max stats for report (top-5 CFL-critical, flow turns,
    // non-convergence — matching legacy stats_findMaxStats)
#ifdef OPENSWMM_HAS_2D
    if (split_ && split_->role == SWMM_SPLIT_NETWORK && !split_->finished)
        try {
            splitExchange(SWMM_SPLIT_FINISH, 0);
            split_->finished = true;
        } catch (const std::exception& error) {
            set_error(SWMM_ERR_PLUGIN, error.what());
            return SWMM_ERR_PLUGIN;
        }
    // Finalize 2D surface routing module BEFORE the max-stats finalize: the
    // partial-window flush advances the 2D state and books its exchanges, so
    // the statistics/reports must read the post-flush state, not a snapshot
    // taken one window early.
    if (live_passive_exchange_ || (split_ && split_->material)) {
        try {
            if (live_passive_exchange_)
                checkLivePassiveExchange();
            surface_router_.finalize(ctx_);
        } catch (const std::exception& error) {
            if (live_passive_exchange_)
                live_passive_exchange_->fail("Live passive exchange final flush failed.");
            if (split_ && split_->material) {
                split_->failed = true;
                if (split_->material_producer)
                    split_->material_producer->fail("Material final flush failed.");
            }
            set_error(SWMM_ERR_WRONG_STATE, error.what());
            return SWMM_ERR_WRONG_STATE;
        }
    } else {
        surface_router_.finalize(ctx_);
    }

    if (rom1d_csv_.is_open()) {
        rom1d_csv_.close();
    }
    if (rom1d_nl_enabled_ && rom1d_pg_.stats.solves > 0) {
        // PH_STORES_AND_PORTS §3: a fallback that silently rescues a method is not allowed.
        const auto& st = rom1d_pg_.stats;
        std::printf("[PH-ports] member solves %ld, Newton iterations %ld (Armijo rejected %ld, kink-bounded %ld (per node %ld), active-set re-solves %ld, fp-floor converged %ld), "
                    "Jacobi fallbacks %ld (anomaly; not converged %ld, member-steps rejected %ld), "
                    "zero-data exits %ld, k x k factorisations %ld (k <= %ld), sparse factorisations %ld, L factorisations %ld, L solves %ld, "
                    "admitted nodes %zu, links on a monotone envelope %zu, "
                    "store member-steps > 0.05 ft below invert %ld (deepest %.3f ft), largest storage rescale %.3g\n",
                    st.solves, st.newton_iters, st.armijo_failures, st.kink_bounded, st.node_bounded, st.side_switches, st.fp_floor_converged, st.jacobi_fallbacks, st.jacobi_failed, rom1d_pg_rejected_, st.zero_exits,
                    st.factorisations, st.k_max, st.sparse_factorisations, st.l_factorisations, st.l_solves,
                    rom1d_nl_nodes_.size(), rom1d_pg_envelope_links_.size(), rom1d_pg_below_floor_, rom1d_pg_min_depth_, rom1d_pg_rescale_max_);
        // Where: a store drained below its invert through a linear (plane) edge,
        // which has no floor (the drowned-pipe line, note §1.2 kind 3).
        std::vector<std::size_t> worst;
        for (std::size_t a = 0; a < rom1d_pg_below_floor_node_.size(); ++a)
            if (rom1d_pg_below_floor_node_[a] > 0) worst.push_back(a);
        std::sort(worst.begin(), worst.end(), [&](std::size_t x, std::size_t y) {
            return rom1d_pg_below_floor_node_[x] > rom1d_pg_below_floor_node_[y]; });
        if (!worst.empty()) {
            std::printf("[PH-ports] below invert by node:");
            for (std::size_t k = 0; k < worst.size() && k < 8; ++k)
                std::printf(" %s %ld", ctx_.node_names.name_of(rom1d_active_map_[worst[k]]).c_str(),
                            rom1d_pg_below_floor_node_[worst[k]]);
            std::printf("\n");
        }
        // O-8: every active node, store or linear, and the deficits carried into admission.
        auto byNode = [&](const char* what, const std::vector<long>& cnt) {
            std::vector<std::size_t> w;
            for (std::size_t a = 0; a < cnt.size(); ++a)
                if (cnt[a] > 0) w.push_back(a);
            std::sort(w.begin(), w.end(), [&](std::size_t x, std::size_t y) { return cnt[x] > cnt[y]; });
            if (w.empty()) return;
            std::printf("[PH-ports] %s by node:", what);
            for (std::size_t k = 0; k < w.size() && k < 8; ++k)
                std::printf(" %s %ld", ctx_.node_names.name_of(rom1d_active_map_[w[k]]).c_str(), cnt[w[k]]);
            std::printf("\n");
        };
        std::printf("[PH-ports] admission closure added %ld nodes; any node: member-steps > 0.05 ft below invert %ld (deepest %.3f ft); "
                    "members already below invert when admitted %ld\n",
                    rom1d_cl_added_, rom1d_pg_below_all_, rom1d_pg_min_all_, rom1d_pg_admit_below_);
        byNode("any node below invert", rom1d_pg_below_all_node_);
        std::printf("[PH-ports] of those, below invert only through the per-member correction (shared-plane level >= -0.05 ft): %ld member-steps, deepest %.3f ft\n",
                    rom1d_pg_below_corr_, rom1d_pg_min_corr_);
        byNode("correction-only below invert", rom1d_pg_below_corr_node_);
        byNode("admitted below invert", rom1d_pg_admit_below_node_);
        for (int j : rom1d_pg_envelope_links_) std::printf("[PH-ports] monotone envelope on link %s\n", ctx_.link_names.name_of(j).c_str());
        std::fflush(stdout);
    }
    if (!rom1d_tie_log_.empty() || rom1d_psi_max_ > 0.0) {
        std::printf("[L9] max |Psi| of the Manning plane %.3f (internal ft per unit coefficient); largest lag tau %.0f s\n", rom1d_psi_max_, rom1d_lag_tau_max_);
        for (const auto& [full, tt] : rom1d_tie_log_)
            std::printf("[L9] tied manhole %s first %.0f s last %.0f s\n", ctx_.node_names.name_of(full).c_str(), tt.first, tt.second);
        std::fflush(stdout);
    }
    if (!rom1d_sink_cnt_.empty()) {
        // O-16 sink counter (OPENSWMM_ADD_SINK_REPORT=1): the plane's low side.
        std::vector<std::size_t> w;
        long tot = 0;
        double deep = 0.0;
        for (std::size_t a = 0; a < rom1d_sink_cnt_.size(); ++a) {
            tot += rom1d_sink_cnt_[a];
            deep = std::min(deep, rom1d_sink_min_[a]);
            if (rom1d_sink_cnt_[a] > 0) w.push_back(a);
        }
        std::sort(w.begin(), w.end(), [&](std::size_t x, std::size_t y) { return rom1d_sink_cnt_[x] > rom1d_sink_cnt_[y]; });
        std::printf("[ADD-sinks] member-steps > 0.05 ft below invert %ld (deepest %.3f ft) at %zu nodes\n", tot, deep, w.size());
        for (std::size_t k = 0; k < w.size() && k < 12; ++k)
            std::printf("[ADD-sinks] %s %ld deepest %.3f ft, highest member above main %.3f ft\n",
                        ctx_.node_names.name_of(rom1d_active_map_[w[k]]).c_str(), rom1d_sink_cnt_[w[k]],
                        rom1d_sink_min_[w[k]], rom1d_sink_max_[w[k]]);
        if (const char* nl = std::getenv("OPENSWMM_ADD_SINK_NODES")) {
            std::string all(nl), tok;
            for (std::size_t k = 0; k <= all.size(); ++k) {
                if (k == all.size() || all[k] == ',') {
                    const int full = ctx_.node_names.find(tok);
                    const int a = (full >= 0 && rom1d_ && full < static_cast<int>(rom1d_->full_to_active.size()))
                                      ? rom1d_->full_to_active[static_cast<std::size_t>(full)] : -1;
                    if (a >= 0 && static_cast<std::size_t>(a) < rom1d_sink_cnt_.size())
                        std::printf("[ADD-sinks] node %s %ld deepest %.3f ft, highest member above main %.3f ft\n", tok.c_str(),
                                    rom1d_sink_cnt_[static_cast<std::size_t>(a)], rom1d_sink_min_[static_cast<std::size_t>(a)],
                                    rom1d_sink_max_[static_cast<std::size_t>(a)]);
                    tok.clear();
                } else tok.push_back(all[k]);
            }
        }
        std::fflush(stdout);
    }
    if (wq_csv_.is_open()) {
        wq_csv_.close();
    }
    if (rom_diag_csv_.is_open()) {
        rom_diag_csv_.close();
    }
    if (rom_threshold_csv_.is_open()) {
        rom_threshold_csv_.close();
    }
#endif

    // Benchmark aid: attribute wall time between the 2D solve, its window
    // overhead (rainfall/coupling assembly), and the 1D routing step. Gated
    // by OPENSWMM_PERF so normal runs are unaffected. (See core/PerfTimers.hpp.)
    if (std::getenv("OPENSWMM_PERF") != nullptr) {
        std::fprintf(stderr,
                     "[PERF] 2D-window=%.2fs (2D-advance=%.2fs, 2D-overhead=%.2fs)  "
                     "1D-step=%.2fs\n",
                     openswmm::perf::sec_2d_window, openswmm::perf::sec_2d_advance,
                     openswmm::perf::sec_2d_window - openswmm::perf::sec_2d_advance,
                     openswmm::perf::sec_1d_step);
    }

    ctx_.finalize_max_stats();

    // SAVE HOTSTART (end-of-run entries): write the final state to each
    // SAVE HOTSTART file with no datetime suffix, matching legacy swmm_end →
    // hotstart_close (hotstart.c). Dated rows were written by step() when
    // the clock reached them; one the run never reached is reported, not
    // written.
    // Gap E: a hotstart carries state, not geometry. Warn rather than write a
    // file that would silently reload the .inp section under the changed run's
    // depths. Serialising the boundary chain would need a new .hsf version the
    // legacy reader could not consume, so the limitation is documented and
    // announced instead of half-solved.
    if (!ctx_.xsect_runtime_changed_links.empty() && !ctx_.files.hotstart_saves.empty()) {
        ctx_.warnings.push_back(
            "SAVE HOTSTART: " + std::to_string(ctx_.xsect_runtime_changed_links.size()) +
            " link(s) had their cross-section changed at run time. Hot start "
            "files do not carry geometry, so reloading this file restores the "
            "input-file cross-sections under these depths. Re-apply the "
            "polygons after loading.");
    }
    for (std::size_t k = 0; k < ctx_.files.hotstart_saves.size(); ++k) {
        const auto& entry = ctx_.files.hotstart_saves[k];
        if (entry.datetime == 0.0) {
            // Rows that need the engine checkpoint, and the rows of a 2D model, were written
            // before teardown (writeEndOfRunCheckpointSaves).
            if (!endOfRunNeedsCheckpoint() && !surface_hotstart_ && hotstart_error.empty())
                hotstart_error = writeHotstartSave(entry);
        } else if (k >= hotstart_save_done_.size() || !hotstart_save_done_[k]) {
            int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
            datetime::decodeDate(entry.datetime, y, mo, d);
            datetime::decodeTime(entry.datetime, h, mi, sec);
            char when[32];
            std::snprintf(when, sizeof when, "%02d/%02d/%04d %02d:%02d:%02d", mo, d, y, h, mi, sec);
            ctx_.warnings.push_back(
                "SAVE HOTSTART: '" +
                (!entry.path.absolute.empty() ? entry.path.absolute : entry.path.original) +
                "' was not written; the run ended before its save time " + when + ".");
        }
    }

    // Phase 5: drain and join the IO thread (all writes must complete first)
    io_thread_.stop();

    // Phase 4: finalize plugins (flush/close output files)
    const int pluginResult = plugins_.empty() ? 0 : plugins_.finalize_all(ctx_);
    ctx_.state = EngineState::ENDED;
    if (pluginResult != 0) {
        set_error(SWMM_ERR_PLUGIN,
                  plugin_io_error(plugins_, "Cannot finish writing results").c_str());
        return SWMM_ERR_PLUGIN;
    }
    if (restart_store_) {
        if (hotstart_error.empty())
            hotstart_error = restart_store_->finishRun(ctx_.run_id);
        restart_store_.reset();
    }
    if (!hotstart_error.empty()) {
        set_error(CFFI_ERR_HOTSTART, hotstart_error.c_str());
        return CFFI_ERR_HOTSTART;
    }
    if (split_ && split_->material)
        split_->material_finalized = true;
    return SWMM_OK;
}

// ============================================================================
// writeHotstartSave() — one SAVE HOTSTART row, end of run or dated
// ============================================================================
//
// A row's LEGACY / NATIVE keyword picks the format; without one (AUTO) it is
// legacy .hsf, or native when node LIDs need it. Either round-trips through
// USE HOTSTART, which reads the file's stamp.

std::string SWMMEngine::writeDueHotstartSaves() {
    // Each dated row is written once, from the state at the end of the first
    // step that reaches its time, the same test legacy hotstart_save() makes.
    for (std::size_t k = 0; k < ctx_.files.hotstart_saves.size(); ++k) {
        const auto& entry = ctx_.files.hotstart_saves[k];
        if (entry.datetime == 0.0 || k >= hotstart_save_done_.size() || hotstart_save_done_[k])
            continue;
        const double due_ms = (entry.datetime - ctx_.options.start_date) * constants::MSEC_PER_DAY;
        if (ctx_.elapsed_ms + 1.0 < due_ms)
            continue;
        if (auto error = writeHotstartSave(entry); !error.empty())
            return error;
        hotstart_save_done_[k] = 1;
    }
    return {};
}

std::string SWMMEngine::writeHotstartSave(const HotstartSaveEntry& entry) {
    const std::string& sp =
        !entry.path.absolute.empty() ? entry.path.absolute : entry.path.original;
    if (sp.empty())
        return {};
    if (!HotStartManager::may_write_hotstart(sp))
        return "SAVE HOTSTART: " + HotStartManager::last_io_error();
    const bool lid_restart =
        std::any_of(ctx_.node_subtypes.storages.lid.begin(), ctx_.node_subtypes.storages.lid.end(),
                    [](const auto& c) { return c.control >= 0; });
    // Frozen ground carries slab state that only the full checkpoint holds.
    bool full_continuation = ctx_.options.heat_transport || ctx_.frozen_ground.enabled();
#ifdef OPENSWMM_HAS_2D
    full_continuation |= surface_router_.subsurface().independentClock();
#endif
    const bool native = !hotstartSaveIsLegacy(entry);
    int rc = 0;
    if (native) {
        std::unique_ptr<HotStartFile> hs;
        // As swmm_hotstart_save: the V15 file when a full engine checkpoint
        // is attached, otherwise the record-based one (which refuses coupled
        // mesh/ground heat with its own message).
        if (full_continuation && checkpoint_enabled_) {
            std::string snapshot;
            const std::string error = checkpointBytes(snapshot, false);
            if (!error.empty())
                return "SAVE HOTSTART: '" + sp + "': incomplete native continuation: " + error;
            hs.reset(HotStartManager::save_with_engine_checkpoint(ctx_, &runoff_, &groundwater_, sp,
                                                                  snapshot));
        } else {
            hs.reset(HotStartManager::save(ctx_, sp));
        }
        rc = hs ? 0 : 1;
    } else {
        if (lid_restart)
            ctx_.warnings.push_back("SAVE HOTSTART: '" + sp +
                                    "' is LEGACY; a legacy SWMM5 file carries no LID state.");
        const auto runoff = legacyRunoffSection();
        rc = HotStartManager::save_legacy_routing(sp, ctx_, &runoff);
    }
    if (rc != 0)
        return "SAVE HOTSTART: '" + sp + "' was not written: " + HotStartManager::last_io_error();
    return {};
}

bool SWMMEngine::hotstartSaveIsLegacy(const HotstartSaveEntry& entry) const {
    if (entry.format != HotstartFormat::AUTO)
        return entry.format == HotstartFormat::LEGACY;
    const bool lid_restart =
        std::any_of(ctx_.node_subtypes.storages.lid.begin(), ctx_.node_subtypes.storages.lid.end(),
                    [](const auto& c) { return c.control >= 0; });
    bool full_continuation = ctx_.options.heat_transport || ctx_.frozen_ground.enabled();
#ifdef OPENSWMM_HAS_2D
    full_continuation |= surface_router_.subsurface().independentClock();
    // A 2D surface saves natively: the native file holds it (V20), the SWMM 5 file cannot.
    full_continuation |= surface_hotstart_ || surface_router_.isActive();
#endif
    return !(lid_restart || full_continuation || ctx_.options.water_age);
}

bool SWMMEngine::endOfRunNeedsCheckpoint() const {
    bool full_continuation = ctx_.options.heat_transport || ctx_.frozen_ground.enabled();
#ifdef OPENSWMM_HAS_2D
    full_continuation |= surface_router_.subsurface().independentClock();
#endif
    return full_continuation && checkpoint_enabled_;
}

std::string SWMMEngine::writeEndOfRunCheckpointSaves() {
    if (end_checkpoint_saves_done_)
        return {};
    end_checkpoint_saves_done_ = true;
#ifdef OPENSWMM_HAS_2D
    // Plan W4: a save or an END record of a 2D model holds the surface at the run's end, so the
    // surface's last partial sync batch closes before the file is written (teardown's finalize
    // would flush it after, leaving the file one batch short of the final storage). The
    // checkpoint-based rows and an attached source history keep the accepted-step order.
    if (surface_hotstart_ && surface_router_.isActive() && !endOfRunNeedsCheckpoint() &&
        !restartNeedsCheckpoint() && !engine_source_history_ &&
        ((restart_store_ && restart_end_) ||
         std::any_of(ctx_.files.hotstart_saves.begin(), ctx_.files.hotstart_saves.end(),
                     [](const HotstartSaveEntry& e) { return e.datetime == 0.0; }))) {
        try {
            surface_router_.flushFinalBatch(ctx_);
        } catch (const std::exception& e) {
            return std::string("SAVE HOTSTART: the 2D surface's final batch failed: ") + e.what();
        }
    }
#endif
    if (restart_store_ && restart_end_) {
        restart_end_ = false;
        if (auto error = recordRestart(0.0); !error.empty())
            return error;
    }
    // The checkpoint-based rows, and (plan W4) the rows of a 2D model: the native file takes the
    // surface from the router, which the teardown's finalize makes inactive.
    if (endOfRunNeedsCheckpoint() || surface_hotstart_)
        for (const auto& entry : ctx_.files.hotstart_saves)
            if (entry.datetime == 0.0)
                if (auto error = writeHotstartSave(entry); !error.empty())
                    return error;
    return {};
}

// ============================================================================
// [RESTART] — restore from, and record into, GeoPackage and HDF5 files
// ============================================================================

namespace {

std::string pathOf(const FilePathPair& p) {
    return !p.absolute.empty() ? p.absolute : p.original;
}

/** True when two paths name the same file, compared after resolving them. */
bool samePath(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty())
        return false;
    std::error_code ec;
    const auto x = std::filesystem::weakly_canonical(io::utf8_path(a), ec);
    const auto y = std::filesystem::weakly_canonical(io::utf8_path(b), ec);
    return x == y;
}

std::string restartModeName(RestartMode m) {
    return m == RestartMode::CONTINUE ? "CONTINUE" : "INITIAL_CONDITIONS";
}

} // namespace

bool SWMMEngine::restartNeedsCheckpoint() const {
    if (ctx_.restart_receipt.mode == "CONTINUE")
        return true;
    if (ctx_.restart.record_file.empty())
        return false;
    bool full_continuation = ctx_.options.heat_transport || !ctx_.frozen_ground.rows.empty();
#ifdef OPENSWMM_HAS_2D
    full_continuation |= surface_router_.subsurface().independentClock();
#endif
    return ctx_.restart.record_continuation || full_continuation;
}

std::string SWMMEngine::validateRestartSpec() const {
    const auto& r = ctx_.restart;
    const std::string source = pathOf(r.source_file);
    const std::string record = pathOf(r.record_file);
    if (!source.empty() && !ctx_.files.hotstart_use_path.empty())
        return "[RESTART] SOURCE_FILE and [FILES] USE HOTSTART cannot both start the run";
    if (!source.empty() && r.source_record.empty())
        return "[RESTART] SOURCE_RECORD is required with SOURCE_FILE: a record ID or LATEST";
    if (record.empty()) {
        if (r.record_format != RestartFormat::NONE || !r.record_at.empty() ||
            r.record_every > 0.0 || r.record_continuation)
            return "[RESTART] RECORD_FILE is required to record restart states";
        return {};
    }
    if (r.record_format == RestartFormat::NONE)
        return "[RESTART] RECORD_FORMAT is required with RECORD_FILE: GEOPACKAGE or HDF5";
    if (samePath(record, source))
        return "[RESTART] RECORD_FILE and SOURCE_FILE must be different files";
    for (const std::string& other : {ctx_.inp_file_path, rpt_path_, out_path_})
        if (samePath(record, other))
            return "[RESTART] RECORD_FILE '" + record +
                   "' is also the run's input, report or output file";
#ifdef OPENSWMM_HAS_2D
    if (samePath(record, surface_router_.options().output_file))
        return "[RESTART] RECORD_FILE '" + record + "' is also the 2D output file";
#endif
    for (const double at : r.record_at)
        if (at > 0.0 && (at < ctx_.options.start_date || at > ctx_.options.end_date))
            return "[RESTART] a RECORD_AT time is outside the simulation period";
    return {};
}

std::string SWMMEngine::restoreRestartSource(std::unique_ptr<HotStartFile>& hs) {
    const auto& r = ctx_.restart;
    const std::string path = pathOf(r.source_file);
    const auto kind = restart::probe(path);
    if (kind == restart::Backend::NONE)
        return "[RESTART] SOURCE_FILE '" + path + "' does not exist or is empty";
    if (kind != restart::Backend::GEOPACKAGE && kind != restart::Backend::HDF5)
        return "[RESTART] SOURCE_FILE '" + path +
               "' is not a GeoPackage or HDF5 file; a hot start file goes in [FILES] USE HOTSTART";
    std::string error;
    auto store = restart::openStore(path, kind, false, error);
    if (!store)
        return "[RESTART] " + error;
    restart::Catalog catalog;
    if (error = store->catalog(catalog); !error.empty())
        return "[RESTART] " + error;
    if (catalog.runs.empty())
        return "[RESTART] '" + path + "' holds no restart records";

    const std::pair<restart::RunInfo, std::vector<restart::RecordInfo>>* run = nullptr;
    if (r.source_run.empty()) {
        if (catalog.runs.size() != 1)
            return "[RESTART] '" + path + "' holds " + std::to_string(catalog.runs.size()) +
                   " runs; choose one with SOURCE_RUN";
        run = &catalog.runs.front();
    } else {
        for (const auto& candidate : catalog.runs)
            if (candidate.first.run_id == r.source_run)
                run = &candidate;
        if (!run)
            return "[RESTART] '" + path + "' has no run " + r.source_run;
    }
    const restart::RecordInfo* rec = nullptr;
    if (r.source_record == "LATEST") {
        for (const auto& candidate : run->second)
            if (candidate.status == "complete")
                rec = &candidate;
        if (!rec)
            return "[RESTART] run " + run->first.run_id + " has no complete record";
    } else {
        for (const auto& candidate : run->second)
            if (candidate.record_id == r.source_record)
                rec = &candidate;
        if (!rec)
            return "[RESTART] run " + run->first.run_id + " has no record " + r.source_record;
        if (rec->status != "complete")
            return "[RESTART] record " + rec->record_id + " is not complete";
    }
    if (rec->platform != restart::platformTag())
        return "[RESTART] record " + rec->record_id + " was written on " + rec->platform +
               "; this engine runs on " + restart::platformTag();

    bool needs_checkpoint = ctx_.options.heat_transport || ctx_.frozen_ground.enabled();
#ifdef OPENSWMM_HAS_2D
    needs_checkpoint |= surface_router_.subsurface().independentClock();
#endif
    if (r.mode == RestartMode::CONTINUE) {
        if (!rec->continuation)
            return "[RESTART] record " + rec->record_id +
                   " carries no engine checkpoint, so it cannot CONTINUE; it was recorded "
                   "without RECORD_CONTINUATION YES";
        if (rec->engine_version != OPENSWMM_VERSION_FULL)
            return "[RESTART] record " + rec->record_id + " was written by engine " +
                   rec->engine_version + "; continuing needs the same engine (" +
                   OPENSWMM_VERSION_FULL + ")";
    } else if (needs_checkpoint) {
        return "[RESTART] INITIAL_CONDITIONS cannot carry heat, frozen ground or an independent "
               "groundwater clock; use MODE CONTINUE with a continuation record";
    }

    std::string bytes;
    if (error = store->read(run->first.run_id, rec->record_id, bytes); !error.empty())
        return "[RESTART] " + error;
    hs = std::make_unique<HotStartFile>();
    const std::string label = path + " " + run->first.run_id + " " + rec->record_id;
    if (!HotStartManager::decode(*hs, bytes, label))
        return "[RESTART] " + HotStartManager::last_io_error();
    // Initial conditions take the object state only; the target keeps its clock.
    if (r.mode == RestartMode::INITIAL_CONDITIONS)
        hs->engine_checkpoint.clear();
    else if (hs->engine_checkpoint.empty())
        return "[RESTART] record " + rec->record_id + " carries no engine checkpoint";

    ctx_.restart_receipt = {path, run->first.run_id, rec->record_id, restartModeName(r.mode),
                            rec->binary_output};
    return {};
}

std::string SWMMEngine::beginRestartRecording() {
    restart_store_.reset();
    restart_due_.clear();
    restart_next_ = 0;
    restart_ordinal_ = 0;
    restart_end_ = false;
    const auto& r = ctx_.restart;
    const std::string path = pathOf(r.record_file);
    if (path.empty())
        return {};
    const auto backend = r.record_format == RestartFormat::HDF5 ? restart::Backend::HDF5
                                                                : restart::Backend::GEOPACKAGE;
    // The format is chosen, never inferred; an existing file must already be one.
    const auto kind = restart::probe(path);
    if (kind != restart::Backend::NONE && kind != backend)
        return "[RESTART] RECORD_FILE '" + path + "' exists and is not a " +
               restart::backendName(backend) + " file; it was left unchanged";
    std::string error;
    auto store = restart::openStore(path, backend, true, error);
    if (!store)
        return "[RESTART] " + error;
    restart::RunInfo run;
    run.run_id = ctx_.run_id;
    run.created_at = restart::utcNow();
    run.engine_version = OPENSWMM_VERSION_FULL;
    run.parent_run_id = ctx_.restart_receipt.run_id;
    run.parent_record_id = ctx_.restart_receipt.record_id;
    run.restart_mode = ctx_.restart_receipt.mode;
    run.restart_source = ctx_.restart_receipt.source;
    if (error = store->beginRun(ctx_, run); !error.empty())
        return "[RESTART] " + error;

    const double total_ms =
        (ctx_.options.end_date - ctx_.options.start_date) * constants::MSEC_PER_DAY;
    for (const double at : r.record_at) {
        if (at <= 0.0)
            restart_end_ = true;
        else
            restart_due_.emplace_back((at - ctx_.options.start_date) * constants::MSEC_PER_DAY, at);
    }
    if (r.record_every > 0.0)
        for (int k = 1; k * r.record_every * 1000.0 < total_ms - 1.0; ++k)
            restart_due_.emplace_back(k * r.record_every * 1000.0,
                                      ctx_.options.start_date +
                                          k * r.record_every / constants::SEC_PER_DAY);
    if (r.record_at.empty() && r.record_every <= 0.0)
        restart_end_ = true;
    std::sort(restart_due_.begin(), restart_due_.end());
    // A continued run starts later; times already passed were the source run's.
    while (restart_next_ < restart_due_.size() &&
           restart_due_[restart_next_].first <= ctx_.elapsed_ms + 1.0)
        ++restart_next_;
    restart_store_ = std::move(store);
    return {};
}

std::string SWMMEngine::recordRestart(double requested) {
    bool full_continuation = ctx_.options.heat_transport || ctx_.frozen_ground.enabled();
#ifdef OPENSWMM_HAS_2D
    full_continuation |= surface_router_.subsurface().independentClock();
#endif
    std::string bytes;
    std::unique_ptr<HotStartFile> hs;
    if ((ctx_.restart.record_continuation || full_continuation) && checkpoint_enabled_) {
        std::string snapshot;
        // With binary results the checkpoint carries the output written so far.
        if (const auto error = checkpointBytes(snapshot); !error.empty())
            return "[RESTART] cannot capture a continuation record: " + error;
        try {
            snapshot = wrapContinuationRecord(std::move(snapshot),
                                              ctx_.options.start_date +
                                                  ctx_.elapsed_ms / constants::MSEC_PER_DAY);
        } catch (const std::exception& e) {
            return std::string("[RESTART] cannot capture a continuation record: ") + e.what();
        }
        hs.reset(HotStartManager::save_with_engine_checkpoint(ctx_, &runoff_, &groundwater_, {},
                                                              snapshot, &bytes));
    } else {
        hs.reset(HotStartManager::save(ctx_, {}, &bytes));
    }
    if (!hs)
        return "[RESTART] cannot capture a restart state: " + HotStartManager::last_io_error();
    restart::RecordInfo record;
    record.ordinal = ++restart_ordinal_;
    char id[24];
    std::snprintf(id, sizeof id, "rec_%06d", record.ordinal);
    record.record_id = id;
    record.created_at = restart::utcNow();
    record.model_datetime = ctx_.options.start_date + ctx_.elapsed_ms / constants::MSEC_PER_DAY;
    record.elapsed_seconds = ctx_.elapsed_ms / 1000.0;
    record.requested_datetime = requested;
    record.hsf_version = static_cast<int>(hs->header.version);
    record.continuation = !hs->engine_checkpoint.empty();
    record.binary_output = record.continuation && checkpoint_output_;
    record.platform = restart::platformTag();
    record.engine_version = OPENSWMM_VERSION_FULL;
    if (const auto error = restart_store_->append(ctx_.run_id, record, bytes); !error.empty())
        return "[RESTART] " + error;
    return {};
}

std::string SWMMEngine::recordDueRestarts() {
    while (restart_store_ && restart_next_ < restart_due_.size() &&
           ctx_.elapsed_ms + 1.0 >= restart_due_[restart_next_].first) {
        if (auto error = recordRestart(restart_due_[restart_next_].second); !error.empty())
            return error;
        ++restart_next_;
    }
    return {};
}

// ============================================================================
// report()
// ============================================================================

int SWMMEngine::report() noexcept {
    if (ctx_.state != EngineState::ENDED) {
        // Same preservation as end(): never clobber a failed run's recorded
        // cause with a wrong-state complaint on the unconditional teardown path.
        if (ctx_.state == EngineState::ERROR_STATE)
            return (ctx_.error_code != SWMM_OK) ? ctx_.error_code : SWMM_ERR_WRONG_STATE;
        set_error(SWMM_ERR_WRONG_STATE, "swmm_engine_report: must call end() first");
        return SWMM_ERR_WRONG_STATE;
    }

    // Copy LID water balance results from solver groups into lid_usage for reporting
    {
        int n_usage = ctx_.lid_usage.count();
        const int n_groups = lid_.numGroups();
        for (int t = 0; t < n_groups; ++t) {
            const auto& g = lid_.group(t);
            for (int s = 0; s < g.count; ++s) {
                auto us = static_cast<std::size_t>(s);
                int ctrl_idx = (us < g.control_idx.size()) ? g.control_idx[us] : -1;
                int sc_idx = (us < g.subcatch_idx.size()) ? g.subcatch_idx[us] : -1;
                if (ctrl_idx < 0 || sc_idx < 0)
                    continue;
                // Find matching lid_usage entry
                for (int j = 0; j < n_usage; ++j) {
                    auto uj = static_cast<std::size_t>(j);
                    if (ctx_.lid_usage.lid_index[uj] == ctrl_idx &&
                        ctx_.lid_usage.subcatch_index[uj] == sc_idx) {
                        ctx_.lid_usage.wb_inflow[uj] =
                            (us < g.wb_inflow.size()) ? g.wb_inflow[us] : 0.0;
                        ctx_.lid_usage.wb_evap[uj] = (us < g.wb_evap.size()) ? g.wb_evap[us] : 0.0;
                        ctx_.lid_usage.wb_infil[uj] =
                            (us < g.wb_infil.size()) ? g.wb_infil[us] : 0.0;
                        ctx_.lid_usage.wb_surf_flow[uj] =
                            (us < g.wb_surf_flow.size()) ? g.wb_surf_flow[us] : 0.0;
                        ctx_.lid_usage.wb_drain_flow[uj] =
                            (us < g.wb_drain_flow.size()) ? g.wb_drain_flow[us] : 0.0;
                        ctx_.lid_usage.wb_init_vol[uj] =
                            (us < g.wb_init_vol.size()) ? g.wb_init_vol[us] : 0.0;
                        ctx_.lid_usage.wb_final_vol[uj] =
                            (us < g.wb_final_vol.size()) ? g.wb_final_vol[us] : 0.0;
                        break;
                    }
                }
            }
        }
    }

    // Gap #68: copy inlet stats into inlet_usages / inlet_diag for reporting
    if (ctx_.inlet_usages.count() > 0)
        inlet_.gatherStats(ctx_);

    ctx_.snowpacks.report_values.clear();
    SWMM_SnowLedger snowBook{};
    if (swmm_snow_get_ueb_ledger(static_cast<SWMM_Engine>(this), &snowBook) == SWMM_OK) {
        ctx_.snowpacks.report_values = {
            {"Subcatchment UEB initial water (m3)", snowBook.initial_m3},
            {"Subcatchment UEB precipitation (m3)", snowBook.precipitation_m3},
            {"Subcatchment UEB liquid outflow (m3)", snowBook.liquid_m3},
            {"Subcatchment UEB throughfall (m3)", snowBook.throughfall_m3},
            {"Subcatchment UEB sublimation (m3)", snowBook.sublimation_m3},
            {"Subcatchment UEB removal (m3)", snowBook.removed_m3},
            {"Subcatchment UEB transfer in (m3)", snowBook.transferred_m3},
            {"Subcatchment UEB stored water (m3)", snowBook.stored_m3},
            {"Subcatchment UEB water residual (m3)", snowBook.residual_m3},
            {"Subcatchment UEB initial energy (kJ)", snowBook.initial_energy_kj},
            {"Subcatchment UEB net energy input (kJ)", snowBook.net_energy_kj},
            {"Subcatchment UEB depletion remapping (kJ)", snowBook.geometry_energy_kj},
            {"Subcatchment UEB plowed energy out (kJ)", snowBook.plowed_energy_kj},
            {"Subcatchment UEB stored energy (kJ)", snowBook.stored_energy_kj},
            {"Subcatchment UEB energy residual (kJ)", snowBook.energy_residual_kj}};
    }
#ifdef OPENSWMM_HAS_2D
    const auto& meshSnow = surface_router_.state().snow;
    if (meshSnow.active()) {
        surface::MeshSnowLedger total;
        double energyResidual = 0;
        bool energy = false;
        for (int i = 0; i < int(meshSnow.ledgers().size()); ++i)
            if (meshSnow.owns(i)) {
                const auto& b = meshSnow.ledgers()[i];
                total.initial += b.initial;
                total.precipitation += b.precipitation;
                total.raw_precipitation += b.raw_precipitation;
                total.liquid += b.liquid;
                total.sublimation += b.sublimation;
                total.stored += b.stored;
                if (meshSnow.kind(i) == surface::SnowKind::Ueb) {
                    energy = true;
                    total.initial_energy += b.initial_energy;
                    total.net_energy += b.net_energy;
                    total.geometry_energy += b.geometry_energy;
                    total.stored_energy += b.stored_energy;
                    energyResidual += b.energyResidual();
                }
            }
        auto& rows = ctx_.snowpacks.report_values;
        rows.insert(rows.end(), {{"Mesh snow initial water (m3)", total.initial},
                                 {"Mesh raw precipitation (m3)", total.raw_precipitation},
                                 {"Mesh corrected precipitation (m3)", total.precipitation},
                                 {"Mesh snow liquid surface input (m3)", total.liquid},
                                 {"Mesh snow sublimation (m3)", total.sublimation},
                                 {"Mesh snow stored water (m3)", total.stored},
                                 {"Mesh snow water residual (m3)", total.residual()}});
        if (energy)
            rows.insert(rows.end(), {{"Mesh UEB initial energy (kJ)", total.initial_energy},
                                     {"Mesh UEB net energy input (kJ)", total.net_energy},
                                     {"Mesh UEB depletion remapping (kJ)", total.geometry_energy},
                                     {"Mesh UEB stored energy (kJ)", total.stored_energy},
                                     {"Mesh UEB energy residual (kJ)", energyResidual}});
    }
#endif

    // Phase 4: write summary reports via all report plugins
    const int pluginResult = plugins_.empty() ? 0 : plugins_.write_summary_all(ctx_);
    ctx_.state = EngineState::REPORTED;
    if (pluginResult != 0) {
        set_error(SWMM_ERR_PLUGIN,
                  plugin_io_error(plugins_, "Cannot write report summary").c_str());
        return SWMM_ERR_PLUGIN;
    }
    return SWMM_OK;
}

// ============================================================================
// close()
// ============================================================================

int SWMMEngine::close() noexcept {
    if (materialCloseBlocked())
        return SWMM_ERR_LIFECYCLE;
    if (split_ && split_->settled_reports && split_->reporting)
        return SWMM_ERR_LIFECYCLE;
#ifdef OPENSWMM_HAS_2D
    surface_router_.state_.live_passive_exchange = nullptr;
    surface_router_.live_passive_exchange_ = nullptr;
    live_passive_exchange_.reset();
#endif
    detachMaterialPeer();
    split_.reset();
    process_component_host_.reset();
    checkpoint_enabled_ = checkpoint_ready_ = false;
    material_checkpoint_network_ = false;
    checkpoint_output_ = false;
    binary_output_plugin_ = nullptr;
    checkpoint_model_.clear();
    pending_hotstart_checkpoint_.clear();
    hotstart_checkpoint_error_.clear();
#ifdef OPENSWMM_HAS_2D
    checkpoint_surface_output_ = false;
    runtime_water_driver_ = nullptr;
    surface_output_plugin_ = nullptr;
    detachEngineSourceHistory();
    source_delivery_.reset();
    source_stage_ = nullptr;
    source_totals_ = {};
#endif
    // Load-phase breakdown. Emitted here rather than from end() so it reports
    // for a bare open()+close() too — the benchmark harness times open alone,
    // open+initialize, and the full sequence. (See core/PerfTimers.hpp.)
    if (perf::enabled())
        perf::dump_load();

    // FV phase breakdown, only when the FV solver actually ran — an empty line
    // on a DYNWAVE run would be noise the harness has to filter.
    if (perf::enabled() && perf::value(perf::n_fv_substep) > 0)
        perf::dump_fv();
    perf::end_process_model(this);

    // Stop IO thread if still running (safe to call even if already stopped)
    io_thread_.stop();

    // A run that failed after open() never reaches end()/report(), so without
    // this flush the root cause would never reach the .rpt — the report
    // plugin's destructor only stamps the generic "[Report interrupted]"
    // footer. Record the fatal message alongside any accumulated errors and
    // write them out, mirroring write_open_failure_report() for open()-time
    // failures. Many set_error sites (hotstart, interface files) do not push
    // into ctx_.errors themselves, hence the append here.
    if (ctx_.state == EngineState::ERROR_STATE) {
        try {
            if (!ctx_.error_message.empty() && std::find(ctx_.errors.begin(), ctx_.errors.end(),
                                                         ctx_.error_message) == ctx_.errors.end())
                ctx_.errors.push_back(ctx_.error_message);
        } catch (...) {
            // Out-of-memory recording the error is non-fatal for close().
        }
        if (plugins_prepare_attempted_)
            plugins_.finalize_all(ctx_); // flushes into the open .rpt/.out
        else
            write_open_failure_report(); // .rpt was never opened — write one
    }
    plugins_prepare_attempted_ = false;

    // Close routing interface files
    iface_.closeFiles();

    // Close the RDII interface file (no-op if never opened)
    rdii_.setSaveFile(nullptr);
    rdii_iface_file_.close();

    // Phase 1b: close the runoff interface file (no-op if never opened).
    // Done before plugins_.unload_all so that any plugin holding the
    // runoff file open via swmm_runoff_iface_* sees a clean shutdown.
    closeRunoffIface();

    // Unload all dynamically loaded plugin libraries
    plugins_.unload_all();

    ctx_.state = EngineState::CLOSED;
    return SWMM_OK;
}

// ============================================================================
// subcatchSnowDepth — area-weighted snow pack SWE on a subcatchment (ft)
// ============================================================================

void SWMMEngine::advanceFrozenGround(double dt) {
    // Pervious snow water equivalent (ft) and covered fraction per subcatchment.
    const auto n = static_cast<std::size_t>(ctx_.n_subcatches());
    frost_snow_water_.assign(n, 0.0);
    frost_snow_cover_.assign(n, 0.0);
    if (!ctx_.options.ignore_snow_melt) {
        const auto& soa = snow_.state();
        const auto& ueb = ctx_.snowpacks.runtime.last;
        for (std::size_t i = 0; i < n; ++i) {
            const int pack = ctx_.subcatches.snowpack[i];
            if (pack < 0)
                continue;
            const std::size_t perv = i * snow::N_SUBAREAS + snow::SNOW_PERV;
            if (ctx_.snowpacks.config.modelFor(pack) == surface::SnowKind::Ueb) {
                // The energy-balance pack reports its cover; its water is the subcatchment's.
                frost_snow_water_[i] = ctx_.subcatches.snow_depth[i];
                frost_snow_cover_[i] =
                    perv < ueb.size() ? ueb[perv].active_fraction : frost_snow_water_[i] > 0.0;
            } else if (perv < soa.wsnow.size()) {
                frost_snow_water_[i] = soa.wsnow[perv];
                frost_snow_cover_[i] =
                    soa.wsnow[perv] > 0.0 ? (perv < soa.asc.size() ? soa.asc[perv] : 1.0) : 0.0;
            }
        }
    }
    frost::advanceSubcatchments(ctx_, runoff_.soa(), dt, frost_snow_water_, frost_snow_cover_);
}

double SWMMEngine::subcatchSnowDepth(int idx) const noexcept {
    auto us = static_cast<std::size_t>(idx);
    if (ctx_.subcatches.snowpack[us] < 0)
        return 0.0;
    const auto& soa = snow_.state();
    double fi = ctx_.subcatches.frac_imperv[us];
    double sn = (us < soa.snn.size()) ? soa.snn[us] : 0.0;
    double fArea[3] = {sn * fi, (1.0 - sn) * fi, 1.0 - fi};
    int base = idx * snow::N_SUBAREAS;
    double sd = 0.0;
    for (int k = 0; k < snow::N_SUBAREAS; ++k) {
        auto uk = static_cast<std::size_t>(base + k);
        if (uk < soa.wsnow.size())
            sd += soa.wsnow[uk] * fArea[k];
    }
    return sd;
}

// ============================================================================
// applyForcings — inject user-specified runtime forcing values
// ============================================================================

void SWMMEngine::applyForcings(double dt) noexcept {
    auto& f = ctx_.forcing;

    // ---- Node lateral inflow forcing ----
    // Applied as a per-step OVERLAY, not written into user_lat_flow (which
    // holds the persistent swmm_node_set_lateral_inflow value): while the
    // forcing mode is active, effectiveUserLatFlow() folds the ForcingData
    // value into lateral-inflow assembly and mass-balance tracking each
    // step; when clear_reset_entries() clears the mode the forcing simply
    // stops. The previous += mutation compounded PERSIST+ADD forcings each
    // step and left expired RESET forcings behind permanently. Issue #113.

    // ---- Node head boundary forcing (outfalls only) ----
    //
    // C6: the prescribed-HGL value stays in forcing.node_head_boundary_value
    // and is consumed by Outfall::setAllOutfallDepths as an overlay on top of
    // the legacy outfall logic and the C4 2D-coupling override. Do NOT
    // mutate outfall_type or outfall_param here — the original outfall_type
    // must survive a prescribed step so that "unfix" (mode = NONE) returns
    // the outfall to its original FREE / NORMAL / FIXED / TIDAL / TIMESERIES
    // behaviour without any state restoration. See
    // docs/1D_2D_COUPLING_GATE_REVIEW.md §6 (C6).
    //
    // This block is intentionally a no-op now; staging into the forcing
    // buffer is handled by swmm_forcing_node_head_boundary() in the API.

    // ---- Gage rainfall forcing (before runoff substeps read gages) ----
    for (int g = 0; g < ctx_.n_gages(); ++g) {
        auto ug = static_cast<std::size_t>(g);
        if (ctx_.options.ignore_rainfall && f.gage_rainfall_mode[ug] != ForcingMode::NONE) {
            ctx_.gages.rainfall[ug] = 0.0;
            continue;
        }
        if (f.gage_rainfall_mode[ug] == ForcingMode::OVERRIDE) {
            ctx_.gages.rainfall[ug] = f.gage_rainfall_value[ug];
        } else if (f.gage_rainfall_mode[ug] == ForcingMode::ADD) {
            // A held runoff rate already includes the previous forcing.
            // Resolve the unforced cached gage rate so routing-only steps
            // do not repeatedly add the same prescription to INTENSITY.
            ctx_.gages.rainfall[ug] =
                gage::getReportRainfall(ctx_, g, ctx_.current_date) + f.gage_rainfall_value[ug];
        }
    }

    // ---- Subcatchment rainfall forcing ----
    // No action needed here: subcatch_rainfall_{mode,value} are consumed by
    // the runoff solver's rainfall assembly via forcing::effective_rainfall()
    // so the override survives the per-step gage re-read. (Previously this
    // block pre-wrote subcatches.rainfall, which the runoff solver then
    // overwrote from the gage — the forcing had no effect.)

    // ---- Subcatchment PET forcing ----
    // No action needed here: subcatch_evap_{mode,value} hold a prescribed
    // PET *rate* (ft/sec) that is consumed directly by the runoff, LID, and
    // groundwater solvers via forcing::effective_evap_rate(), so capping to
    // available water and mass-balance accounting happen along the normal
    // computation paths. (Previously this block overwrote evap_loss, which
    // the runoff solver then recomputed — the forcing had no effect.)

    // ---- Link setting forcing (pump/orifice/weir control override) ----
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (f.link_setting_mode[uj] == ForcingMode::OVERRIDE) {
            ctx_.links.setting[uj] = f.link_setting_value[uj];
            ctx_.links.target_setting[uj] = f.link_setting_value[uj];
        } else if (f.link_setting_mode[uj] == ForcingMode::ADD) {
            ctx_.links.setting[uj] += f.link_setting_value[uj];
            ctx_.links.target_setting[uj] = ctx_.links.setting[uj];
        }
    }

    // ---- Link flow forcing ----
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (f.link_flow_mode[uj] == ForcingMode::OVERRIDE) {
            ctx_.links.flow[uj] = f.link_flow_value[uj];
        } else if (f.link_flow_mode[uj] == ForcingMode::ADD) {
            ctx_.links.flow[uj] += f.link_flow_value[uj];
        }
    }

    // ---- U2: reserved-species node forcing (temperature, age) ----
    // OVERRIDE writes the published state (degC / hours -> the internal
    // seconds for age); ADD injects into the loader accumulator every
    // quality engine reads, so the value mixes instead of replacing.
    if (ctx_.options.heat_transport &&
        ctx_.heat_state.node_temp.size() == static_cast<std::size_t>(ctx_.n_nodes())) {
        for (int i = 0; i < ctx_.n_nodes(); ++i) {
            const auto u = static_cast<std::size_t>(i);
            if (u >= f.node_temperature_mode.size())
                break;
            if (f.node_temperature_mode[u] == ForcingMode::OVERRIDE) {
                ctx_.heat_state.node_temp[u] = f.node_temperature_value[u];
            } else if (f.node_temperature_mode[u] == ForcingMode::ADD &&
                       u < ctx_.heat_state.node_temp_vol_in.size()) {
                ctx_.heat_state.node_temp_vol_in[u] += f.node_temperature_value[u];
            }
        }
    }
    if (ctx_.options.water_age &&
        ctx_.water_age_state.node_age.size() == static_cast<std::size_t>(ctx_.n_nodes())) {
        for (int i = 0; i < ctx_.n_nodes(); ++i) {
            const auto u = static_cast<std::size_t>(i);
            if (u >= f.node_age_mode.size())
                break;
            if (f.node_age_mode[u] == ForcingMode::OVERRIDE) {
                ctx_.water_age_state.node_age[u] = f.node_age_value[u] * 3600.0;
            } else if (f.node_age_mode[u] == ForcingMode::ADD &&
                       u < ctx_.water_age_state.node_age_vol_in.size()) {
                ctx_.water_age_state.node_age_vol_in[u] += f.node_age_value[u] * 3600.0;
            }
        }
    }

    // ---- Node quality mass flux forcing (transient via ForcingData) ----
    // For OVERRIDE mode, the concentration is set directly.
    // For ADD mode, mass_rate (mass/sec) is added as concentration delta.
    int np = ctx_.n_pollutants();
    if (np > 0) {
        for (int i = 0; i < ctx_.n_nodes(); ++i) {
            for (int p = 0; p < np; ++p) {
                auto flat = static_cast<std::size_t>(i) * static_cast<std::size_t>(np) +
                            static_cast<std::size_t>(p);
                if (f.node_quality_mode[flat] == ForcingMode::OVERRIDE) {
                    ctx_.nodes.conc[flat] = f.node_quality_value[flat];
                } else if (f.node_quality_mode[flat] == ForcingMode::ADD) {
                    ctx_.nodes.conc[flat] += f.node_quality_value[flat];
                    ctx_.mass_balance.routing_forcing_qual_inflow[static_cast<std::size_t>(p)] +=
                        f.node_quality_value[flat] * dt;
                }
            }
        }

        // Link quality forcing is applied after QualitySolver::updateLinkQuality()
        // so the prescribed concentration is not overwritten by upstream-node
        // mixing during the same routing step.

        // ---- Persistent user quality mass flux (user_conc_mass_flux) ----
        // NOT applied here. It used to be a post-quality concentration bump
        // (C += mass_rate*dt/volume), which the next routing step's mixing
        // overwrote, so the forced mass was booked in the ledger but never
        // actually entered the system. It is delivered in the loader stage
        // instead — QualitySolver::addExtInflowLoads() — exactly as legacy
        // addExternalInflows() does it (routing.c: Node[j].newQual[p] += w;
        // massbal_addInflowQual(EXTERNAL_INFLOW, p, w)). That is also the
        // only place that reaches BOTH the legacy CSTR mixing and the ARD
        // node stores. This mirrors the forced-lateral-inflow treatment,
        // which likewise counts as external inflow (issue #113).
    }
}

// ============================================================================
// Phase 1b: runoff interface file management
// ============================================================================
//
// Thin wrappers around runoff_iface::RunoffInterfaceFile. The auto-save
// hook lives in stepRunoff() right after accumulateRunoffMassBalance —
// see the call site in this file for the in-loop emit.

int SWMMEngine::openRunoffIfaceWrite(const std::string& path) noexcept {
    if (runoff_iface_file_ && runoff_iface_file_->isOpen()) {
        // Refuse to silently leak the previous file — caller must close
        // explicitly so it's obvious in tests / debug logs.
        return -10;
    }
    runoff_iface_file_ = std::make_unique<runoff_iface::RunoffInterfaceFile>();
    const int rc = runoff_iface_file_->openForWrite(path, ctx_.n_subcatches(), ctx_.n_pollutants(),
                                                    static_cast<int>(ctx_.options.flow_units));
    if (rc != 0)
        runoff_iface_file_.reset();
    return rc;
}

int SWMMEngine::openRunoffIfaceRead(const std::string& path) noexcept {
    if (runoff_iface_file_ && runoff_iface_file_->isOpen())
        return -10;
    runoff_iface_file_ = std::make_unique<runoff_iface::RunoffInterfaceFile>();
    const int rc = runoff_iface_file_->openForRead(path, ctx_.n_subcatches(), ctx_.n_pollutants(),
                                                   static_cast<int>(ctx_.options.flow_units));
    if (rc != 0)
        runoff_iface_file_.reset();
    return rc;
}

void SWMMEngine::saveRunoffIfaceStep(double dt) noexcept {
    if (!runoff_iface_file_)
        return;
    // saveResults is a no-op if the file is not in SAVE mode.
    runoff_iface_file_->saveResults(ctx_, dt);
}

bool SWMMEngine::readRunoffIfaceStep() noexcept {
    if (!runoff_iface_file_)
        return false;
    return runoff_iface_file_->readResults(ctx_);
}

void SWMMEngine::closeRunoffIface() noexcept {
    if (!runoff_iface_file_)
        return;
    runoff_iface_file_->close();
    runoff_iface_file_.reset();
}

FileMode SWMMEngine::runoffIfaceMode() const noexcept {
    if (!runoff_iface_file_ || !runoff_iface_file_->isOpen())
        return FileMode::NONE;
    // RunoffInterfaceFile doesn't expose its mode directly; infer from
    // the FilesSpec which is set by the C API entry points before
    // calling open*. Falling back to SAVE keeps the diagnostic non-NONE.
    return ctx_.files.runoff_mode;
}

// ============================================================================
// Callback registration
// ============================================================================

void SWMMEngine::set_progress_callback(SWMM_ProgressCallback cb, void* ud) noexcept {
    callbacks_.on_progress = cb;
    callbacks_.progress_ud = ud;
}

void SWMMEngine::set_warning_callback(SWMM_WarningCallback cb, void* ud) noexcept {
    callbacks_.on_warning = cb;
    callbacks_.warning_ud = ud;
}

void SWMMEngine::set_step_begin_callback(SWMM_StepBeginCallback cb, void* ud) noexcept {
    callbacks_.on_step_begin = cb;
    callbacks_.step_begin_ud = ud;
}

void SWMMEngine::set_step_end_callback(SWMM_StepEndCallback cb, void* ud) noexcept {
    callbacks_.on_step_end = cb;
    callbacks_.step_end_ud = ud;
}

int SWMMEngine::set_phase_callback(SWMM_PhaseCallback cb, void* ud) noexcept {
    if (step_active_)
        return SWMM_ERR_LIFECYCLE;
    callbacks_.on_phase = cb;
    callbacks_.phase_ud = ud;
    return SWMM_OK;
}

void SWMMEngine::tracePhase(int phase, double start, double duration) noexcept {
    if (!callbacks_.on_phase)
        return;
    try {
        callbacks_.on_phase(this, phase, start, start + duration, callbacks_.phase_ud);
    } catch (...) {
        // A diagnostic observer must never alter native physical acceptance.
    }
}

// ============================================================================
// Private helpers
// ============================================================================

void SWMMEngine::validate_project() noexcept {
    auto& opt = ctx_.options;

    // Errors the resolver held for validation (E3.3, benchmarks issue #7), at legacy's stage.
    const auto report_held = [this](SimulationContext::ValidationStage stage) {
        for (const auto& [s, msg] : ctx_.validation_errors)
            if (s == stage)
                ctx_.errors.push_back(msg);
    };
    // Legacy project_validate checks the curves and time series first (table_validate).
    report_held(SimulationContext::ValidationStage::TABLES);

    // ERROR 337: legacy climate_validate opens a [TEMPERATURE] FILE before it validates the
    // subcatchments, and refuses the run when it cannot (climate_openFile). v6 opened it only at
    // start and ran on without climate data (benchmarks issue #6). Same path as the start-time open.
    if (!opt.temp_file.empty()) {
        const std::string& path =
            !opt.temp_file.absolute.empty() ? opt.temp_file.absolute : opt.temp_file.original;
        if (std::FILE* f = io::fopen_utf8(path, "r"))
            std::fclose(f);
        else
            ctx_.errors.push_back(format_error(ERR_CLIMATE_FILE_OPEN, path));
    }

    // ERROR 181: legacy climate_validate (climate.c:851-858) refuses a snowmelt ATI weight or
    // negative melt ratio outside 0 to 1, and a latitude not inside +/-89.99 degrees.
    if (opt.snow_ati_wt < 0.0 || opt.snow_ati_wt > 1.0 || opt.snow_nrg_ratio < 0.0 ||
        opt.snow_nrg_ratio > 1.0)
        ctx_.errors.push_back(format_error(ERR_SNOWMELT_PARAMS, ""));
    if (opt.snow_lat <= -89.99 || opt.snow_lat >= 89.99)
        ctx_.errors.push_back(format_error(ERR_SNOWMELT_PARAMS, ""));

    // Legacy lid_validate (lid.c validateLidProc, validateLidGroup), on the deck's values (the
    // checks are unit-free). Each LID: no type is ERROR 183, a layer its type needs is ERROR 184,
    // and a layer whose values do not make one is ERROR 185 (benchmarks #10). A NODE LID is this
    // engine's own, checked as its rows are read.
    const auto& lc = ctx_.lid_controls;
    const auto lid_error = [this](const std::string& lid, const char* why) {
        ctx_.errors.push_back(format_error(ERR_LID_PARAMS, lid + why));
    };
    const auto void_fraction = [](double ratio) { return ratio / (ratio + 1.0); };
    for (std::size_t j = 0; j < static_cast<std::size_t>(lc.count()); ++j) {
        if (j >= lc.lid_type.size() || j >= lc.surface.size() || j >= lc.soil.size() ||
            j >= lc.pavement.size() || j >= lc.storage.size() || j >= lc.drain.size() ||
            j >= lc.drainmat.size() || lc.lid_type[j] == "NODE")
            continue;
        const std::string& id = lc.names[j];
        const std::string& type = lc.lid_type[j];
        const auto& surface = lc.surface[j]; // thickness, veg. fraction, roughness, slope %, ...
        const auto& soil = lc.soil[j];       // thickness, porosity, field cap., wilt point, Ksat,
                                             // Ksat slope, suction
        const auto& pave = lc.pavement[j];   // thickness, void ratio, imperv. fraction, Ksat, ...
        const auto& storage = lc.storage[j]; // thickness, void ratio, ...
        const auto& drain = lc.drain[j];     // coeff, expon, offset, delay, open head, close head
        if (type.empty()) {
            ctx_.errors.push_back(format_error(ERR_LID_TYPE, id));
            continue;
        }
        const bool layer_missing =
            ((type == "BC" || type == "RG" || type == "GR") && soil[0] <= 0.0) ||
            (type == "GR" && lc.drainmat[j][0] <= 0.0) || (type == "PP" && pave[0] <= 0.0) ||
            (type == "IT" && storage[0] <= 0.0);
        if (layer_missing) {
            ctx_.errors.push_back(format_error(ERR_LID_LAYER, id));
            continue;
        }
        if (type == "PP" && (pave[0] <= 0.0 || pave[3] <= 0.0 || void_fraction(pave[1]) <= 0.0 ||
                             void_fraction(pave[1]) > 1.0 || pave[2] > 1.0))
            lid_error(id, " - check pavement layer parameters");
        if (soil[0] > 0.0 && (soil[1] <= 0.0 || soil[2] >= soil[1] || soil[3] >= soil[2] ||
                              soil[4] <= 0.0 || soil[5] < 0.0))
            lid_error(id, " - check soil layer parameters");
        if (storage[0] > 0.0 &&
            (void_fraction(storage[1]) <= 0.0 || void_fraction(storage[1]) > 1.0))
            lid_error(id, " - check storage layer parameters");
        if (drain[4] > 0.0 && drain[4] <= drain[5])
            lid_error(id, " - invalid drain open/closed heads");
        if (type == "VS" && (surface[2] * surface[3] / 100.0 <= 0.0 || surface[0] == 0.0))
            lid_error(id, " - check swale surface parameters");
    }

    // Then each subcatchment's LID units, last row first (addLidUnit prepends): a soil layer
    // whose Green-Ampt parameters legacy refuses with the unit's initial saturation, or a swale
    // with no width, is ERROR 185 (validateLidGroup; its check of the subcatchment's own
    // Green-Ampt parameters cannot fail, as [INFILTRATION] refused them). Then ERROR 187 / 188:
    // units covering more than the subcatchment's area, or capturing more than all of its
    // impervious or pervious runoff; v6 ran them. Sums as legacy forms them: units in ft2.
    {
        const auto n_sub = static_cast<std::size_t>(ctx_.n_subcatches());
        const double ucf_len = ucf::UCF(ucf::LENGTH, opt);
        const double ucf_area = ucf::UCF(ucf::LANDAREA, opt);
        const auto& u = ctx_.lid_usage;
        std::vector<std::vector<std::size_t>> units(n_sub);
        for (int r = u.count() - 1; r >= 0; --r) {
            const auto ur = static_cast<std::size_t>(r);
            const auto s = static_cast<std::size_t>(u.subcatch_index[ur]);
            if (s < n_sub)
                units[s].push_back(ur);
        }
        for (std::size_t s = 0; s < n_sub; ++s) {
            if (units[s].empty())
                continue;
            double lid_ft2 = 0.0, from_imperv = 0.0, from_perv = 0.0;
            for (const std::size_t ur : units[s]) {
                lid_ft2 += u.area[ur] / (ucf_len * ucf_len) * u.number[ur];
                from_imperv += u.from_imperv[ur] / 100.0;
                from_perv += ur < u.from_perv.size() ? u.from_perv[ur] / 100.0 : 0.0;
                const auto k = static_cast<std::size_t>(u.lid_index[ur]);
                if (k >= lc.soil.size() || k >= lc.lid_type.size())
                    continue;
                const auto& soil = lc.soil[k];
                if (soil[0] > 0.0) {
                    const double imd = (soil[1] - soil[3]) * (1.0 - u.init_sat[ur] / 100.0);
                    if (soil[6] < 0.0 || soil[4] <= 0.0 || imd < 0.0 || imd > 1.0)
                        lid_error(lc.names[k], " - check soil layer parameters");
                }
                if (lc.lid_type[k] == "VS" && u.width[ur] <= 0.0)
                    lid_error(lc.names[k], " - invalid swale width");
            }
            const std::string& name = ctx_.subcatch_names.name_of(static_cast<int>(s));
            if (lid_ft2 > 1.001 * (ctx_.subcatches.area[s] / ucf_area))
                ctx_.errors.push_back(format_error(ERR_LID_AREAS, name));
            if (from_imperv > 1.001 || from_perv > 1.001)
                ctx_.errors.push_back(format_error(ERR_LID_CAPTURE_AREA, name));
        }
    }

    // ERROR 109: legacy gwater_validateAquifer (gwater.c:378-389) refuses an aquifer whose
    // values do not make one, or whose evaporation pattern is not MONTHLY (benchmarks #10).
    // Unit-free, so on the deck's values. v6 checked a different set, and only at start.
    const auto& aq = ctx_.aquifers;
    for (std::size_t a = 0; a < static_cast<std::size_t>(aq.count()); ++a) {
        const double por = aq.porosity[a];
        const double wp = aq.wilting_point[a];
        const double fc = aq.field_capacity[a];
        const double umc = aq.upper_moist[a];
        const int pat =
            aq.upper_evap_pat[a].empty() ? -1 : ctx_.patterns.find(aq.upper_evap_pat[a]);
        if (por <= 0.0 || fc >= por || wp >= fc || aq.conductivity[a] <= 0.0 ||
            aq.conduct_slope[a] < 0.0 || aq.tension_slope[a] < 0.0 || aq.upper_evap[a] < 0.0 ||
            aq.lower_evap[a] < 0.0 || aq.water_table_elev[a] < aq.bottom_elev[a] || umc > por ||
            umc < wp)
            ctx_.errors.push_back(format_error(ERR_AQUIFER_PARAMS, aq.names[a]));
        if (pat >= 0 && ctx_.patterns.types[static_cast<std::size_t>(pat)] != 0)
            ctx_.errors.push_back(format_error(ERR_AQUIFER_PARAMS, aq.names[a]));
    }

    // WARNING 01: wet-weather routing step reduced to a rain gage's recording
    // interval (legacy gage_validate / gage.c). Progressively clamp WetStep to
    // the smallest gage interval it exceeds, warning per gage.
    // Only a USED gage (legacy gage_validate returns at once for one no
    // subcatchment or UH group reads): hec-hms-hyetographs carries 44 gages
    // down to a 4 s interval, one of which its single subcatchment uses,
    // and legacy keeps WetStep at 60 s and the routing step at 30 s there.
    // ERROR 108: an outlet name matching both a node and a subcatchment
    // (legacy subcatch_validate, subcatch.c:391-393, which project_validate
    // runs before gage_validate).
    for (int s = 0; s < ctx_.n_subcatches(); ++s) {
        const auto us = static_cast<std::size_t>(s);
        if (us >= ctx_.subcatches.outlet_name.size())
            continue;
        const auto& name = ctx_.subcatches.outlet_name[us];
        if (!name.empty() && ctx_.node_names.find(name) >= 0 && ctx_.subcatch_names.find(name) >= 0)
            ctx_.errors.push_back(
                format_error(ERR_SUBCATCH_OUTLET, ctx_.subcatch_names.name_of(s)));
        // ERROR 110: then gwater_validate (gwater.c:405-415), a ground surface below the
        // water table, the row's own or else its aquifer's (benchmarks #10).
        const auto& sc = ctx_.subcatches;
        const int a = us < sc.gw_aquifer.size() ? sc.gw_aquifer[us] : -1;
        if (a >= 0 && a < aq.count() && us < sc.gw_wt_elev.size()) {
            const double wt = sc.gw_wt_elev[us] != constants::MISSING
                                  ? sc.gw_wt_elev[us]
                                  : aq.water_table_elev[static_cast<std::size_t>(a)];
            if (sc.gw_surf_elev[us] < wt)
                ctx_.errors.push_back(
                    format_error(ERR_GROUND_ELEV, ctx_.subcatch_names.name_of(s)));
        }
    }

    // WARNING 110 (issue #124): land use coverages adding to more than 100 %.
    // Each land use's buildup and washoff scale by its own coverage, so two
    // land uses at 100 % each load the subcatchment twice. Legacy accepts the
    // deck without a word (subcatch_readLanduseParams has no sum check), so
    // this warns rather than refusing a deck legacy runs. The allowance
    // absorbs rounding in rows such as 33.33 / 33.33 / 33.34.
    {
        const int n_lu = ctx_.landuse_names.size();
        const auto n_sub = static_cast<std::size_t>(ctx_.n_subcatches());
        if (n_lu > 0 && ctx_.subcatches.coverage.size() >= n_sub * static_cast<std::size_t>(n_lu)) {
            for (std::size_t s = 0; s < n_sub; ++s) {
                double total = 0.0;
                for (int l = 0; l < n_lu; ++l)
                    total += ctx_.subcatches.coverage[s * static_cast<std::size_t>(n_lu) +
                                                      static_cast<std::size_t>(l)];
                if (total > 100.0 + 1.0e-6)
                    ctx_.warnings.push_back(format_warning(
                        WARN_COVERAGE_OVER_100, ctx_.subcatch_names.name_of(static_cast<int>(s))));
            }
        }
    }

    // Legacy gage_validate checks only a TIMESERIES gage, and returns before
    // any check for a co-gage (one sharing an earlier used gage's series).
    const int ng = ctx_.n_gages();
    for (int g = 0; g < ng; ++g) {
        const auto ug = static_cast<std::size_t>(g);
        if (!gage::gageIsUsed(ctx_, g))
            continue;
        if (ctx_.gages.source[ug] != RainSource::TIMESERIES)
            continue;
        if (ctx_.gages.co_gage_index[ug] >= 0)
            continue;

        // ERROR 159 / WARNING 09: recording interval against the series'
        // smallest spacing, rounded to whole seconds (gage.c:265-275). A
        // single-point series has no spacing. File-backed series stream
        // their rows and are not checked here.
        const int ts = ctx_.gages.ts_index[ug];
        if (ts >= 0 && ts < static_cast<int>(ctx_.tables.tables.size())) {
            const auto& tx = ctx_.tables.tables[static_cast<std::size_t>(ts)].x;
            if (tx.size() > 1) {
                double dx_min = tx[1] - tx[0];
                for (std::size_t k = 2; k < tx.size(); ++k)
                    dx_min = std::min(dx_min, tx[k] - tx[k - 1]);
                const int ts_interval =
                    static_cast<int>(std::floor(dx_min * constants::SEC_PER_DAY + 0.5));
                if (ts_interval > 0 && ctx_.gages.interval_sec[ug] > ts_interval)
                    ctx_.errors.push_back(
                        format_error(ERR_RAIN_GAGE_INTERVAL, ctx_.gage_names.name_of(g)));
                if (ctx_.gages.interval_sec[ug] < ts_interval)
                    ctx_.warnings.push_back(
                        format_warning(WARN_GAGE_INTERVAL, ctx_.gage_names.name_of(g)));
            }
        }

        const double interval = static_cast<double>(ctx_.gages.interval_sec[ug]);
        if (interval > 0.0 && opt.wet_step > interval) {
            opt.wet_step = interval;
            ctx_.warnings.push_back(
                format_warning(WARN_WET_STEP_REDUCED, ctx_.gage_names.name_of(g)));
        }
    }

    // ERROR 182: legacy snow_validateSnowmelt (snow.c:266-290), after the gages: a snow pack
    // whose minimum melt coefficient is above its maximum or whose free water fraction is not 0
    // to 1 on any surface, whose plowable fraction is not 0 to 1, or whose removal fractions sum
    // above 1.01 (benchmarks #10). Unit-free, so on the deck's values.
    const auto& sp = ctx_.snowpacks;
    for (std::size_t j = 0; j < static_cast<std::size_t>(sp.count()); ++j) {
        if (j >= sp.plowable.size() || j >= sp.impervious.size() || j >= sp.pervious.size() ||
            j >= sp.removal.size())
            continue;
        bool bad = false;
        for (const auto* surface : {&sp.plowable[j], &sp.impervious[j], &sp.pervious[j]}) {
            const auto& x = *surface; // Cmin Cmax Tbase FWF SD0 FW0 SNN0/SD100
            bad = bad || x[0] > x[1] || x[3] < 0.0 || x[3] > 1.0;
        }
        bad = bad || sp.plowable[j][6] < 0.0 || sp.plowable[j][6] > 1.0;
        double removed = 0.0;
        for (int k = 1; k <= 5; ++k)
            removed += sp.removal[j][static_cast<std::size_t>(k)];
        if (bad || removed > 1.01)
            ctx_.errors.push_back(format_error(ERR_SNOWPACK_PARAMS, sp.names[j]));
    }

    // Legacy link_validate checks, in link order (project_validate runs them after the gages):
    // ERROR 119 for a force main whose C-factor or roughness height (Geom2) is not positive
    // (conduit_validate, link.c:1060-1064), and ERROR 122 for a pump whose startup depth is not
    // above its shutoff depth (pump_validate, link.c:1521-1522). v6 reported neither. Then
    // ERROR 111 and 113 for a conduit whose length or roughness is not positive (link.c:1068-1071;
    // an IRREGULAR or STREET conduit takes its roughness from its transect or street).
    for (int j = 0; j < ctx_.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx_.links.type[uj] == LinkType::CONDUIT &&
            ctx_.links.xsect_shape[uj] == XsectShape::FORCE_MAIN &&
            ctx_.links.xsect_r_bot[uj] <= 0.0)
            ctx_.errors.push_back(format_error(ERR_XSECT, ctx_.link_names.name_of(j)));
        const int cr =
            ctx_.links.type[uj] == LinkType::CONDUIT ? ctx_.link_subtypes.conduit_row(j) : -1;
        if (cr >= 0) {
            const auto ucr = static_cast<std::size_t>(cr);
            const XsectShape shape = ctx_.links.xsect_shape[uj];
            if (ctx_.link_subtypes.conduits.length[ucr] <= 0.0)
                ctx_.errors.push_back(format_error(ERR_LENGTH, ctx_.link_names.name_of(j)));
            if (shape != XsectShape::IRREGULAR && shape != XsectShape::STREET_XSECT &&
                ctx_.link_subtypes.conduits.roughness[ucr] <= 0.0)
                ctx_.errors.push_back(format_error(ERR_ROUGHNESS, ctx_.link_names.name_of(j)));
        }
        const int pr = ctx_.links.type[uj] == LinkType::PUMP ? ctx_.link_subtypes.pump_row(j) : -1;
        if (pr >= 0) {
            const auto up = static_cast<std::size_t>(pr);
            const double on = ctx_.link_subtypes.pumps.startup[up];
            if (on > 0.0 && on <= ctx_.link_subtypes.pumps.shutoff[up])
                ctx_.errors.push_back(format_error(ERR_PUMP_LIMITS, ctx_.link_names.name_of(j)));
        }
    }
    // Then the rest of link_validate (ERROR 143) and node_validate (ERROR 138, 136 and 137).
    report_held(SimulationContext::ValidationStage::LINKS);
    report_held(SimulationContext::ValidationStage::NODES);

    // Legacy node_validate (node.c) ends with ERROR 205 for a junction StorageArea under any
    // routing but DYNWAVE. v6's finite-volume solver models one too, so FV is accepted, but
    // without an above-rim pressure allowance (SurDepth). v6 refused both only at start, with
    // no error code in the report (owner 2026-12-06).
    for (int i = 0; i < ctx_.n_nodes(); ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ui >= ctx_.nodes.storage_area.size() || !(ctx_.nodes.storage_area[ui] > 0.0))
            continue;
        if (opt.routing_model != RoutingModel::DYNWAVE && opt.routing_model != RoutingModel::FV)
            ctx_.errors.push_back(
                format_error(ERR_KEYWORD, "Junction StorageArea requires DYNWAVE or FV"));
        else if (opt.routing_model == RoutingModel::FV && ctx_.nodes.sur_depth[ui] > 0.0)
            ctx_.errors.push_back(
                format_error(ERR_KEYWORD, "Junction StorageArea with SurDepth requires DYNWAVE"));
    }

    // WARNING 06: dry-weather step increased to the wet-weather step (legacy
    // project.c). Empty object id, matching legacy.
    if (opt.dry_step < opt.wet_step) {
        opt.dry_step = opt.wet_step;
        ctx_.warnings.push_back(format_warning(WARN_DRY_STEP_INCREASED, ""));
    }

    // WARNING 07: routing step reduced to the wet-weather step (legacy project.c).
    // legacy link_validate has already consumed the AUTHORED step by then
    // (project_validate validates the links first): keep it for the
    // link constants formed at hydraulics init (Router::init lengthening,
    // StructureSolver::init equivalent lengths). surchargedweirs (LPS,
    // ROUTING_STEP 60 s, WET_STEP 10 s) gave its side orifice a 206 ft
    // equivalent length where legacy's is 1233 ft.
    opt.routing_step_authored = opt.routing_step;
    if (opt.routing_step > opt.wet_step) {
        opt.routing_step = opt.wet_step;
        ctx_.warnings.push_back(format_warning(WARN_ROUTING_STEP_REDUCED, ""));
    }
}

int SWMMEngine::checkRoutingDiverged() noexcept {
    // A diverged routing solve used to run to completion and write NaN into
    // the report, which reads as a finished simulation (TwinOaks-v2 under
    // DYNWAVE + SURCHARGE_METHOD SLOT: a slot-surcharged pass-through node
    // beside a dry one drove 2.8e5 cfs through a 9 ft pipe, cascaded, and
    // reached 1e290 before the report accumulators overflowed). Stop at the
    // step that goes non-physical and name the element, so the failure is
    // reportable instead of silent.
    //
    // The bound is deliberately absurd, not tight: real heads are O(1e3) ft
    // and real flows O(1e5) cfs at the very largest, so 1e9 cannot fire on a
    // converging model however badly conditioned. Catching a merely LARGE
    // value is the caller's job (continuity error, non-convergence percent);
    // this exists only to stop unbounded growth. Note an isfinite() test
    // alone is not enough -- the runaway stays finite for a long way up.
    constexpr double kAbsurd = 1.0e9;
    auto diverged = [](double v) { return !std::isfinite(v) || std::fabs(v) > kAbsurd; };

    // FV cell-state guard (issue #156 R3). The published node/link state
    // checked below is a per-conduit REDUCTION of the FV cells, and the
    // reduction stays far under kAbsurd long after the cells have left the
    // physics (the mixed-flow study P6 measured 30 of 118 series beyond 10x
    // the observed range, every run status OK — the substep retry loop cannot
    // reject a dt-independent amplification, so it accepts the diverged step
    // silently). The solver checks its own cells against physical-absurdity
    // bounds once per routing step and reports the worst offender here.
    if (const fv::INetworkSolver* s = router_.fvSolver()) {
        fv::INetworkSolver::Divergence dv;
        if (s->divergence(dv)) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "ERROR %d: the FV solution diverged in conduit '%s' "
                          "(%s %.6g) after %.4f hours -- a step-size-independent "
                          "instability the substep retry cannot shrink away; the run "
                          "cannot continue.",
                          CFFI_ERR_NUMERICAL,
                          dv.link >= 0 ? ctx_.link_names.name_of(dv.link).c_str() : "?",
                          dv.what ? dv.what : "state", dv.value, ctx_.current_time / 3600.0);
            ctx_.errors.push_back(buf);
            set_error(CFFI_ERR_NUMERICAL, buf);
            return CFFI_ERR_NUMERICAL;
        }
    }

    const int nn = ctx_.n_nodes();
    for (int i = 0; i < nn; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (!diverged(ctx_.nodes.head[ui]))
            continue;
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "ERROR %d: the routing solution diverged at node '%s' "
                      "(head %.6g) after %.4f hours -- the run cannot continue.",
                      CFFI_ERR_NUMERICAL, ctx_.node_names.name_of(i).c_str(), ctx_.nodes.head[ui],
                      ctx_.current_time / 3600.0);
        ctx_.errors.push_back(buf);
        set_error(CFFI_ERR_NUMERICAL, buf);
        return CFFI_ERR_NUMERICAL;
    }

    const int nl = ctx_.n_links();
    for (int j = 0; j < nl; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (!diverged(ctx_.links.flow[uj]))
            continue;
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "ERROR %d: the routing solution diverged at link '%s' "
                      "(flow %.6g) after %.4f hours -- the run cannot continue.",
                      CFFI_ERR_NUMERICAL, ctx_.link_names.name_of(j).c_str(), ctx_.links.flow[uj],
                      ctx_.current_time / 3600.0);
        ctx_.errors.push_back(buf);
        set_error(CFFI_ERR_NUMERICAL, buf);
        return CFFI_ERR_NUMERICAL;
    }
    return SWMM_OK;
}

void SWMMEngine::write_open_failure_report() noexcept {
    if (rpt_path_.empty() || ctx_.options.rpt_disabled)
        return;
    try {
        DefaultReportPlugin rp(rpt_path_);
        rp.initialize({}, nullptr);
        rp.prepare(ctx_);  // opens the file + writes title/errors/warnings
        rp.finalize(ctx_); // flush
    } catch (...) {
        // Never let report-writing throw out of the open() error path.
    }
}

void SWMMEngine::set_error(int code, const char* message) noexcept {
    ctx_.error_code = code;
    ctx_.error_message = message ? message : "";
    ctx_.state = EngineState::ERROR_STATE;
    emit_warning(code, message);
}

void SWMMEngine::emit_warning(int code, const char* message) noexcept {
    if (callbacks_.on_warning) {
        callbacks_.on_warning(static_cast<void*>(this), code, message, callbacks_.warning_ud);
    }
}

void SWMMEngine::push_report_warning(const std::string& message, int code) noexcept {
    try {
        ctx_.warnings.push_back(message);
    } catch (...) {
        // Out-of-memory while recording a warning is non-fatal; still notify.
    }
    emit_warning(code, message.c_str());
}

void SWMMEngine::emit_progress() noexcept {
    if (!callbacks_.on_progress)
        return;
    const double total = (ctx_.options.end_date - ctx_.options.start_date) * constants::SEC_PER_DAY;
    const double frac = (total > 0.0) ? (ctx_.current_time / total) : 0.0;
    callbacks_.on_progress(static_cast<void*>(this), frac, ctx_.current_date,
                           callbacks_.progress_ud);
}

// ============================================================================
// init_modules() — initialize all computational modules from SimulationContext
// ============================================================================

void SWMMEngine::init_modules() noexcept {
    {
        perf::ScopedTimer _pt(perf::sec_init_hydraulics);
        initHydraulics();
    }
    {
        perf::ScopedTimer _pt(perf::sec_init_hydrology);
        initHydrology();
    }
    {
        perf::ScopedTimer _pt(perf::sec_init_quality);
        initQuality();
    }
    if (!hotstart_runoff_.empty())
        applyLegacyRunoffSection();
    if (hotstart_species_.n_landuses >= 0) {
        // after msxsurf::initState, which sized the store and booked the
        // cold initial buildup: the hot start replaces both.
        if (HotStartManager::apply_species_surface(
                hotstart_species_, ctx_,
                [this](const std::string& m) { ctx_.warnings.push_back(m); })) {
            auto& s = ctx_.reactions.surface;
            for (int m = 0; m < s.n_species; ++m)
                s.led_init_buildup[static_cast<std::size_t>(m)] =
                    msxsurf::remainingBuildup(ctx_, m);
        }
        hotstart_species_ = LegacySpeciesTrailer{};
    }
    {
        perf::ScopedTimer _pt(perf::sec_init_geometry);
        initGeometry();
    }
#ifdef OPENSWMM_HAS_2D
    try {
        surface_router_.initializeChannelGround(ctx_);
    } catch (const std::exception& e) {
        ctx_.errors.push_back(std::string("Channel ground heat initialization failed: ") +
                              e.what());
        set_error(CFFI_ERR_BADPARAM, ctx_.errors.back().c_str());
    }
#endif
    initMassBalance();

    // PR H10 — resolve the 1D ROM's per-node exceedance thresholds. Must run
    // AFTER initGeometry(): the crown/surcharge threshold reads
    // nodes.crown_elev, which initGeometry() is what fills in, while
    // buildROM1D() itself runs earlier inside initHydraulics(). Resolving at
    // ROM-build time silently degraded every node to the MaxDepth branch.
#ifdef OPENSWMM_HAS_2D
    if (rom1d_ && rom1d_->is_ready()) buildRom1dThresholds();
#endif

    // Allocate forcing arrays to match object counts
    ctx_.forcing.resize(ctx_.n_nodes(), ctx_.n_links(), ctx_.n_subcatches(), ctx_.n_gages(),
                        ctx_.n_pollutants());
}

// ============================================================================
// initHydraulics() — initialize hydraulic routing: router, exfiltration,
//                     inlets, culverts, controls, inflows, RDII, interface
// ============================================================================

/**
 * @brief Initialize hydraulic routing: router, exfiltration, inlets, culverts.
 *
 * @details Sets up the hydraulic router (with routing model selection),
 *          configures OpenMP threading, computes conduit conveyance,
 *          initializes controls, inflows, RDII, exfiltration, inlets,
 *          and interface files.
 */
void SWMMEngine::initHydraulics() noexcept {
    // 1. Router: build XSectGroups from link cross-section data,
    //    compute Manning conveyance for all conduits (batch)
    RouteModel rm = RouteModel::DYNWAVE;
    if (ctx_.options.routing_model == RoutingModel::KINWAVE)
        rm = RouteModel::KINWAVE;
    else if (ctx_.options.routing_model == RoutingModel::STEADY)
        rm = RouteModel::STEADY;
    else if (ctx_.options.routing_model == RoutingModel::FV)
        rm = RouteModel::FV;
    router_.init(ctx_, rm);
    ctx_.routing_stats.lstep_mode = 0;
    if (ctx_.options.rpt_link_steps && ctx_.n_links() > 0 && router_.enableLinkStepStats(ctx_))
        ctx_.routing_stats.lstep_mode = (rm == RouteModel::FV) ? 2 : 1;

    // Surface what the FV mesh builder found. Without this the diagnostics were
    // collected into Router::fv_errors_ and never read by anyone: initFv bails
    // leaving fv_solver_ == nullptr, stepFv then returns 0 for every step, and
    // the model RUNS TO COMPLETION WITH NO HYDRAULIC ROUTING AT ALL — clean
    // exit, empty report, no message. A DUMMY-shape conduit is enough to
    // trigger it, and DUMMY conduits are common in real models.
    // Emitted as well as stored: a caller with a warning callback must hear, for example, that its
    // device backend request fell back to the CPU, not find it only in the report file.
    for (const std::string& w : router_.fvWarnings()) {
        int code = 0;
        std::sscanf(w.c_str(), " WARNING %d", &code);
        push_report_warning(w, code);
    }
    for (const std::string& e : router_.fvErrors())
        ctx_.errors.push_back(e);

    // Relational node refactor — Phase 4 (authoritative): the storage/outfall/
    // divider side-tables are the single source of truth, populated by the
    // parse/edit writers. Re-derive the base→row reverse map here so it is
    // consistent and sized before compute (also captures the outfall→conduit
    // cache written by buildOutfallLinkMap during router_.init above). No
    // build-from-wide. See docs/relational/RELATIONAL_NODE_REFACTOR_PLAN.md.
    ctx_.node_subtypes.rebuild_index(ctx_.nodes.count());

    // ERROR 131 (benchmarks issue #5): legacy toposort_sortLinks finds a routing
    // loop when routing opens and lists each cycle (findCycles); routing_open
    // then returns, so none of the layout checks below runs. Router::init sorts
    // the links, and so flags a loop, only for kinematic wave and steady flow.
    const bool routing_loop = !ctx_.options.ignore_routing && router_.hasCycle();
    if (routing_loop) {
        std::string msg = format_error(ERR_LOOP, "");
        for (const auto& cycle :
             toposort::findCycles(ctx_.links.node1.data(), ctx_.links.node2.data(), ctx_.n_links(),
                                  ctx_.n_nodes())) {
            for (std::size_t i = 0; i < cycle.size(); ++i) {
                if (i % 5 == 0)
                    msg += "\n";
                msg += "  " + ctx_.link_names.names()[static_cast<std::size_t>(cycle[i])];
                if (i + 1 < cycle.size())
                    msg += "  -->";
            }
        }
        ctx_.errors.push_back(msg);
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
    }

    // Gap #83: Outfall connectivity + no-outlets validation
    // Gap #84: Conduit adverse slope (non-DW) + regulator from non-storage
    //
    // Legacy runs all of these, and the routing-loop check above, only from
    // routing_open (flowrout_init and toposort_sortLinks), which swmm_start
    // calls only when DoRouting (swmm5.c:743, 760). With IGNORE_ROUTING YES
    // none of them runs: 3525-nodes, a KINWAVE deck with adverse conduits,
    // runs in legacy and failed here with ERROR 115.
    if (!ctx_.options.ignore_routing && !routing_loop) {
        int n_nl = ctx_.n_nodes();
        int n_ll = ctx_.n_links();
        std::vector<int> n_in(static_cast<std::size_t>(n_nl), 0);
        std::vector<int> n_out(static_cast<std::size_t>(n_nl), 0);
        for (int j = 0; j < n_ll; ++j) {
            auto uj = static_cast<std::size_t>(j);
            int n1 = ctx_.links.node1[uj], n2 = ctx_.links.node2[uj];
            if (n1 >= 0 && n1 < n_nl)
                n_out[static_cast<std::size_t>(n1)]++;
            if (n2 >= 0 && n2 < n_nl)
                n_in[static_cast<std::size_t>(n2)]++;
        }
        // An outfall QUALIFIES as an outlet only if at most one link touches
        // it; otherwise legacy rejects the model (flowrout.c:322-329):
        //
        //     if (Node[i].degree + (int)Node[i].inflow > 1)
        //          report_writeErrorMsg(ERR_OUTFALL, Node[i].ID);
        //     else outletCount++;
        //
        // where `inflow` is a link count credited to the OUTFALL end when a
        // link has one (flowrout.c:293-295) and `degree` is the outflow count,
        // credited to the OTHER node when the upstream end is an outfall
        // (toposort.c:80-90) — so for an outfall the test reduces to "more
        // than one connected link, in either direction".
        //
        // The comment that stood here said legacy does not error on this. It
        // does, as ERROR 141, and v6 carried the code in its table with no
        // writer: eleven corpus decks ran to completion in v6 against a legacy
        // that produced no results at all — advancedflowsplit and exam70-sw5
        // among them. Accepting a model the reference REJECTS is the one
        // failure mode a parity corpus cannot show as a diff, because there is
        // nothing on the other side to diff against.
        //
        // Gated on DYNWAVE alone, which is legacy's own gate: flowrout.c:83
        // runs validateGeneralLayout only for DW, and KINWAVE/STEADY go
        // through validateTreeLayout, which never requires an outfall at all.
        // FV is deliberately NOT included even though the no-outlets test
        // below treats it as DW-class — legacy has no FV to be a reference
        // for, so rejecting an FV deck here would be a behaviour change with
        // no oracle behind it.
        int n_outlets = 0;
        for (int i = 0; i < n_nl; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ctx_.nodes.type[ui] != NodeType::OUTFALL)
                continue;
            if (rm == RouteModel::DYNWAVE && n_in[ui] + n_out[ui] > 1) {
                ctx_.errors.push_back(format_error(ERR_OUTFALL, ctx_.node_names.names()[ui]));
                set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
            } else {
                ++n_outlets;
            }
        }
        // Gap #83b: drainage system must have at least one outlet.
        // Legacy raises ERR_NO_OUTLETS from validateGeneralLayout(), which
        // flowrout_init() calls ONLY for dynamic wave; kinematic wave and
        // steady routing go through validateTreeLayout(), which never
        // requires an outfall. FV joins DW here as the DW-class scheme.
        // A model with a 2D surface mesh is exempt: water can leave the
        // system through the 2D domain (boundary conditions / vertex-node
        // coupling), so a 1D outfall is not required. The mesh is parsed at
        // open, so triangle/vertex counts are valid here even though
        // surface_router_.initialize() (which sets isActive()) runs below.
        bool has_2d_domain = false;
#ifdef OPENSWMM_HAS_2D
        has_2d_domain =
            surface_router_.mesh().n_triangles() >= 1 && surface_router_.mesh().n_vertices() >= 3;
#endif
        if (n_outlets == 0 && (rm == RouteModel::DYNWAVE || rm == RouteModel::FV) &&
            !has_2d_domain) {
            ctx_.errors.push_back(format_error(ERR_NO_OUTLETS, ""));
            set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
        }
        // Gap #84a: adverse slope only errors for non-DW routing. FV joins DW
        // here — a conservative scheme resolves an adverse slope natively.
        // DUMMY cross-sections are exempt, exactly as legacy
        // validateTreeLayout (flowrout.c:255-257: `slope < 0 &&
        // xsect.type != DUMMY`) — a dummy conveys the node's inflow and has
        // no slope-driven physics (490-kw-h-h-elements CDT-39).
        if (rm != RouteModel::DYNWAVE && rm != RouteModel::FV) {
            for (int j = 0; j < n_ll; ++j) {
                auto uj = static_cast<std::size_t>(j);
                if (ctx_.links.type[uj] != LinkType::CONDUIT)
                    continue;
                if (ctx_.links.xsect_shape[uj] == XsectShape::DUMMY)
                    continue;
                const int cr = ctx_.link_subtypes.conduit_row(j);
                if (cr >= 0 &&
                    ctx_.link_subtypes.conduits.slope[static_cast<std::size_t>(cr)] < 0.0) {
                    ctx_.errors.push_back(format_error(ERR_SLOPE, ctx_.link_names.names()[uj]));
                    set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                }
            }
            // The rest of legacy validateTreeLayout's NODE half
            // (flowrout.c:219-249). Kinematic wave and steady flow route down
            // a TREE: every node has at most one way out, a divider exactly
            // two, and an outfall none at all. Storage is exempt because its
            // volume decouples the outflows. Only the conduit-slope half of
            // this function had been carried over, so v6 routed networks that
            // are not trees under a solver that assumes one —
            // 10311-h-elements is the corpus case, where legacy stops with
            // ERROR 133 and v6 produced a full run.
            for (int i = 0; i < n_nl; ++i) {
                auto ui = static_cast<std::size_t>(i);
                const int deg = n_out[ui]; // legacy's DIRECTED out-degree
                switch (ctx_.nodes.type[ui]) {
                case NodeType::DIVIDER:
                    if (deg > 2) {
                        ctx_.errors.push_back(
                            format_error(ERR_DIVIDER, ctx_.node_names.names()[ui]));
                        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                    }
                    break;
                case NodeType::OUTFALL:
                    if (deg > 0) {
                        ctx_.errors.push_back(
                            format_error(ERR_OUTFALL, ctx_.node_names.names()[ui]));
                        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                    }
                    break;
                case NodeType::STORAGE:
                    break;
                default:
                    if (deg > 1) {
                        ctx_.errors.push_back(
                            format_error(ERR_MULTI_OUTLET, ctx_.node_names.names()[ui]));
                        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                    }
                }
            }
        }
        // Gap #84b: legacy SWMM5 does not report ERROR 139 for regulators on
        // non-storage nodes in practice, so we suppress this check to match legacy output.
    }

#ifdef OPENSWMM_HAS_2D
    // 1a. Initialize optional 2D surface routing module.
    //     Builds mesh topology, vertex stencils, resolves coupling maps,
    //     suppresses ponding at coupled nodes, and initializes the 2D solver.
    //     initialize() throws std::runtime_error on invalid 2D input (bad mesh,
    //     unknown coupled node, out-of-range edge). This function is noexcept, so
    //     an escaping exception would std::terminate the process. Catch it and
    //     route the message through the error path so it reaches the .rpt and the
    //     open fails gracefully, exactly like a 1D validation error.
    try {
        struct RestoreOwnership {
            bool& flag;
            bool value;
            ~RestoreOwnership() { flag = value; }
        } restoreOwnership{surface_router_.checkpoint_owned_initialization_,
                           surface_router_.checkpoint_owned_initialization_};
        if (split_ && split_->spatial_sources)
            surface_router_.checkpoint_owned_initialization_ = true;
        {
            // #386: a run that keeps engine checkpoints runs the mesh as authored, so AMR
            // DYNAMIC stands down before the router attaches it: a checkpoint session, a hot
            // start or [RESTART] source that carries the checkpoint, and what start() records
            // with one (wants_native_hotstart, read here before the groundwater solver exists).
            const auto& o = surface_router_.options();
            const auto& aquifer = surface_router_.aquiferConfig();
            const bool gw = o.groundwater < 0 ? !aquifer.empty() : o.groundwater > 0;
            const bool date_native = ctx_.options.heat_transport ||
                                     !ctx_.frozen_ground.rows.empty() ||
                                     (gw && aquifer.options.independent_clock);
            surface_router_.amr_checkpointed_ =
                checkpoint_session_initializing_ || !pending_hotstart_checkpoint_.empty() ||
                (!ctx_.restart.record_file.empty() &&
                 (ctx_.restart.record_continuation || date_native)) ||
                (date_native && !ctx_.files.hotstart_saves.empty());
        }
        surface_router_.initialize(ctx_);
        // Under AMR DYNAMIC the router's mesh() is the authored mesh from here on, while the run
        // mesh changes size at each adapt: the report, the writers and the API read the former.
        ctx_.twod_io.mesh = &surface_router_.mesh();
        // Runoff mapped to cells ([2D_SUBCATCHMENT_CELL_MAP]) has no other destination.
        if (!surface_router_.mesh().subcatch_cells.empty()) {
            if (!surface_router_.isActive() || ctx_.options.ignore_2d)
                throw std::runtime_error("[2D_SUBCATCHMENT_CELL_MAP] subcatchments need an "
                                         "active 2D surface to deliver to.");
            for (int s = 0; s < ctx_.n_subcatches(); ++s)
                if (surface_router_.subcatchCells().mapped(s) && ownsSpatialSource(s))
                    throw std::runtime_error("Subcatchment " + ctx_.subcatch_names.name_of(s) +
                                             " cannot both deliver to 2D cells and be a spatial "
                                             "source.");
        }
        // The 2D router has just assigned each coupled junction's ponding
        // footprint (ctx_.nodes.ponded_area, ctx_.coupled_node). Dynamic wave
        // reads those live; the FV mesh copied them at init and must re-read.
        router_.refreshFvNodePonding(ctx_);
        if (!ctx_.options.ignore_2d && surface_router_.options().groundwater != 0 &&
            !surface_router_.subsurface().active() &&
            (!ctx_.reactions.subsurface_laws.empty() ||
             !surface_router_.aquiferConfig().boundaries.empty()))
            throw std::runtime_error(
                "Groundwater edge forcing and REACTION_SUBSURFACE require an active resolved mesh aquifer.");
        for (int n = 0; n < ctx_.n_nodes(); ++n)
            if (lidnode::bottomMode(ctx_, n) == LidNodeBottom::MeshAquifer &&
                // Split receivers resolve this owner from the matching surface
                // geometry before start; they deliberately have no aquifer solver.
                !(split_ && split_->role == SWMM_SPLIT_NETWORK &&
                  std::find(split_->lid_nodes.begin(), split_->lid_nodes.end(), n) !=
                      split_->lid_nodes.end()) &&
                (!surface_router_.isActive() || !surface_router_.subsurface().active() ||
                 n >= int(ctx_.nodes.aquifer2d_bed.size()) || !ctx_.nodes.aquifer2d_bed[n]))
                throw std::runtime_error(
                    "Mesh LID '" + ctx_.node_names.name_of(n) +
                    "' requires an active resolved 2D aquifer bottom connection.");
    } catch (const std::exception& e) {
        ctx_.errors.push_back(std::string("2D initialization failed: ") + e.what());
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
    } catch (...) {
        ctx_.errors.push_back("2D initialization failed: unknown error.");
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
    }

    // 1a-i. SR-2c/SP2: initialize 2D gridded rainfall when a TWO_D-target
    //       [SOFT_RAINFALL_GRID] source is configured. Opens the grid file and
    //       precomputes the per-triangle pixel mapping once. v1: one 2D grid
    //       source. FORCE_LOCATION no longer gates opening the grid: it only
    //       decides whether the /location plane overrides the gages (SR-2c).
    //       The /spread plane drives the 2D ROM's soft forcing (SP2) either way,
    //       which is what the USER_GUIDE has always said a spread-only grid does.
    for (const auto& gs : uncertainty_config_.grid_sources) {
        if (gs.target == uncertainty::GridTarget::TWO_D) {
            std::string inp_dir;
            if (!ctx_.inp_file_path.empty())
                inp_dir = std::filesystem::path(ctx_.inp_file_path).parent_path().string();
            surface_router_.initGridRainfall(gs, inp_dir);
            if (!surface_router_.gridInitError().empty()) {
                ctx_.errors.push_back(surface_router_.gridInitError());
                set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
            }
            break;
        }
    }

    // 1a-iii. SP4 (SR-2d): RUNOFF / INFLOWS grid targets with FORCE_LOCATION
    //         get their own readers + target mappings; staged per step.
    initSoftGridRuntimes();

    // 1a-ii. Build the optional 1D spectral ROM: triggered by an explicit
    //        [UNCERTAINTY] 1D source, or automatically when the 2D ROM is
    //        active (a coupled 1D+2D uncertainty run needs both sides, and
    //        SpectralROM::applyCouplingFlux already reads per-member 1D
    //        heads whenever setROM1D() has registered one — see buildROM1D).
    bool need_rom1d = uncertainty_config_.has_1d() || surface_router_.options().enable_rom;
    // Gage-level soft rainfall (SR-1a/1b) is itself a 1D uncertainty source:
    // any configured soft gage should activate the network ROM.
    for (int g = 0; g < ctx_.soft_rain.count() && !need_rom1d; ++g)
        if (ctx_.soft_rain.configured[static_cast<std::size_t>(g)])
            need_rom1d = true;
    if (need_rom1d) {
        buildROM1D();
    }

    // 1a-iii. Water-quality decay-rate uncertainty layer (PR 13b, ported for
    //         H6). Independent of the ROMs: active whenever an [UNCERTAINTY]
    //         QUALITY source is configured. Pollutant NAME -> index resolution
    //         is deliberately late (here, not at parse time) because
    //         [UNCERTAINTY] may precede [POLLUTANTS] in the file.
    wq_unc_active_ = uncertainty_config_.has_quality();
    if (wq_unc_active_) {
        // Anchor the first report interval on the deterministic start state.
        wq_conc_prev_ = ctx_.nodes.conc;

        const auto& quality_specs =
            uncertainty_config_.specs_for(uncertainty::LayerTarget::QUALITY);
        wq_pollut_indices_.clear();
        wq_pollut_perturbations_.clear();
        wq_pollut_dists_.clear();
        for (const auto& spec : quality_specs) {
            const int pollut_index = ctx_.pollutant_names.find(spec.name);
            if (pollut_index < 0) {
                // Recorded (report + swmm_get_warning_count), not just
                // emitted to a callback: a typo here silently produces an
                // empty band file otherwise.
                push_report_warning(
                    "[UNCERTAINTY] QUALITY: pollutant '" + spec.name +
                    "' not found in [POLLUTANTS]; its uncertainty bounds "
                    "will not be reported.",
                    SWMM_ERR_PARSE);
            }
            wq_pollut_indices_.push_back(pollut_index);
            wq_pollut_perturbations_.push_back(spec.perturbation);
            wq_pollut_dists_.push_back(spec.dist);
        }

        if (!rpt_path_.empty()) {
            std::string wq_csv_path = rpt_path_;
            const std::string rpt_ext = ".rpt";
            if (wq_csv_path.size() >= rpt_ext.size() &&
                wq_csv_path.compare(wq_csv_path.size() - rpt_ext.size(), rpt_ext.size(), rpt_ext) == 0) {
                wq_csv_path.replace(wq_csv_path.size() - rpt_ext.size(), rpt_ext.size(), ".wq_uncertainty.csv");
            } else {
                wq_csv_path += ".wq_uncertainty.csv";
            }
            wq_csv_.open(wq_csv_path);
            if (wq_csv_.is_open()) {
                // A decay-rate band over one report interval is a small
                // relative width (k·dt·1.8p, e.g. 1e-5 for slow decay):
                // the stream default of 6 significant digits would print
                // q05 == q50 == q95. 12 keeps the band resolvable.
                wq_csv_.precision(12);
                wq_csv_ << "time_s,node_name,pollutant,q05,q50,q95\n";
            }
        }
    }
#endif

    // 1b. Configure OpenMP thread count from THREADS option.
    //     0 = auto (omp_get_max_threads() + heuristics); N = honoured exactly,
    //     with warnings when N exceeds the logical CPUs / the runtime limit
    //     (see ThreadInfo.hpp and THREAD_LIMITS_AND_OVERSUBSCRIPTION_PLAN).
    //     DWSolver applies its own per-thread conduit-count gate.
    //     The global OMP thread count is also set for Runoff/Quality modules.
    {
        // Thread warnings are collected locally and pushed through
        // push_report_warning() at the end of this block so they reach both
        // the .rpt warning list and the host's warning callback.
        std::vector<std::string> thread_warnings;
        const int nt =
            threadinfo::resolveRequested(ctx_.options.num_threads, "OpenMP team", &thread_warnings);
        // No wait-policy override: like legacy, the runtime's own default
        // applies (libomp spins ~200 ms, then sleeps). Forcing active
        // waiting with an unbounded blocktime made a THREADS > 1 run 20-100x
        // slower whenever other work shared the CPUs.
        omp_set_num_threads(nt);
#if defined(SWMM_USE_OPENMP)
        // OMP_THREAD_LIMIT (or a runtime that refuses oversubscription) caps
        // the team silently — measure what we actually got and say so.
        if (nt > 1) {
            int got = 1;
#pragma omp parallel num_threads(nt)
            {
#pragma omp master
                got = omp_get_num_threads();
            }
            if (got < nt) {
                char buf[256];
                std::snprintf(buf, sizeof buf,
                              "THREADS = %d requested but the OpenMP runtime provided a "
                              "team of %d (OMP_THREAD_LIMIT or runtime policy).",
                              nt, got);
                thread_warnings.emplace_back(buf);
            }
        }
#endif

        // DWSolver gets its own thread count with per-thread conduit gate
        // (or the SWMM_DW_THREADS forced override).
        if (rm == RouteModel::DYNWAVE) {
            router_.setDWNumThreads(ctx_.options.num_threads, &thread_warnings);
        }

#ifdef OPENSWMM_HAS_2D
        for (const auto& w : surface_router_.threadWarnings())
            thread_warnings.push_back(w);
#endif
        for (const auto& w : thread_warnings)
            push_report_warning(w, 0); // code 0: advisory, no SWMM_WarnCode applies
    }

    // Initialize routing time-step histogram bins (log-scale from RouteStep
    // down to MinRouteStep, matching legacy stats.c stats_open). For DYNWAVE
    // legacy runs stats_open after dynwave_validate, which rounds MinRouteStep
    // up to a whole millisecond (#283) and clamps it to min(MinRouteStep,
    // RouteStep) then >= MINTIMESTEP.
    {
        double hist_min_step = ctx_.options.min_routing_step;
        if (rm == RouteModel::DYNWAVE || rm == RouteModel::FV) {
            hist_min_step = hydraulics::TimestepController::effective_minimum_step(
                ctx_.options, ctx_.options.routing_step);
        }
        ctx_.routing_stats.init_histogram(ctx_.options.routing_step, hist_min_step);
    }

    // NOTE: Conduit conveyance (beta, rough_factor, q_full) is computed in
    // PostParseResolver and then adjusted for conduit lengthening in
    // Routing::init(). Do not recompute here as it would overwrite the
    // lengthening adjustments.

    // 8. Controls: rules can be added via:
    //    a) Parsed from [CONTROLS] section text (needs rule parser)
    //    b) Built programmatically via C API (swmm_link_set_target_setting etc.)
    //    c) Registered via controls_.init(rules) before start()
    // The ControlEngine is ready to evaluate rules; rules vector may be empty
    // if all control is done via API runtime calls instead of rule text.

    // 9. Inflow solver: populate from ext_inflows + dwf_inflows data
    inflow_.init(ctx_);

    // 10a. RDII solver: initialize unit hydrograph groups
    rdii_.init(ctx_);
    // Gap #80: RDII UH validation
    {
        for (const auto& kv : rdii_.uhNameIndex()) {
            const std::string& uh_name = kv.first;
            int uh_i = kv.second;
            if (uh_i < 0 || uh_i >= static_cast<int>(rdii_.uh_params.size()))
                continue;
            const auto& uh = rdii_.uh_params[static_cast<std::size_t>(uh_i)];
            bool time_err = false, ratio_err = false;
            for (int m = 0; m < 12 && (!time_err || !ratio_err); ++m) {
                double rsum = 0.0;
                for (int k = 0; k < 3; ++k) {
                    // Legacy rdii.c:873: a zero base time means the UH does
                    // not exist for this month/term — skipped entirely, no
                    // rsum contribution.
                    if (uh.tBase[m][k] == 0.0)
                        continue;
                    // A base time short of the peak (K < 0 with R > 0) cuts
                    // the triangle off on its rising limb and loses -K of the
                    // unit volume; K = 0 (a vertical fall at the peak) still
                    // carries the whole volume and stays accepted (#293). EPA
                    // SWMM 5.2.4 checked only tPeak < 0 and ran
                    // simple-two-pump-model's CHES_47_SEP Short K = -0.42.
                    if (!time_err && (uh.tPeak[m][k] < 0.0 ||
                                      (uh.r[m][k] > 0.0 && uh.tBase[m][k] < uh.tPeak[m][k]))) {
                        ctx_.errors.push_back(format_error(ERR_UNITHYD_TIMES, uh_name));
                        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                        time_err = true;
                    }
                    if (uh.r[m][k] < 0.0) {
                        if (!ratio_err) {
                            ctx_.errors.push_back(format_error(ERR_UNITHYD_RATIOS, uh_name));
                            set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                            ratio_err = true;
                        }
                    } else {
                        rsum += uh.r[m][k];
                    }
                }
                if (!ratio_err && rsum > 1.01) {
                    ctx_.errors.push_back(format_error(ERR_UNITHYD_RATIOS, uh_name));
                    set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                    ratio_err = true;
                }
            }
        }
        // Validate RDII sewer areas
        const auto& assigns = ctx_.rdii_assigns;
        for (int i = 0; i < assigns.count(); ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (assigns.sewer_area[ui] < 0.0) {
                int ni = assigns.node_idx[ui];
                const std::string& nname =
                    (ni >= 0 && ni < ctx_.n_nodes())
                        ? ctx_.node_names.names()[static_cast<std::size_t>(ni)]
                        : "?";
                ctx_.errors.push_back(format_error(ERR_RDII_AREA, nname));
                set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
            }
        }
    }

    // 10b. Non-conduit hydraulic structures (pumps, orifices, weirs, outlets).
    // Phase 6 Stage D: the relational link side-tables are now populated
    // authoritatively at parse/resolve (LinksHandler + PostParseResolver +
    // Router::init) and on GeoPackage load, so the temporary build() mirror is
    // gone — the side-tables stand on their own.
    hydstruct_.init(ctx_);

    // 10b-1. Illegal DUMMY / ideal-pump connections (legacy ERROR 134).
    //
    // Ports legacy checkDummyLinks (toposort.c:480-528) and the degree test in
    // validateGeneralLayout (flowrout.c:301-313), which the C++ engine had
    // never carried over (plans/FULL_GAP_ANALYSIS.md:618).
    //
    // These are not cosmetic. A dummy link and an ideal pump are both PURE
    // PASS-THROUGHS: their discharge is defined as everything arriving at the
    // upstream node, so the node's continuity reduces to dV/dt = 0. That
    // definition is only well posed when the pass-through is the node's ONLY
    // outlet — give the node a second outlet and both links claim the whole
    // inflow, creating water — and it is circular when a node passes through to
    // another node that passes back, since neither arrival rate is defined
    // without the other.
    //
    // Runs after hydstruct_.init because that is what resolves a pump's curve
    // type (6 == ideal, HydStructures.cpp:147); it is not available earlier.
    // Restricted to the two models that implement the pass-through: KINWAVE
    // returns immediately on a dummy (kinwave.c:85) and STEADY gives it zero
    // area (flowrout.c:774), so neither can violate the invariant.
    if (rm == RouteModel::DYNWAVE || rm == RouteModel::FV) {
        const int n_ll = ctx_.n_links();
        const int n_nl = ctx_.n_nodes();
        auto is_pass_through = [&](std::size_t uj) {
            if (ctx_.links.type[uj] == LinkType::CONDUIT)
                return ctx_.links.xsect_shape[uj] == XsectShape::DUMMY;
            if (ctx_.links.type[uj] != LinkType::PUMP)
                return false;
            const int pr = ctx_.link_subtypes.pump_row(static_cast<int>(uj));
            return pr >= 0 &&
                   ctx_.link_subtypes.pumps.curve_type[static_cast<std::size_t>(pr)] == 6;
        };

        // Outgoing link count per node, and whether every incoming link is a
        // pass-through (legacy's `marked`: 1 = yes so far, −1 = disqualified).
        //
        // BOTH counts are taken on the AUTHORED orientation, recovered through
        // `direction`. An adverse-slope conduit has already had its node1 and
        // node2 SWAPPED under DW/FV (PostParseResolver, legacy conduit_reverse),
        // and legacy's own loops undo that swap: the degree count takes
        // `node1`, or `node2` when direction < 0 (toposort.c:75-91), and the
        // incoming mark takes `node2`, or `node1` when direction < 0
        // (toposort.c:502-512). Reading the post-swap node1 instead counts every
        // uphill pipe as LEAVING the node it actually enters: MC_STP in
        // noinflow-1200nodes is fed by three conduits that climb 17 ft to 32 ft,
        // so its outflow count read 4 where legacy reads 1, and its one real
        // outlet — a DUMMY to the outfall — was rejected as an illegal
        // connection on a network legacy routes without complaint.
        //
        // The same rule, with the same outfall redirect, is computed for
        // ctx_.nodes.degree further down this function; it is not reused here
        // only because that runs after this check.
        std::vector<int> n_out(static_cast<std::size_t>(n_nl), 0);
        std::vector<int> all_in_pass(static_cast<std::size_t>(n_nl), 0);
        for (int j = 0; j < n_ll; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            const int n1 = ctx_.links.node1[uj], n2 = ctx_.links.node2[uj];
            if (n1 < 0 || n1 >= n_nl || n2 < 0 || n2 >= n_nl)
                continue;
            const bool rev = ctx_.links.direction[uj] < 0;

            // Outflow count, credited to the downstream end when the upstream
            // one is an outfall (legacy toposort.c:82-90).
            int up = rev ? n2 : n1;
            if (ctx_.nodes.type[static_cast<std::size_t>(up)] == NodeType::OUTFALL)
                up = rev ? n1 : n2;
            n_out[static_cast<std::size_t>(up)]++;

            auto& m = all_in_pass[static_cast<std::size_t>(rev ? n1 : n2)];
            if (!is_pass_through(uj))
                m = -1;
            else if (m == 0)
                m = 1;
        }

        std::vector<uint8_t> reported(static_cast<std::size_t>(n_nl), 0);
        auto report = [&](int node) {
            if (node < 0 || node >= n_nl)
                return;
            auto un = static_cast<std::size_t>(node);
            if (reported[un])
                return; // one message per node, not per link
            reported[un] = 1;
            ctx_.errors.push_back(format_error(ERR_DUMMY_LINK, ctx_.node_names.names()[un]));
            set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
        };

        for (int j = 0; j < n_ll; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (!is_pass_through(uj))
                continue;
            const int n1 = ctx_.links.node1[uj];
            if (n1 < 0 || n1 >= n_nl)
                continue;
            const auto u1 = static_cast<std::size_t>(n1);
            // Must be the node's only outlet (flowrout.c:309).
            if (n_out[u1] > 1)
                report(n1);
            // Must not also be fed by a pass-through (toposort.c:522).
            if (all_in_pass[u1] > 0)
                report(n1);
            // A storage node's outlet cannot be a dummy: legacy link.c:1006-1014
            // rejects it because the pass-through would drain the whole storage
            // volume's inflow while the curve says otherwise.
            if (ctx_.links.type[uj] == LinkType::CONDUIT &&
                ctx_.nodes.type[u1] == NodeType::STORAGE)
                report(n1);
        }
    }

    // KINWAVE/STEADY evaluate orifice/weir/outlet/pump discharge inline inside
    // their sorted-link loop (legacy getLinkInflow), so the router needs the
    // structure solver itself — DW/FV get theirs via the non_conduit_fn
    // callback below. Must be wired before the first router_.step().
    router_.setStructureSolver(&hydstruct_);

    // 10c. Exfiltration solver: initialize Green-Ampt state for storage nodes
    exfil_.init(ctx_);

    // 10d. Inlet solver: initialize street inlet data
    inlet_.init(ctx_);
    // A submerged inlet's exchange is re-solved in every dynamic-wave Picard
    // iteration (legacy dynwave_execute -> inlet_iterateSubmerged, #32).
    // Under native FV routing the same exchange is re-solved at the top of
    // every solver cycle, against the heads the solver has reached.
    if (ctx_.inlet_usages.count() > 0) {
        router_.setLateralIterate([this](SimulationContext& ctx, double dt) {
            inlet_.iterateSubmerged(
                ctx, dt, [this](int j) { return router_.inletNodeStorageArea(j); }, dt);
        });
        router_.setInletConductance(
            [this](SimulationContext& ctx, const std::function<void(int, double)>& add) {
                inlet_.addSubmergedConductance(ctx, add);
            });
        router_.setFvLateralRefresh([this](SimulationContext& ctx, double dt, double t_elapsed) {
            inlet_.iterateSubmerged(
                ctx, dt, [this](int j) { return router_.inletNodeStorageArea(j); }, dt - t_elapsed);
        });
    } else {
        router_.setLateralIterate({});
        router_.setInletConductance({});
        router_.setFvLateralRefresh({});
    }

    // 10d. Interface file manager: initialize (files opened later in start())
    iface_.init(ctx_);

    // 10d-2. Sort routing events chronologically and resolve overlaps
    //        (matching legacy sortEvents() in routing.c)
    if (!ctx_.events.empty()) {
        std::sort(ctx_.events.begin(), ctx_.events.end(),
                  [](const SimulationContext::Event& a, const SimulationContext::Event& b) {
                      return a.start < b.start;
                  });
        // Resolve overlapping events
        for (size_t i = 0; i + 1 < ctx_.events.size(); ++i) {
            if (ctx_.events[i].end > ctx_.events[i + 1].start)
                ctx_.events[i].end = ctx_.events[i + 1].start;
        }
        next_event_ = 0;
        between_events_ = true; // legacy routing_open: BetweenEvents = (NumEvents > 0)
    }

    // 10e. Control rule parsing from [CONTROLS] section text.
    //      Surface parser errors so malformed rules don't get silently
    //      dropped (P1-C11). Legacy input.c returns ERR_RULE / ERR_KEYWORD
    //      / ERR_DATETIME via error_setInpError; we use the same channel
    //      via ctx.error_code / error_message.
    if (ctx_.control_rules.count() > 0) {
        // parseRuleText() appends, so clear first: initialize() may run more
        // than once over the same rule store, and swmm_control_add_rule()
        // compiles into this same engine once the model is initialized.
        controls_.clearRules();
        for (size_t i = 0; i < ctx_.control_rules.rule_text.size(); ++i) {
            const auto& text = ctx_.control_rules.rule_text[i];
            const int rc = controls_.parseRuleText(text, ctx_);
            if (rc < 0) {
                const auto& pe = controls_.lastParseError();
                ctx_.error_code = 217; // legacy ERR_RULE (error.h:174)
                // Numbered as legacy controls.c reports the same rejection;
                // v6's explanation and position follow as detail.
                std::string where = "in [CONTROLS] rule block #" + std::to_string(i + 1);
                if (pe.line > 0)
                    where += ", line " + std::to_string(pe.line);
                if (!pe.message.empty())
                    where += ": " + pe.message;
                ctx_.error_message =
                    format_error(pe.code > 0 ? pe.code : ERR_CONTROL_RULE, pe.token, where);
                ctx_.errors.push_back(ctx_.error_message);
                return;
            }
        }
    }
}

// ============================================================================
// initHydrology() — initialize hydrology solvers: runoff, snow, GW, LID
// ============================================================================

/**
 * @brief Initialize hydrology solvers: runoff, snow, groundwater, LID.
 *
 * @details Populates RunoffSoA from subcatchment properties, resizes gage
 *          states, and initializes snow, groundwater, and LID solvers.
 */
void SWMMEngine::initHydrology() noexcept {
    // 1. LID solver — must run before the runoff solver: it fills
    //    ctx_.subcatches.total_lid_area_ft2, which RunoffSolver::init()
    //    subtracts from the runoff-generating area (Gap #23). With the
    //    order reversed the array is still zeroed, the subtraction is a
    //    no-op, and the LID footprint's rainfall is counted twice
    //    (issue #131).
    lid_.init(ctx_);
    // Legacy opens every [LID_USAGE] report file while reading the input and
    // stops with ERROR 305 when it cannot (lid.c:564). The solver opens them
    // at the first save and, when that failed, ran on without the report and
    // without a message (issue #215). Probe them here, before any step; the
    // caller turns ctx_.errors into the initialization error.
    for (int t = 0; t < lid_.numGroups(); ++t) {
        const auto& g = lid_.group(t);
        for (int u = 0; u < g.count; ++u) {
            const auto& path = g.rpt_path[static_cast<std::size_t>(u)];
            if (path.empty())
                continue;
            if (std::FILE* probe = openswmm::io::fopen_utf8(path, "wt")) {
                std::fclose(probe);
                continue;
            }
            ctx_.errors.push_back(format_error(ERR_RPT_FILE, "", path));
        }
    }
    // A4: size the per-layer species block against the units the manager
    // just built, and seed whatever they already hold.
    transport::initLidLayerAge(ctx_, lid_);
    transport::initLidLayerTemperature(ctx_, lid_);

    // 2. Runoff solver: populate RunoffSoA from subcatchment properties
    runoff_.init(ctx_);
    if (const auto error = frost::initialize(ctx_); !error.empty()) {
        ctx_.errors.push_back(error);
        set_error(SWMM_ERR_PARSE, error.c_str());
    } else if (ctx_.frozen_ground.enabled() && ctx_.options.temp_source == 0) {
        ctx_.warnings.push_back("[FROZEN_GROUND] is set but no [TEMPERATURE] source is given; "
                                "the ground follows the default air temperature unless one is "
                                "forced at run time.");
    }

    // 2b. Store base values for pattern-adjusted subcatchment parameters
    {
        int ns = ctx_.n_subcatches();
        auto uns = static_cast<std::size_t>(ns);
        ctx_.base_n_perv.resize(uns);
        ctx_.base_ds_perv.resize(uns);
        for (int i = 0; i < ns; ++i) {
            auto ui = static_cast<std::size_t>(i);
            ctx_.base_n_perv[ui] = ctx_.subcatches.n_perv[ui];
            ctx_.base_ds_perv[ui] = ctx_.subcatches.ds_perv[ui];
        }
        // Check if any pattern assignments exist
        ctx_.has_subcatch_adj_patterns = false;
        for (size_t i = 0; i < ctx_.subcatch_n_perv_pattern.size(); ++i)
            if (ctx_.subcatch_n_perv_pattern[i] >= 0) {
                ctx_.has_subcatch_adj_patterns = true;
                break;
            }
        if (!ctx_.has_subcatch_adj_patterns) {
            for (size_t i = 0; i < ctx_.subcatch_d_store_pattern.size(); ++i)
                if (ctx_.subcatch_d_store_pattern[i] >= 0) {
                    ctx_.has_subcatch_adj_patterns = true;
                    break;
                }
        }
        if (!ctx_.has_subcatch_adj_patterns) {
            for (size_t i = 0; i < ctx_.subcatch_infil_pattern.size(); ++i)
                if (ctx_.subcatch_infil_pattern[i] >= 0) {
                    ctx_.has_subcatch_adj_patterns = true;
                    break;
                }
        }
    }

    // 3. Gage states
    gage_states_.resize(static_cast<std::size_t>(ctx_.n_gages()));

    // Both ordinary runoff and completed source owners use one snow setup.
    // Its per-subcatchment arrays are allocated only if a subcatchment has a
    // snowpack (they were ~2.5 KB per subcatchment in every model).
    if (const auto error = surface::initializeNativeSnow(ctx_, snow_, true); !error.empty()) {
        ctx_.errors.push_back(error);
        set_error(SWMM_ERR_PARSE, error.c_str());
    }

    // Date sanity (legacy project_validate, project.c:161-169): the run must
    // end after it starts, and the report window must begin before the end.
    // Push + set_error only (this function is void); the collected errors
    // abort the run at the initialize-time errors gate.
    // Gated on an EXPLICIT end date: a programmatically-built model reaches
    // initialize() through swmm_finalize_model with end_date still at its
    // zero default, and the check must not reject that build path.
    if (ctx_.options.end_date > 0.0 && ctx_.options.end_date <= ctx_.options.start_date) {
        ctx_.errors.push_back(format_error(ERR_START_DATE, ""));
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
    } else if (ctx_.options.report_start > 0.0 &&
               ctx_.options.end_date <= ctx_.options.report_start) {
        ctx_.errors.push_back(format_error(ERR_REPORT_DATE, ""));
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
    } else if (ctx_.options.end_date > 0.0) {
        // Legacy project_readInput (project.c:186-193): the reporting step,
        // clamped to the run's duration, cannot be shorter than the routing
        // step as written. One report is emitted per routing step, so a finer
        // report grid falls behind the routing clock and the output's time
        // axis lags the simulation: on the mixed-flow study's water-hammer
        // deck (REPORT_STEP 0.001 under ROUTING_STEP 0.002) the frame stamped
        // 60 ms held the state at 90 ms.
        double report_s = ctx_.options.report_step;
        const double duration_s = ctx_.options.totalDurationMs() / 1000.0;
        if (duration_s > 0.0 && report_s > duration_s)
            report_s = duration_s;
        if (report_s < ctx_.options.linkValidateRoutingStep()) {
            ctx_.errors.push_back(format_error(ERR_REPORT_STEP, ""));
            set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
        }
    }

    // Climate-file requirement (legacy climate_validate, climate.c:850-858):
    // FILE wind, FILE evaporation, or TEMPERATURE (Hargreaves) evaporation
    // need the [TEMPERATURE] FILE — its daily min/max drive them.
    if ((ctx_.options.wind_type == 1 || ctx_.options.evap_type == 4 ||
         ctx_.options.evap_type == 3) &&
        ctx_.options.temp_file.empty()) {
        ctx_.errors.push_back(format_error(ERR_NO_CLIMATE_FILE, ""));
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
    }

    // 5. Climate: transfer evaporation data from options to climate state
    {
        int evap_type = ctx_.options.evap_type;
        if (evap_type == 0) {
            // CONSTANT
            // EVAPRATE units follow the project's unit system: in/day (US) or
            // mm/day (SI). The conversion factor must therefore be selected by
            // the model's flow-unit system, not hardcoded to the US index — an
            // SI (CMS) model with `CONSTANT 3.0` means 3 mm/day, and using the
            // US factor (1036800 vs 26334720) over-evaporates by ~25×.
            ctx_.climate_state.evap_method = climate::EvapMethod::CONSTANT;
            ctx_.climate_state.evaprate_ucf = ucf::UCF(ucf::EVAPRATE, ctx_.options);
            // legacy keeps the constant in monthlyEvap[0]; setEvap re-derives
            // Evap.rate from it every runoff step before the adjustment.
            ctx_.climate_state.monthly_evap[0] = ctx_.options.evap_values[0];
            ctx_.climate_state.evap_rate =
                ctx_.options.evap_values[0] / ucf::UCF(ucf::EVAPRATE, ctx_.options);
        } else if (evap_type == 1) {
            // MONTHLY
            ctx_.climate_state.evap_method = climate::EvapMethod::MONTHLY;
            ctx_.climate_state.evaprate_ucf = ucf::UCF(ucf::EVAPRATE, ctx_.options);
            for (int i = 0; i < 12; ++i)
                ctx_.climate_state.monthly_evap[i] = ctx_.options.evap_values[i];
        } else if (evap_type == 2) {
            ctx_.climate_state.evap_method = climate::EvapMethod::TIMESERIES;
        } else if (evap_type == 3) {
            ctx_.climate_state.evap_method = climate::EvapMethod::TEMPERATURE;
        } else if (evap_type == 4) {
            ctx_.climate_state.evap_method = climate::EvapMethod::PAN;
        }

        // Transfer latitude for Hargreaves ET calculation
        ctx_.climate_state.latitude = ctx_.options.snow_lat;

        // Transfer site elevation for psychrometric constant (Gap #8) —
        // legacy Temp.elev = x[3] / UCF(LENGTH) — and the rain/snow dividing
        // temperature, in degF internally (legacy converts degC at parse).
        ctx_.climate_state.elev = ctx_.options.snow_elev / ucf::UCF(ucf::LENGTH, ctx_.options);
        ctx_.climate_state.snow_divt =
            (ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units)) == 1)
                ? 9. / 5. * ctx_.options.snow_divt + constants::F_AT_0C
                : ctx_.options.snow_divt;

        // Transfer longitude/solar-time correction. The [TEMPERATURE] SNOWMELT
        // field and the C API store minutes; ClimateState::dtlong is in hours
        // (used directly in the sunrise/sunset calc), matching legacy
        // climate.c (Temp.dtlong = x[5] / 60.0).
        ctx_.climate_state.dtlong = ctx_.options.snow_dtlong / 60.0;

        // Transfer monthly adjustment arrays
        for (int i = 0; i < 12; ++i) {
            // legacy climate_validate: an SI deck's degC adjustment is a
            // degF DIFFERENCE, x 9/5.
            ctx_.climate_state.adjust_temp[i] =
                ctx_.adjust_temp[i] *
                ((ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units)) == 1) ? 9.0 / 5.0
                                                                                      : 1.0);
            ctx_.climate_state.adjust_evap[i] =
                ctx_.adjust_evap[i] /
                ucf::UCF(ucf::EVAPRATE, ctx_.options); // legacy climate_validate
            ctx_.climate_state.adjust_rain[i] = ctx_.adjust_rain[i];
            ctx_.climate_state.adjust_hydcon[i] = ctx_.adjust_hydcon[i];
        }

        // Resolve timeseries names to table indices
        if (ctx_.options.temp_source == 1 && !ctx_.options.temp_ts_name.empty()) {
            ctx_.climate_state.temp_ts_index = ctx_.find_timeseries(ctx_.options.temp_ts_name);
        }

        // With NO temperature source, legacy's air temperature stays at its
        // project_setDefaults value: `Temp.ta = 70.0` degF (project.c:941).
        // climate.c's setTemp never reassigns it without FILE_TEMP or
        // TSERIES_TEMP data, so a deck with no [TEMPERATURE] section computes
        // AND reports with 70 degF — 21.11 degC after the SI display
        // conversion (221-h-h-si-units-elements, 15-subs-si-units). A deck
        // with no subcatchments still reports a raw 0, because legacy assigns
        // SYS_TEMPERATURE only inside output_saveSubcatchResults — that path
        // is the has_subcatchments guard at the snapshot, not this default.
        //
        // An API-prescribed temperature still overrides this, exactly as
        // legacy's `Temp.apiTemp` does (climate.c:1222).
        if (ctx_.options.temp_source == 0 && ctx_.climate_state.temp_ts_index < 0) {
            ctx_.climate_state.temperature_src = 70.0;
            ctx_.climate_state.temperature = 70.0;
        }
        if (evap_type == 2 && !ctx_.options.evap_ts_name.empty()) {
            ctx_.climate_state.evap_ts_index = ctx_.find_timeseries(ctx_.options.evap_ts_name);
        }
        // legacy climate_initState: NextEvapDate / NextEvapRate. A time-series
        // evaporation starts on its first entry (or, if that lies before the
        // start date, on the first entry at or after it) and holds each
        // entry's rate until the next entry's date — it is never interpolated.
        {
            auto& cs = ctx_.climate_state;
            cs.next_evap_date = ctx_.options.start_date;
            cs.next_evap_rate = 0.0;
            cs.evap_ts_pos = -1;
            if (cs.evap_method == climate::EvapMethod::TIMESERIES && cs.evap_ts_index >= 0) {
                const auto& tbl = ctx_.tables.tables[static_cast<std::size_t>(cs.evap_ts_index)];
                if (!tbl.x.empty()) {
                    cs.evap_ts_pos = 0;
                    cs.next_evap_date = tbl.x[0];
                    cs.next_evap_rate = tbl.y[0];
                }
                if (cs.next_evap_date < ctx_.options.start_date)
                    setNextEvapDate(ctx_.options.start_date);
                cs.evap_rate = cs.next_evap_rate / ucf::UCF(ucf::EVAPRATE, ctx_.options);
                setNextEvapDate(cs.next_evap_date);
            }
        }
        if (ctx_.options.humidity_type == 2 && !ctx_.options.humidity_ts_name.empty()) {
            ctx_.climate_state.humidity_ts_index =
                ctx_.find_timeseries(ctx_.options.humidity_ts_name);
        }

        // Resolve recovery pattern name to pattern index (case-insensitive)
        if (!ctx_.options.evap_recovery_pat.empty()) {
            int np = ctx_.patterns.count();
            for (int i = 0; i < np; ++i) {
                if (ieq(ctx_.patterns.names[static_cast<std::size_t>(i)],
                        ctx_.options.evap_recovery_pat)) {
                    ctx_.climate_state.recovery_pat_index = i;
                    break;
                }
            }
        }

        // Open climate file if temperature or evaporation uses FILE source.
        // Use the RESOLVED path: `.original` is the token as authored, so a
        // relative one fopen()s against the process cwd rather than the .inp
        // directory — and ClimateFileReader::open just returns false, which
        // nothing here checks, so the run silently proceeds with no climate
        // data. `.absolute` is filled by resolve_external_file_slots; fall back
        // to the token for programmatic models where the resolver never ran.
        if ((ctx_.options.temp_source == 2 || evap_type == 4) && !ctx_.options.temp_file.empty()) {
            int us = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
            const std::string& climate_path = !ctx_.options.temp_file.absolute.empty()
                                                  ? ctx_.options.temp_file.absolute
                                                  : ctx_.options.temp_file.original;
            if (!climate_file_.open(climate_path, ctx_.options.temp_file_start, us,
                                    ctx_.options.temp_units)) {
                ctx_.warnings.push_back("[TEMPERATURE] climate file '" + climate_path +
                                        "' could not be opened or its format was not recognized — "
                                        "no climate data will be applied");
            }
            // A FILE start date shifts which file day each simulation day
            // reads (legacy positions the file there and steps one day per
            // simulated day); without one the file is read at the sim dates.
            climate_file_.setDayOffset(ctx_.options.temp_file_start > 0.0
                                           ? std::floor(ctx_.options.temp_file_start) -
                                                 std::floor(ctx_.options.start_date)
                                           : 0.0);
            // legacy climate_openFile seeds both held temperatures with
            // Temp.ta (70 degF) before the first file day is read.
            ctx_.climate_state.file_tmin = 70.0;
            ctx_.climate_state.file_tmax = 70.0;
        }
    }

    if (const auto error = climate::initializeRadiation(ctx_); !error.empty()) {
        ctx_.errors.push_back(error);
        set_error(SWMM_ERR_PARSE, error.c_str());
    }

    // 6. Groundwater solver: init and populate from parsed aquifer/GW data.
    // Its per-subcatchment arrays are allocated only if a subcatchment has an
    // aquifer; every reader skips subcatchments without one.
    {
        const auto& aquifers = ctx_.subcatches.gw_aquifer;
        const bool any_aquifer =
            std::any_of(aquifers.begin(), aquifers.end(), [](int a) { return a >= 0; });
        groundwater_.init(any_aquifer ? ctx_.n_subcatches() : 0);
    }
    {
        auto& gw = groundwater_.state();
        int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
        for (int i = 0; i < ctx_.n_subcatches(); ++i) {
            auto ui = static_cast<std::size_t>(i);
            int aq_idx = ctx_.subcatches.gw_aquifer[ui];
            if (aq_idx < 0)
                continue;
            auto uaq = static_cast<std::size_t>(aq_idx);

            // Copy aquifer properties
            gw.porosity[ui] = ctx_.aquifers.porosity[uaq];
            gw.field_cap[ui] = ctx_.aquifers.field_capacity[uaq];
            gw.wilt_point[ui] = ctx_.aquifers.wilting_point[uaq];
            // All conversions match legacy gwater.c line 170-182
            gw.k_sat[ui] = ctx_.aquifers.conductivity[uaq] / ucf::Ucf[ucf::RAINFALL][unit_sys];
            gw.k_slope[ui] = ctx_.aquifers.conduct_slope[uaq];
            gw.tension_slope[ui] =
                ctx_.aquifers.tension_slope[uaq] / ucf::Ucf[ucf::LENGTH][unit_sys];
            gw.upper_evap_frac[ui] = ctx_.aquifers.upper_evap[uaq];
            // Resolve upper evaporation pattern name to index (case-insensitive)
            gw.upper_evap_pat[ui] = -1;
            const auto& pat_name = ctx_.aquifers.upper_evap_pat[uaq];
            if (!pat_name.empty())
                gw.upper_evap_pat[ui] = ctx_.patterns.find(pat_name);
            gw.lower_evap_depth[ui] =
                ctx_.aquifers.lower_evap[uaq] / ucf::Ucf[ucf::LENGTH][unit_sys];
            gw.lower_loss_coeff[ui] =
                ctx_.aquifers.lower_loss[uaq] / ucf::Ucf[ucf::RAINFALL][unit_sys];
            // The [GROUNDWATER] row's optional Ebot / Wgw / Umc override the
            // aquifer's bottom elevation, initial water table and initial
            // moisture (legacy gwater_validate fills MISSING from the
            // aquifer); Egwt overrides the node invert as the lateral-flow
            // threshold (legacy Hstar = nodeElev - bottomElev, else
            // Node.invertElev - bottomElev). Every elevation is converted to
            // ft as legacy does at read (x / UCF(LENGTH)) and the depths are
            // then differences of converted elevations. Before this the
            // threshold was the raw Egwt (0 for `*`, so a water table 10 ft
            // over a 10 ft-high invert drove 1680 cfs into the node on the
            // Dupuit deck), the initial lower depth was the water-table
            // ELEVATION rather than its height above the bottom, and the
            // three overrides were ignored.
            const double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];
            const double bot_elev = (ctx_.subcatches.gw_bot_elev[ui] != constants::MISSING)
                                        ? ctx_.subcatches.gw_bot_elev[ui] / ucf_len
                                        : ctx_.aquifers.bottom_elev[uaq] / ucf_len;
            const double wt_elev = (ctx_.subcatches.gw_wt_elev[ui] != constants::MISSING)
                                       ? ctx_.subcatches.gw_wt_elev[ui] / ucf_len
                                       : ctx_.aquifers.water_table_elev[uaq] / ucf_len;
            const double surf_elev = ctx_.subcatches.gw_surf_elev[ui] / ucf_len;
            gw.total_depth[ui] = surf_elev - bot_elev;
            gw.bottom_elev[ui] = bot_elev;

            // Copy GW lateral flow coefficients
            gw.a1[ui] = ctx_.subcatches.gw_a1[ui];
            gw.b1[ui] = ctx_.subcatches.gw_b1[ui];
            gw.a2[ui] = ctx_.subcatches.gw_a2[ui];
            gw.b2[ui] = ctx_.subcatches.gw_b2[ui];
            gw.a3[ui] = ctx_.subcatches.gw_a3[ui];
            {
                double node_elev;
                if (ctx_.subcatches.gw_hstar[ui] != constants::MISSING) {
                    node_elev = ctx_.subcatches.gw_hstar[ui] / ucf_len;
                } else {
                    int gwn = ctx_.subcatches.gw_node[ui];
                    if (gwn < 0)
                        gwn = ctx_.subcatches.outlet_node[ui];
                    node_elev = (gwn >= 0 && gwn < ctx_.n_nodes())
                                    ? ctx_.nodes.invert_elev[static_cast<std::size_t>(gwn)]
                                    : 0.0;
                }
                gw.h_star[ui] = node_elev - bot_elev;
            }

            // Initial conditions (legacy gwater_initState)
            double theta0 = (ctx_.subcatches.gw_upper_moist[ui] != constants::MISSING)
                                ? ctx_.subcatches.gw_upper_moist[ui]
                                : ctx_.aquifers.upper_moist[uaq];
            if (theta0 >= gw.porosity[ui])
                theta0 = gw.porosity[ui] - constants::XTOL;
            gw.theta[ui] = theta0;
            double lower0 = wt_elev - bot_elev;
            if (lower0 >= gw.total_depth[ui])
                lower0 = gw.total_depth[ui] - constants::XTOL;
            gw.lower_depth[ui] = lower0;
        }

        // Parse [GWF] custom expressions (stored in ext_options during input parsing).
        // Format: ext_options["GWF:<subcatch_name>:LATERAL"] = expression string
        //         ext_options["GWF:<subcatch_name>:DEEP"]    = expression string
        for (int i = 0; i < ctx_.n_subcatches(); ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ctx_.subcatches.gw_aquifer[ui] < 0)
                continue;

            const std::string& sc_name = ctx_.subcatch_names.names()[ui];

            // An expression that fails to compile is a model error, not
            // something to drop silently (legacy ERR_MATH_EXPR). gwf_validate
            // is stricter than mathexpr::parse (unknown identifiers would
            // otherwise evaluate to 0.0) and supplies the diagnostic.
            auto compile = [&](const char* type, mathexpr::Expression& out) {
                auto it = ctx_.options.ext_options.find("GWF:" + sc_name + ":" + type);
                if (it == ctx_.options.ext_options.end() || it->second.empty())
                    return;
                std::string msg;
                int col = -1;
                mathexpr::Expression expr;
                if (groundwater::gwf_validate(it->second, msg, col) != 0 ||
                    mathexpr::parse(it->second, expr) != 0 || !expr.valid) {
                    ctx_.errors.push_back(format_error(ERR_MATH_EXPR, "",
                                                       "in [GWF] " + std::string(type) +
                                                           " for Subcatchment " + sc_name + ": " +
                                                           msg));
                    set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                    return;
                }
                mathexpr::bind_variables(expr, groundwater::GW_VAR_NAMES, groundwater::GWV_MAX);
                out = std::move(expr);
            };
            compile("LATERAL", gw.lateral_expr[ui]);
            compile("DEEP", gw.deep_expr[ui]);
        }
    }

    // Gap #81: Aquifer parameter validation
    {
        int naq = ctx_.aquifers.count();
        for (int a = 0; a < naq; ++a) {
            auto ua = static_cast<std::size_t>(a);
            const std::string& aname = ctx_.aquifers.names[ua];
            double por = ctx_.aquifers.porosity[ua];
            double fc = ctx_.aquifers.field_capacity[ua];
            double wp = ctx_.aquifers.wilting_point[ua];
            double ksat = ctx_.aquifers.conductivity[ua];
            double uevap = ctx_.aquifers.upper_evap[ua];
            bool bad = (por <= 0.0 || por > 1.0 || fc < 0.0 || fc >= por || wp < 0.0 || wp >= fc ||
                        ksat < 0.0 || uevap < 0.0 || uevap > 1.0);
            if (bad) {
                ctx_.errors.push_back(format_error(ERR_AQUIFER_PARAMS, aname));
                set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
            }
        }
    }

    // 7. LID solver: initialized first (step 1) so total_lid_area_ft2 is
    //    populated before RunoffSolver::init() consumes it.

    // Gap #82: LID parameter validation
    {
        int nlid = ctx_.lid_controls.count();
        for (int j = 0; j < nlid; ++j) {
            auto uj = static_cast<std::size_t>(j);
            const std::string& lname = ctx_.lid_controls.names[uj];
            // Soil layer: [0]=thickness, [1]=porosity, [2]=fieldCap, [3]=wiltPt
            if (uj < ctx_.lid_controls.soil.size()) {
                const auto& s = ctx_.lid_controls.soil[uj];
                if (s[0] > 0.0) { // soil layer defined
                    if (s[1] <= 0.0 || s[1] > 1.0 || s[2] < 0.0 || s[2] >= s[1] || s[3] < 0.0 ||
                        s[3] >= s[2]) {
                        ctx_.errors.push_back(format_error(ERR_LID_PARAMS, lname));
                        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                    }
                }
            }
            // Storage layer: [0]=thickness, [1]=void RATIO (voids/solids),
            // converted to a fraction p/(p+1) in LIDSolver::init (issue #102).
            // Legacy readStorageData accepts any non-negative ratio; a cap at
            // 1.0 here would silently limit storage to 50 % voids.
            if (uj < ctx_.lid_controls.storage.size()) {
                const auto& s = ctx_.lid_controls.storage[uj];
                if (s[0] > 0.0 && s[1] <= 0.0) {
                    ctx_.errors.push_back(format_error(ERR_LID_PARAMS, lname));
                    set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                }
            }
            // Pavement layer: [0]=thickness, [1]=void RATIO — same convention.
            if (uj < ctx_.lid_controls.pavement.size()) {
                const auto& p = ctx_.lid_controls.pavement[uj];
                if (p[0] > 0.0 && p[1] <= 0.0) {
                    ctx_.errors.push_back(format_error(ERR_LID_PARAMS, lname));
                    set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                }
            }
            // Drain layer: [4]=hOpen, [5]=hClose — hOpen must be >= hClose
            if (uj < ctx_.lid_controls.drain.size()) {
                const auto& d = ctx_.lid_controls.drain[uj];
                if (d[0] > 0.0 && d[4] < d[5]) { // drain enabled and hOpen < hClose
                    ctx_.errors.push_back(format_error(ERR_LID_PARAMS, lname));
                    set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
                }
            }
            // Rooftop disconnection: its only outlet is the surface flow
            // alpha = PHI / roughness * sqrt(slope), and it can never
            // overflow, so roughness 0 (alpha 0) holds every drop on the
            // roof with no message (#291). The other types read roughness
            // 0 as immediate overflow and keep it.
            if (uj < ctx_.lid_controls.surface.size() && ctx_.lid_controls.lid_type[uj] == "RD" &&
                ctx_.lid_controls.surface[uj][2] <= 0.0) {
                ctx_.errors.push_back(format_error(ERR_LID_PARAMS, lname));
                set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
            }
        }
    }
}

// ============================================================================
// initQuality() — initialize water quality: landuse, surface quality, mass bal
// ============================================================================

/**
 * @brief Initialize water quality: landuse solver, surface quality, mass balance.
 *
 * @details Initializes the quality routing solver, treatment arrays,
 *          buildup/washoff data, landuse solver parameters, surface quality
 *          state, quality mass balance vectors, and initial buildup from
 *          antecedent dry days.
 */
void SWMMEngine::initQuality() noexcept {
    // 7. Quality solver
    quality_.init(ctx_.n_nodes(), ctx_.n_links(), ctx_.n_pollutants());

    // Heat checkpoints can occur on a hydrology boundary before the first
    // quality routing call. Seed the complete thermal layout at initialize.
    if (ctx_.options.heat_transport) {
        const double initial =
            ctx_.heat_config.global_temp[static_cast<int>(HeatSource::INITIAL_STATE)];
        ctx_.heat_state.resize(ctx_.n_nodes(), ctx_.n_links(), initial);
        transport::applyInitialTempOverrides(ctx_);
        ctx_.heat_state.legacy_seeded = true;
    }

    // Seed initial concentrations from [POLLUTANTS] Cinit. A wet node/link
    // starts at the pollutant's initial concentration, a dry one at zero —
    // legacy qualrout.c qualrout_init(), called from routing_open() at the
    // same point in the sequence (after the router has set initial depths).
    // Without this every run started clean and "Initial Stored Mass" was
    // always 0.
    {
        const int np = ctx_.n_pollutants();
        // USE HOTSTART has already restored routing quality before module
        // initialization. Saved concentrations override Cinit and per-element
        // seeds, including at dry elements (legacy hotstart.c readRouting).
        // A deferred native file is applied after this, as the C API applies
        // one, so the seed runs first exactly as it does there.
        if (np > 0 && (ctx_.files.hotstart_use_path.empty() || hotstart_deferred_)) {
            // Legacy qualrout.c: static const double ZeroDepth = 0.003281 (1 mm).
            constexpr double zero_depth = 0.003281;
            for (int i = 0; i < ctx_.n_nodes(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                const bool wet = ctx_.nodes.depth[ui] > zero_depth;
                for (int p = 0; p < np; ++p) {
                    const auto idx =
                        ui * static_cast<std::size_t>(np) + static_cast<std::size_t>(p);
                    if (idx >= ctx_.nodes.conc.size())
                        continue;
                    const double c =
                        wet ? ctx_.pollutants.init_conc[static_cast<std::size_t>(p)] : 0.0;
                    ctx_.nodes.conc[idx] = c;
                    ctx_.nodes.conc_old[idx] = c;
                }
            }
            for (int j = 0; j < ctx_.n_links(); ++j) {
                const auto uj = static_cast<std::size_t>(j);
                const bool wet = ctx_.links.depth[uj] > zero_depth;
                for (int p = 0; p < np; ++p) {
                    const auto idx =
                        uj * static_cast<std::size_t>(np) + static_cast<std::size_t>(p);
                    if (idx >= ctx_.links.conc.size())
                        continue;
                    const double c =
                        wet ? ctx_.pollutants.init_conc[static_cast<std::size_t>(p)] : 0.0;
                    ctx_.links.conc[idx] = c;
                    ctx_.links.conc_old[idx] = c;
                }
            }

            // [INITIAL_QUALITY] per-element pollutant overrides — applied
            // after the global Cinit seed ("specific beats general"), wet or
            // dry (D-IQ4: an explicit per-element row is the user's intent,
            // unlike the global default; mass stays C·V-safe because a dry
            // element holds no volume). One write site feeds all three
            // quality engines (D-IQ6): ARD and LARD both initialize lazily
            // on their first step FROM these arrays, and the legacy CSTR
            // routes on them directly. Reserved-species rows (age /
            // temperature, kind < 0) are consumed at their seed sites (E-A3).
            // USE HOTSTART bypasses both cold-start seeds (D-IQ5).
            {
                const auto& iq = ctx_.initial_quality;
                for (int r = 0; r < iq.count(); ++r) {
                    const auto ur = static_cast<std::size_t>(r);
                    const int k = iq.kind[ur];
                    if (k < 0 || k >= np)
                        continue; // reserved/unresolved
                    const int ei = iq.elem_idx[ur];
                    if (ei < 0)
                        continue;
                    auto& conc = iq.is_link[ur] ? ctx_.links.conc : ctx_.nodes.conc;
                    auto& conc_old = iq.is_link[ur] ? ctx_.links.conc_old : ctx_.nodes.conc_old;
                    const auto idx = static_cast<std::size_t>(ei) * static_cast<std::size_t>(np) +
                                     static_cast<std::size_t>(k);
                    if (idx >= conc.size())
                        continue;
                    conc[idx] = iq.value[ur];
                    conc_old[idx] = iq.value[ur];
                }
            }
        }
    }

    // 10. Treatment: resize for nodes x pollutants + compile expressions
    if (ctx_.n_pollutants() > 0 && ctx_.n_nodes() > 0) {
        if (ctx_.treatment.n_nodes == 0) {
            ctx_.treatment.resize(ctx_.n_nodes(), ctx_.n_pollutants());
        }
        // Compile treatment expressions
        int np = ctx_.n_pollutants();
        for (int n = 0; n < ctx_.n_nodes(); ++n) {
            for (int p = 0; p < np; ++p) {
                auto idx = static_cast<std::size_t>(n * np + p);
                const auto& expr_str = ctx_.treatment.expressions[idx];
                if (expr_str.empty())
                    continue;
                treatment::TreatExpr te;
                if (treatment::parse(expr_str, te, ctx_.pollutant_names.names()) == 0) {
                    te.pollutant_idx = p;
                    ctx_.treatment.compiled[idx] = std::move(te);
                    ctx_.treatment.has_treatment[static_cast<std::size_t>(n)] = true;
                }
            }
        }
    }

    // Gap #85: Cyclic treatment expression detection
    // A cycle exists when pollutant p's expression references R_POLLUT(q)
    // and pollutant q's expression references R_POLLUT(p) (directly or transitively).
    if (ctx_.n_pollutants() > 0 && ctx_.n_nodes() > 0) {
        int np = ctx_.n_pollutants();
        int nn = ctx_.n_nodes();
        for (int n = 0; n < nn; ++n) {
            auto un = static_cast<std::size_t>(n);
            if (!ctx_.treatment.has_treatment[un])
                continue;
            // Build dependency: dep[p] = set of pollutants that p's expression depends on
            std::vector<std::vector<int>> dep(static_cast<std::size_t>(np));
            for (int p = 0; p < np; ++p) {
                auto idx = static_cast<std::size_t>(n * np + p);
                const auto& te = ctx_.treatment.compiled[idx];
                for (const auto& tok : te.tokens) {
                    if (tok.type == treatment::TokenType::VARIABLE &&
                        tok.var == treatment::TreatVar::R_POLLUT && tok.pollut_ref >= 0 &&
                        tok.pollut_ref < np && tok.pollut_ref != p) {
                        dep[static_cast<std::size_t>(p)].push_back(tok.pollut_ref);
                    }
                }
            }
            // DFS cycle detection
            std::vector<int> color(static_cast<std::size_t>(np), 0); // 0=white,1=gray,2=black
            bool cycle = false;
            std::function<void(int)> dfs = [&](int p) {
                if (cycle)
                    return;
                color[static_cast<std::size_t>(p)] = 1;
                for (int q : dep[static_cast<std::size_t>(p)]) {
                    if (color[static_cast<std::size_t>(q)] == 1) {
                        cycle = true;
                        return;
                    }
                    if (color[static_cast<std::size_t>(q)] == 0)
                        dfs(q);
                }
                color[static_cast<std::size_t>(p)] = 2;
            };
            for (int p = 0; p < np && !cycle; ++p)
                if (color[static_cast<std::size_t>(p)] == 0)
                    dfs(p);
            if (cycle) {
                const auto& nname = ctx_.node_names.names()[un];
                ctx_.errors.push_back(format_error(ERR_CYCLIC_TREATMENT, nname));
                set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
            }
        }
    }

    // 11. Buildup/washoff: resize for landuses x pollutants
    if (ctx_.n_landuses() > 0 && ctx_.n_pollutants() > 0) {
        if (ctx_.buildup.n_landuses == 0) {
            ctx_.buildup.resize(ctx_.n_landuses(), ctx_.n_pollutants());
            ctx_.washoff.resize(ctx_.n_landuses(), ctx_.n_pollutants());
        }
    }

    // 11b. Initialize landuse quality solver and surface quality state
    if (ctx_.n_pollutants() > 0) {
        int nlu = std::max(ctx_.n_landuses(), 1);
        int np = ctx_.n_pollutants();
        landuse_solver_.init(nlu, np);
        surface_quality_.resize(ctx_.n_subcatches(), nlu, np);
        ctx_.subcatches.resize_total_load(ctx_.n_subcatches(), np);

        // Transfer parsed BuildupData/WashoffData into LanduseSolver params
        refreshLanduseParams();

        // Initialize quality mass balance vectors
        ctx_.mass_balance.resize_quality(np);

        // Initial surface buildup — legacy landuse_getInitBuildup
        // (landuse.c:347-400), which runs for EVERY land use of EVERY
        // subcatchment whatever DRY_DAYS is, and takes one of two branches
        // per pollutant:
        //
        //   a [LOADINGS] initial loading, if one was supplied, seeds
        //   `initBuildup[p] * fArea` — a mass per unit AREA, applied whether
        //   or not the land use has a buildup function at all;
        //
        //   otherwise the land use's own buildup function is run over the
        //   antecedent dry period.
        //
        // v6 ran only the second branch, and only when DRY_DAYS was
        // positive, so every [LOADINGS] row was inert. swmm5buildupwashoff
        // starts legacy with 40 kg of SF1 on the ground and started v6 with
        // nothing — its first-flush washoff read 1.9 mg/L against legacy's
        // 3600.
        //
        // Buildup is stored PER LAND USE and PER NORMALIZER UNIT:
        // buildup[bu_idx(sc,lu,p)] * norm is the absolute mass.
        const double dry_days = ctx_.options.dry_days;
        if (ctx_.n_landuses() > 0) {
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                for (int lu = 0; lu < nlu; ++lu) {
                    // legacy landuse_initState (landuse.c:377):
                    //     lastSwept = StartDateTime - sweepDays0
                    // — the days-since-last-sweep clock STARTS at the
                    // [LANDUSES] SweepDays0 column, for every land use,
                    // covered or not. Left at zero, a deck due for its first
                    // sweep at t = 0 (runoff46-sw5: interval 1 day,
                    // days-since-last 1) never swept within a short run:
                    // legacy removed 886 lbs of COD there, v6 0.000.
                    {
                        auto sw_idx =
                            ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
                        if (sw_idx < ctx_.subcatches.sweep_last_swept.size())
                            ctx_.subcatches.sweep_last_swept[sw_idx] =
                                ctx_.landuses.last_swept[static_cast<std::size_t>(lu)];
                    }
                    auto cov_idx =
                        ui * static_cast<std::size_t>(nlu) + static_cast<std::size_t>(lu);
                    double frac = (cov_idx < ctx_.subcatches.coverage.size())
                                      ? ctx_.subcatches.coverage[cov_idx] / 100.0
                                      : 0.0;
                    if (frac <= 0.0)
                        continue;

                    // legacy fArea = fraction * area, in the user's land-area
                    // units (landuse.c:377) — the [LOADINGS] multiplier.
                    const double f_area = frac * ctx_.subcatches.area[ui];

                    for (int p = 0; p < np; ++p) {
                        auto k = static_cast<std::size_t>(lu * np + p);
                        const auto& bp = landuse_solver_.buildup_params[k];

                        const double norm =
                            (bp.normalizer == 0) ? f_area : frac * ctx_.subcatches.curb_length[ui];

                        const auto li =
                            ui * static_cast<std::size_t>(np) + static_cast<std::size_t>(p);
                        const double init_load = (li < ctx_.subcatches.init_loading.size())
                                                     ? ctx_.subcatches.init_loading[li]
                                                     : 0.0;

                        double mass = 0.0; // per normalizer unit
                        if (init_load > 0.0) {
                            // Legacy multiplies the loading by fArea whatever
                            // the buildup function's own normalizer is, so
                            // convert into the per-normalizer store. For the
                            // PER_AREA default norm IS f_area and the ratio
                            // is exactly 1.
                            if (norm > 0.0)
                                mass = init_load * f_area / norm;
                        } else if (bp.type != landuse::BuildupType::NONE && dry_days > 0.0) {
                            double c0 = bp.coeff[0], c1 = bp.coeff[1], c2 = bp.coeff[2];
                            switch (bp.type) {
                            case landuse::BuildupType::POWER:
                                mass = std::min(c1 * std::pow(dry_days, c2), c0);
                                break;
                            case landuse::BuildupType::EXPON:
                                mass = c0 * (1.0 - std::exp(-c1 * dry_days));
                                break;
                            case landuse::BuildupType::SATUR:
                                mass =
                                    (c2 + dry_days > 0.0) ? c0 * dry_days / (c2 + dry_days) : 0.0;
                                break;
                            default:
                                break;
                            }
                        } else {
                            continue;
                        }

                        auto bu = surface_quality_.bu_idx(i, lu, p);
                        surface_quality_.buildup[bu] = mass;
                        ctx_.mass_balance.qual_init_buildup[static_cast<std::size_t>(p)] +=
                            mass * norm;
                    }
                }
            }
        }
    }

    // MSX element state is INITIAL state, so it belongs here with the rest of
    // the initial quality — not on the first step. Every caller of
    // ensureMsxState was a stepping path (ArdEngine::execute, routeLegacyMsx,
    // reactElements, the LARD solver), so between initialize() and the first
    // step reactions.msx_node_conc was empty: [INITIAL_QUALITY] species rows
    // had parsed and were readable through swmm_init_quality_get, but had not
    // reached the element state the solvers and the C API read.
    //
    // Placement is load-bearing. initialize() applies USE HOTSTART before
    // init_modules() (see the ordering comment there), so a hotstart run has
    // already sized and seeded these arrays by now and ensureMsxState's
    // size check makes this a no-op — which is the contract HotStartManager
    // documents ("ensureMsxState skips its GLOBAL fill once sized"). Calling
    // it any earlier would seed from GLOBAL and let the hotstart overwrite,
    // calling it later leaves the gap this closes.
    if (ctx_.reactions.n_species() > 0)
        transport::ensureMsxState(ctx_);
    // BW-MSX: initial buildup of the reactions component's species —
    // [LOADINGS] row or the buildup function at DRY_DAYS (legacy
    // landuse_getInitBuildup), like the pollutant block above.
    if (!ctx_.options.ignore_quality)
        msxsurf::initState(ctx_);
    if (!ctx_.options.ignore_quality)
        msxlid::initialize(ctx_);
    if (!ctx_.options.ignore_quality)
        msxlid::initializeUnits(ctx_, lid_);
}

// ============================================================================
// initGeometry() — initialize node/link geometry: crown elevations, full vols
// ============================================================================

/**
 * @brief Initialize node/link geometry: crown elevations, full volumes.
 *
 * @details Computes node crown elevations from connecting link crowns and
 *          tracks node degree (connectivity count). Initializes node full
 *          volumes from full depth using the node volume function.
 */
void SWMMEngine::initGeometry() noexcept {
    // 12. Initialize node crown elevations (matching legacy dynwave_init)
    //     Crown elevation = highest connecting link crown
    for (int i = 0; i < ctx_.n_nodes(); ++i) {
        ctx_.nodes.crown_elev[static_cast<std::size_t>(i)] =
            ctx_.nodes.invert_elev[static_cast<std::size_t>(i)];
    }
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        int n1 = ctx_.links.node1[uj];
        int n2 = ctx_.links.node2[uj];
        auto un1 = static_cast<std::size_t>(n1);
        auto un2 = static_cast<std::size_t>(n2);
        // PARITY dynwave.c:143-152: crown elevations accumulate over ALL link
        // types — legacy adds Link.offset1/2 + Link.xsect.yFull for every
        // link, so a weir or orifice hanging off a junction raises its crown
        // (and thus its EXTRAN surcharge threshold), e.g. Bellinge G75F65Y.
        // Legacy link_readParams mirrors offset2 = offset1 for orifices,
        // weirs and outlets (link.c:368-391) and link_validate's WARNING-10
        // raise then lifts offset1 ALONE to the downstream invert; weir /
        // outlet crest heights (raised) live in the subtype tables here and
        // the resolver keeps the un-raised crest in links.offset2 for every
        // regulator. Pumps keep offset 0 and yFull 0 (link.c:334-335,
        // pump_validate), making their contribution the node invert — a
        // no-op under MAX. Using the raised crest at the downstream end
        // lifted extran1-dual-drainage's JCT-12 crown above its 0.6 ft
        // channel crown, so the node never surcharged where legacy did.
        double off1 = ctx_.links.offset1[uj];
        double off2 = ctx_.links.offset2[uj];
        switch (ctx_.links.type[uj]) {
        case LinkType::ORIFICE:
            break; // offset1 raised, offset2 as parsed
        case LinkType::WEIR: {
            const int wr = ctx_.link_subtypes.weir_row(j);
            off1 = (wr >= 0) ? ctx_.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)]
                             : 0.0;
            break;
        }
        case LinkType::OUTLET: {
            const int olr = ctx_.link_subtypes.outlet_row(j);
            off1 = (olr >= 0)
                       ? ctx_.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)]
                       : 0.0;
            break;
        }
        default:
            break; // CONDUIT: parsed offsets; PUMP: zeros
        }
        // legacy xsect.yFull of a DUMMY section (an outlet's, a DUMMY
        // conduit's — xsect_setParams(DUMMY) sets every dimension to TINY)
        // is 1e-6, not 0: a junction whose only link is an outlet gets a
        // crown 1e-6 above its invert and is EXTRAN-"surcharged" from the
        // first drop, with sumdqdh 0 — its depth freezes and its inflow is
        // lost (high-low-flow's 81009E, 5.8 % continuity error in legacy).
        // A pump's yFull is 0 (pump_validate).
        double yf = ctx_.links.xsect_y_full[uj];
        if (ctx_.links.type[uj] == LinkType::OUTLET ||
            (ctx_.links.type[uj] == LinkType::CONDUIT &&
             ctx_.links.xsect_shape[uj] == XsectShape::DUMMY))
            yf = constants::TINY;
        double z1 = ctx_.nodes.invert_elev[un1] + off1 + yf;
        double z2 = ctx_.nodes.invert_elev[un2] + off2 + yf;
        if (z1 > ctx_.nodes.crown_elev[un1])
            ctx_.nodes.crown_elev[un1] = z1;
        if (z2 > ctx_.nodes.crown_elev[un2])
            ctx_.nodes.crown_elev[un2] = z2;
    }

    // 12b. legacy Node.degree, in full (toposort_sortLinks + flowrout.c
    // validateGeneralLayout): the OUTFLOW-link count — each link at its
    // upstream node, the downstream one when the upstream node is an
    // outfall, a reversed conduit (direction < 0) taken from its other end —
    // negated under the dynamic wave for a node with no INFLOW links (the
    // downstream end being node2, or node1 when node1 is an outfall). Every
    // reader wants those semantics: `degree < 0` is the headwater whose
    // EXTRAN surcharge update uses corr = 0.6, `== 0` the terminal node of
    // node_getSystemOutflow / iface outlets / inflowHasChanged, `<= 0` the
    // stats skip. The former value (every link counted at both ends, plus
    // the conduits again, negated) read -4 for session79-squaremodel's
    // dead-end J-641 — two reversed conduits in, nothing out, legacy 0 —
    // and its surcharge step took corr 0.6 where legacy takes 1.0, so the
    // Picard loop converged after 2 iterations where legacy ran 15.
    {
        const int nn = ctx_.n_nodes();
        std::fill(ctx_.nodes.degree.begin(), ctx_.nodes.degree.end(), 0);
        std::vector<int> inflow_links(static_cast<std::size_t>(nn), 0);
        for (int j = 0; j < ctx_.n_links(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            const int n1 = ctx_.links.node1[uj];
            const int n2 = ctx_.links.node2[uj];
            if (n1 < 0 || n1 >= nn || n2 < 0 || n2 >= nn)
                continue;
            // outflow count (toposort.c:75-91)
            int n = (ctx_.links.direction[uj] < 0) ? n2 : n1;
            if (ctx_.nodes.type[static_cast<std::size_t>(n)] == NodeType::OUTFALL)
                n = (ctx_.links.direction[uj] < 0) ? n1 : n2;
            ctx_.nodes.degree[static_cast<std::size_t>(n)]++;
            // inflow count (flowrout.c validateGeneralLayout)
            int dn = n1;
            if (ctx_.nodes.type[static_cast<std::size_t>(dn)] != NodeType::OUTFALL)
                dn = n2;
            inflow_links[static_cast<std::size_t>(dn)]++;
        }
        if (ctx_.options.routing_model == RoutingModel::DYNWAVE ||
            ctx_.options.routing_model == RoutingModel::FV) {
            for (int i = 0; i < nn; ++i) {
                auto ui = static_cast<std::size_t>(i);
                if (inflow_links[ui] == 0)
                    ctx_.nodes.degree[ui] = -ctx_.nodes.degree[ui];
            }
        }
    }

    // 13. Initialize node full volumes
    for (int j = 0; j < ctx_.n_nodes(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        ctx_.nodes.full_volume[uj] = node::getVolume(
            ctx_.nodes, j, ctx_.nodes.full_depth[uj], &ctx_.tables,
            ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units)), &ctx_.node_subtypes);
    }
}

// ============================================================================
// initMassBalance() — initialize mass balance: record initial storage volumes
// ============================================================================

/**
 * @brief Initialize mass balance: record initial storage volumes.
 *
 * @details Resets mass balance state, then records initial routing storage
 *          (sum of node + link volumes) and initial runoff storage
 *          (ponded depth * area for all subcatchments).
 */
void SWMMEngine::resetStepMassBalance() noexcept {
    ctx_.mass_balance.step_flooding = 0.0;
    ctx_.mass_balance.step_outflow = 0.0;
    ctx_.mass_balance.step_dw_inflow = 0.0;
    ctx_.mass_balance.step_gw_inflow = 0.0;
    ctx_.mass_balance.step_rdii_inflow = 0.0;
    ctx_.mass_balance.step_ext_inflow = 0.0;
    ctx_.mass_balance.step_ext_withdrawal = 0.0;
    lid_release_ft3_ = 0.0;
}

// ============================================================================
// assembleGWCoupling — pre-compute GW surface water head from routing state
// ============================================================================

void SWMMEngine::assembleGWCoupling(double dt_runoff) noexcept {
    int ns = ctx_.n_subcatches();
    // Build per-subcatchment sw_head from each subcatch's GW receiving node.
    // Legacy: Hsw = Node[n].newDepth + Node[n].invertElev - GW->bottomElev
    for (int i = 0; i < ns; ++i) {
        auto ui = static_cast<std::size_t>(i);
        ctx_.subcatches.gw_sw_head[ui] = 0.0;
        ctx_.subcatches.gw_node_avail_flow[ui] = 0.0;

        int aq_idx = ctx_.subcatches.gw_aquifer[ui];
        if (aq_idx < 0)
            continue;
        int gw_node = ctx_.subcatches.gw_node[ui];
        if (gw_node < 0)
            gw_node = ctx_.subcatches.outlet_node[ui];
        if (gw_node >= 0 && gw_node < ctx_.n_nodes()) {
            auto un = static_cast<std::size_t>(gw_node);
            // The subcatchment's effective aquifer bottom in ft (the row's
            // Ebot when given, else the aquifer's), as resolved at init.
            double bottom_elev = groundwater_.state().bottom_elev[ui];
            // Gap #41: fixedDepth option — use a fixed SW head instead of live node depth.
            // gw_tw stores the fixedDepth parameter (tok[9] in [GROUNDWATER] section)
            // in the deck's length units, legacy's x[6] / UCF(LENGTH).
            double fixed_depth = ctx_.subcatches.gw_tw[ui] / ucf::UCF(ucf::LENGTH, ctx_.options);
            if (fixed_depth > 0.0) {
                // Hsw = fixedDepth + nodeInvertElev - bottomElev  (matching legacy gwater.c)
                ctx_.subcatches.gw_sw_head[ui] =
                    fixed_depth + ctx_.nodes.invert_elev[un] - bottom_elev;
            } else {
                ctx_.subcatches.gw_sw_head[ui] =
                    ctx_.nodes.depth[un] + ctx_.nodes.invert_elev[un] - bottom_elev;
            }

            // Available node flow for GW negative flow limit
            double area_ft2 = ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
            if (area_ft2 > 0.0 && dt_runoff > 0.0) {
                ctx_.subcatches.gw_node_avail_flow[ui] =
                    (ctx_.nodes.inflow[un] + ctx_.nodes.volume[un] / dt_runoff) / area_ft2;
            }
        }
    }
}

// ============================================================================
// assembleRunon — subcatch-to-subcatch + outfall runon into runon_inflow[]
// ============================================================================

void SWMMEngine::assembleRunon() noexcept {
    std::fill(ctx_.subcatches.runon_inflow.begin(), ctx_.subcatches.runon_inflow.end(), 0.0);
    std::fill(ctx_.subcatches.runon_rate.begin(), ctx_.subcatches.runon_rate.end(), 0.0);
    // The run-on POLLUTANT load is assembled here with its water, from the
    // same previous-substep values (legacy zeroes Subcatch.newQual at
    // setOldState and getRunon then accumulates into it, subcatch.c:488,553).
    std::fill(ctx_.subcatches.runon_qual_rate.begin(), ctx_.subcatches.runon_qual_rate.end(), 0.0);
    msxsurf::clearRunon(ctx_);
    // The age and temperature of that run-on are assembled here too, so
    // their accumulators start clean here (not in the transport step that
    // consumes them — the flow and its temperature must be booked, and
    // readable, together for the whole runoff step).
    {
        auto& ws = ctx_.water_age_state;
        std::fill(ws.subcatch_runon_age_vol_in.begin(), ws.subcatch_runon_age_vol_in.end(), 0.0);
        auto& hs = ctx_.heat_state;
        std::fill(hs.subcatch_runon_temp_vol_in.begin(), hs.subcatch_runon_temp_vol_in.end(), 0.0);
        std::fill(hs.subcatch_runon_temp_rate.begin(), hs.subcatch_runon_temp_rate.end(), 0.0);
    }
    const int nsc = ctx_.n_subcatches();
    const double land2ft2 = 1.0 / ucf::UCF(ucf::LANDAREA, ctx_.options);
    const auto& rsoa = runoff_.soa();

    // legacy subcatch_addRunonFlow: each contribution is divided by the
    // NON-LID area (the full area when there is none) and added to the
    // depth rate; the CFS twin feeds the ledgers, age and temperature.
    auto add_runon = [&](int k, double q) {
        auto uk = static_cast<std::size_t>(k);
        const double full_ft2 = ctx_.subcatches.area[uk] * land2ft2;
        if (full_ft2 <= 0.0)
            return;
        const double nonlid = rsoa.area[uk];
        ctx_.subcatches.runon_rate[uk] += (nonlid > 0.0) ? q / nonlid : q / full_ft2;
        ctx_.subcatches.runon_inflow[uk] += q;
    };

    // Gap #28: outfall runon FIRST (legacy runoff.c:247 runoff_getOutfallRunon
    // precedes subcatch_getRunon) — the routed volume over the PREVIOUS
    // runoff step's span (oldRunoffStep), held over while there is none yet.
    const double dt_prev = prev_runoff_step_sec_;
    if (dt_prev > 0.0) {
        for (int i = 0; i < nsc; ++i) {
            if (ownsSpatialSource(i))
                continue;
            auto ui = static_cast<std::size_t>(i);
            double vol = ctx_.subcatches.outfall_runon_vol[ui];
            if (vol > 0.0) {
                add_runon(i, vol / dt_prev);
                // The returned water's pollutant load joins the run-on load
                // and is booked as wet deposition (legacy
                // runoff_getOutfallRunon, runoff.c:510-518: w = wRouted *
                // LperFT3, newQual += w / tStep, DEPOSITION_LOAD += w * mcf).
                // Without it the subcatchment mixed the returned water at
                // zero concentration (benchmarks kembla's pump outfalls).
                const int np_r = ctx_.n_pollutants();
                auto& wq = ctx_.subcatches.outfall_runon_qual;
                if (np_r > 0 && ctx_.subcatches.area[ui] > 0.0) {
                    const auto mcf = pollutantSurfaceMcf(ctx_);
                    auto& wet = ctx_.mass_balance.qual_wet_deposition;
                    for (int p = 0; p < np_r; ++p) {
                        const auto up = static_cast<std::size_t>(p);
                        const auto k = ui * static_cast<std::size_t>(np_r) + up;
                        if (k >= wq.size() || k >= ctx_.subcatches.runon_qual_rate.size())
                            continue;
                        const double w = wq[k] * ucf::FT3_TO_L;
                        ctx_.subcatches.runon_qual_rate[k] += w / dt_prev;
                        if (up < wet.size() && up < mcf.size())
                            wet[up] += w * mcf[up];
                    }
                }
                const auto row = ui * static_cast<std::size_t>(np_r > 0 ? np_r : 0);
                for (int p = 0; p < np_r && row + static_cast<std::size_t>(p) < wq.size(); ++p)
                    wq[row + static_cast<std::size_t>(p)] = 0.0;
                auto& wo = ctx_.water_age_state.subcatch_outfall_age_vol;
                if (ctx_.options.water_age && ui < wo.size() &&
                    ui < ctx_.water_age_state.subcatch_runon_age_vol_in.size()) {
                    ctx_.water_age_state.subcatch_runon_age_vol_in[ui] += wo[ui] / dt_prev;
                    wo[ui] = 0.0;
                }
                // H5a: the temperature of that returning water. Goes through
                // addRunonTemperatureAt so the numerator and the rate move
                // together — see HeatData.hpp on why they are a pair.
                auto& ho = ctx_.heat_state.subcatch_outfall_temp_vol;
                if (ctx_.options.heat_transport && ui < ho.size()) {
                    transport::addRunonTemperatureAt(ctx_, i, vol / dt_prev, ho[ui] / vol);
                    ho[ui] = 0.0;
                }
                // Water re-entering the runoff system from an outfall is new
                // inflow to its mass balance (legacy runoff.c:520
                // RUNOFF_RUNON) — without this, LID or subarea uptake of the
                // routed volume reads as a continuity error (issue #131).
                ctx_.mass_balance.runoff_runon += vol;
                ctx_.subcatches.outfall_runon_vol[ui] = 0.0;
            }
        }
    }

    // Subcatch-to-subcatch: upstream runoff → downstream runon (CFS), in
    // subcatchment order (legacy subcatch_getRunon per j; a subcatchment
    // without area is skipped, runoff.c:252).
    for (int i = 0; i < nsc; ++i) {
        if (ownsSpatialSource(i))
            continue;
        auto ui = static_cast<std::size_t>(i);
        if (ctx_.subcatches.area[ui] == 0.0)
            continue;
        int out_sc = ctx_.subcatches.outlet_subcatch[ui];
        // `out_sc != i` is legacy's guard (subcatch.c:546-548,
        // `k >= 0 && k != subcatchIndex`) and its absence here was the whole
        // defect: a subcatchment routed to ITSELF fed its own runoff back into
        // its own run-on every step and recirculated. Measured against legacy
        // 5.x on the selfroute fixture: 2.328 acre-feet of surface runoff
        // booked against legacy's 0.417 — 5.6× — with −265 % continuity, while
        // direct, 2-deep, 3-deep and all-direct cascades all agreed to the
        // digit.
        //
        // A self-route is not a cascade. Legacy treats it as a subcatchment
        // that discharges to the system like any other; the outlet name is
        // simply a no-op. `421e95c2` already carries that reading in the
        // runoff ledger (`sheds_to_self`), and this is the site that makes the
        // ledger's number true rather than merely consistent.
        //
        // This guard covers the age and temperature run-on seams below too:
        // both live inside this branch, so a self-route was also feeding its
        // own age and its own heat back to itself.
        if (out_sc >= 0 && out_sc < nsc && out_sc != i) {
            add_runon(out_sc, ctx_.subcatches.runoff[ui]);
            // The donor's pollutant load rides with its water: legacy
            // subcatch.c:553, newQual[k] += oldRunoff * oldQual * LperFT3.
            // conc_old is the donor's previous-substep washoff concentration
            // in mg/L (rolled by save_state before this assembly, exactly
            // legacy's oldQual after setOldState), and runoff[ui] still
            // holds the previous substep's value here, legacy's oldRunoff —
            // so cfs * mg/L * L/ft3 accumulates mg/sec. Without this the
            // receiver mixed the donor's WATER at zero concentration:
            // washoff-runon's subcatchment 2 reported a flat EMC 10 against
            // legacy's ponded mix rising above it from the first period.
            {
                const int np_r = ctx_.n_pollutants();
                for (int p = 0; p < np_r; ++p) {
                    auto src = ui * static_cast<std::size_t>(np_r) + static_cast<std::size_t>(p);
                    auto dst = static_cast<std::size_t>(out_sc) * static_cast<std::size_t>(np_r) +
                               static_cast<std::size_t>(p);
                    if (src < ctx_.subcatches.conc_old.size() &&
                        dst < ctx_.subcatches.runon_qual_rate.size())
                        ctx_.subcatches.runon_qual_rate[dst] += ctx_.subcatches.runoff[ui] *
                                                                ctx_.subcatches.conc_old[src] *
                                                                ucf::FT3_TO_L;
                }
            }
            // Multispecies Phase 2: the reaction species ride the same water.
            msxsurf::addRunon(ctx_, i, out_sc, ctx_.subcatches.runoff[ui]);
            // A3: run-on carries the donor's runoff age. Without this the
            // FLOW path adds q_runon while the age path adds nothing, and a
            // two-subcatchment cascade — the plan's own A3 criterion —
            // delivers water with no upstream age attached.
            transport::addRunonAge(ctx_, i, out_sc, ctx_.subcatches.runoff[ui]);
            // H5a: the same seam for temperature.
            transport::addRunonTemperature(ctx_, i, out_sc, ctx_.subcatches.runoff[ui]);
        }
    }

    // Gap #25: LID drain runon — drain accumulated CFS into runon_inflow and reset.
    // Matches legacy lid_addDrainRunon(): LID drain flow reaching a subcatch is
    // treated as runon inflow to that subcatch for the next runoff step.
    for (int i = 0; i < nsc; ++i) {
        if (ownsSpatialSource(i))
            continue;
        auto ui = static_cast<std::size_t>(i);
        double q = ctx_.subcatches.lid_drain_runon_cfs[ui];
        // P2-D4: the drain run-on's quality, accumulated beside its water.
        {
            const int np_r = ctx_.n_pollutants();
            for (int p = 0; p < np_r; ++p) {
                const auto k = ui * static_cast<std::size_t>(np_r) + static_cast<std::size_t>(p);
                if (k < ctx_.subcatches.lid_drain_runon_qual.size() &&
                    k < ctx_.subcatches.runon_qual_rate.size()) {
                    ctx_.subcatches.runon_qual_rate[k] += ctx_.subcatches.lid_drain_runon_qual[k];
                    ctx_.subcatches.lid_drain_runon_qual[k] = 0.0;
                }
            }
            msxsurf::consumeLidDrainRunon(ctx_, i);
        }
        if (q > 0.0) {
            add_runon(i, q);
            ctx_.subcatches.lid_drain_runon_cfs[ui] = 0.0;
            auto& wsr = ctx_.water_age_state.subcatch_lid_drain_age_cfs;
            if (ctx_.options.water_age && ui < wsr.size() &&
                ui < ctx_.water_age_state.subcatch_runon_age_vol_in.size()) {
                ctx_.water_age_state.subcatch_runon_age_vol_in[ui] += wsr[ui];
                wsr[ui] = 0.0;
            }
            // H5b: the drain's temperature, booked with its flow.
            auto& hdr = ctx_.heat_state.subcatch_lid_drain_temp_cfs;
            if (ctx_.options.heat_transport && ui < hdr.size()) {
                transport::addRunonTemperatureAt(ctx_, i, q, hdr[ui] / q);
                hdr[ui] = 0.0;
            }
        }
    }
}

// ============================================================================
// assembleLateralInflows — sum decomposed inflow sources into lat_flow
// ============================================================================

// A capped lid's pond leaves its node before the step. Taken before the hydraulic state rolls,
// the step starts from the capped node, and the quality solvers, which mix the old volume, hold
// the node's concentrations in what is left: the removed mass is booked here at those
// concentrations, as a 1D -> 2D spill's would be.
void SWMMEngine::releaseCappedPonds(double dt_routing) {
    auto& nodes = ctx_.nodes;
    auto& mb = ctx_.mass_balance;
    const auto np = static_cast<std::size_t>(ctx_.n_pollutants());
    for (const int n : ctx_.coupled_lid_nodes) {
        const auto i = static_cast<std::size_t>(n);
        double& release = ctx_.coupled_lid_release[i];
        if (!(release > 0.0))
            continue;
        if (ctx_.options.routing_model == RoutingModel::FV)
            release = router_.debitFvNode(ctx_, n, release);
        else
            nodes.volume[i] -= release;
        if (!(release > 0.0))
            continue;
        lid_release_ft3_ += release;
        if (ctx_.options.ignore_quality)
            continue;
        for (std::size_t p = 0; p < np && p < mb.qual_routing_outflow.size(); ++p)
            if (i * np + p < nodes.conc.size())
                mb.qual_routing_outflow[p] += release * nodes.conc[i * np + p];
        transport::bookMsxSystemOutflow(ctx_, n, release / dt_routing, false, dt_routing);
    }
}

void SWMMEngine::assembleLateralInflows(double dt_routing) noexcept {
    // Sum all decomposed inflow source arrays into nodes.lat_flow[].
    // Each source process writes to its own buffer; this is the single
    // assembly point where they are combined for the routing solver.
    // Also computes step mass balance accumulators from component sums.
    double sum_dw = 0.0;
    double sum_gw = 0.0;
    double sum_rdii = 0.0;
    double sum_ext = 0.0;
    double sum_wd = 0.0; // withdrawals: negative external inflows (legacy: outflow)
    const bool spill_first = router_.fvNative();
    const int n_nodes = ctx_.n_nodes();
    [[maybe_unused]] const int threads = perObjectThreads(ctx_, n_nodes);
    perf::ProcessTimer t_nodes(perf::ProcessPhase::step_lat_nodes);

    // Pass 1, per node and independent (Track 1A, 2026-11-26): drain the 1D↔2D
    // coupling queues into this step's rates and start lat_flow from the external
    // and dry-weather inflows. Each node writes only its own rows, so the pass
    // runs in parallel when the node count warrants it; the step accumulators
    // follow in a serial pass in legacy's addition order, so the sums are the
    // same bits whatever the thread count.
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
    for (int j = 0; j < n_nodes; ++j) {
        auto uj = static_cast<std::size_t>(j);

        // Re-derive the 1D↔2D coupling RATE from the exchange VOLUME queued by
        // the 2D co-advance (coupling_queue, 1D ft³), drained at the uniform
        // rate queue / coupling_delivery_remaining. Delivering a VOLUME (not a
        // rate) keeps the exchange conservative under VARIABLE_STEP; draining it
        // over the remaining delivery span (the sync batch it was accumulated
        // over) removes the single-step pulse a volume/dt dump would produce — a
        // batch/routing-step-sized rate spike that floods small junctions
        // instantly and drives a drain/spill churn. The step where
        // remaining ≤ dt flushes the remainder exactly, so the node always
        // receives the full queued volume before the next batch's exchange
        // arrives (jitter leftovers carry over in the queue). When the 2D
        // co-advance spans a single routing step, remaining ≤ dt on the first
        // delivery step and this is byte-for-byte a one-step delivery.
        //
        // Under the native FV solver a queued SPILL (1D -> 2D, negative) is
        // the exception: the 2D has already moved that water, sized against
        // the pond the node held at the batch, so the router pays it out of
        // the pond at the start of the next step (Router::stepFv, spill
        // first) and it is delivered in that one step. Spread over the span,
        // the node's pipes and weirs spent the pond before the spill was paid.
        {
            double q_couple = 0.0;
            if (dt_routing > 0.0 && ctx_.nodes.coupling_queue[uj] != 0.0) {
                if (ctx_.coupling_delivery_remaining > dt_routing &&
                    !(spill_first && ctx_.nodes.coupling_queue[uj] < 0.0)) {
                    q_couple = ctx_.nodes.coupling_queue[uj] / ctx_.coupling_delivery_remaining;
                    ctx_.nodes.coupling_queue[uj] -= q_couple * dt_routing;
                } else {
                    q_couple = ctx_.nodes.coupling_queue[uj] / dt_routing;
                    ctx_.nodes.coupling_queue[uj] = 0.0;
                }
            }
            // Decoupled-timestep path (2026-07 plan): the per-step exchange
            // evaluator (computeCouplingExchangeStep) books each routing
            // step's exchange VOLUME into coupling_volume at the END of step
            // N; consume it here at the start of step N+1 by re-deriving the
            // rate against THIS step's dt — the node receives exactly the
            // booked volume regardless of how the timestep changes
            // (VARIABLE_STEP-conservative, the contract documented on
            // NodeData::coupling_volume). Composes with the queue drain above
            // (failure redelivery / live-path window totals).
            if (dt_routing > 0.0 && ctx_.nodes.coupling_volume[uj] != 0.0) {
                q_couple += ctx_.nodes.coupling_volume[uj] / dt_routing;
                ctx_.nodes.coupling_volume[uj] = 0.0;
            }
            ctx_.nodes.coupling_inflow[uj] = q_couple;

            // S3: the 2D→1D species mass queue drains by the SAME rule as the
            // volume queue above (uniform rate over the remaining span, flushed
            // when remaining ≤ dt), so the delivered mass/volume ratio is the
            // cell concentration the marcher booked. Written as a RATE for
            // QualitySolver::addCouplingLoads (sized [node*np+p]; empty when
            // the model carries no pollutants).
            auto drain_queue = [&](double& qm) -> double {
                double rate = 0.0;
                if (dt_routing > 0.0 && qm != 0.0) {
                    if (ctx_.coupling_delivery_remaining > dt_routing) {
                        rate = qm / ctx_.coupling_delivery_remaining;
                        qm -= rate * dt_routing;
                    } else {
                        rate = qm / dt_routing;
                        qm = 0.0;
                    }
                }
                return rate;
            };
            if (!ctx_.nodes.coupling_qual_queue.empty()) {
                const auto np = static_cast<std::size_t>(ctx_.n_pollutants());
                for (std::size_t p = 0; p < np; ++p) {
                    const std::size_t idx = uj * np + p;
                    ctx_.nodes.coupling_qual_inflow[idx] =
                        drain_queue(ctx_.nodes.coupling_qual_queue[idx]);
                }
            }
            // The gross water that carried the mass, and the gross spill (see
            // NodeData::coupling_drain_queue), same rule.
            if (uj < ctx_.nodes.coupling_drain_queue.size()) {
                ctx_.nodes.coupling_drain_inflow[uj] =
                    drain_queue(ctx_.nodes.coupling_drain_queue[uj]);
                ctx_.nodes.coupling_spill_outflow[uj] =
                    drain_queue(ctx_.nodes.coupling_spill_queue[uj]);
            }
            // S4: the age-volume and temperature-volume halves, same rule.
            if (uj < ctx_.nodes.coupling_age_vol_queue.size())
                ctx_.nodes.coupling_age_vol_inflow[uj] =
                    drain_queue(ctx_.nodes.coupling_age_vol_queue[uj]);
            if (uj < ctx_.nodes.coupling_temp_vol_queue.size())
                ctx_.nodes.coupling_temp_vol_inflow[uj] =
                    drain_queue(ctx_.nodes.coupling_temp_vol_queue[uj]);
        }

        // PARITY: accumulate in legacy routing_execute source ORDER
        // (routing.c:466-473): external → dry-weather → wet-weather (per
        // subcatchment, below) → groundwater (per subcatchment, below) →
        // RDII → iface. Engine-only extensions (user API lateral flow,
        // 2D coupling) are added last; both are 0.0 in legacy-comparable
        // runs. FP addition is not associative, so any other order drifts
        // the lateral inflow by 1 ULP at multi-source nodes.
        ctx_.nodes.lat_flow[uj] = ctx_.nodes.ext_inflow[uj] + ctx_.nodes.dwf_inflow[uj];
    }

    // Pass 2, serial and in node order: the step accumulators, each the same
    // chain of additions legacy forms.
    for (int j = 0; j < n_nodes; ++j) {
        auto uj = static_cast<std::size_t>(j);
        sum_dw += ctx_.nodes.dwf_inflow[uj];
        sum_gw += ctx_.nodes.gw_inflow[uj];
        sum_rdii += ctx_.nodes.rdii_inflow[uj];
        // legacy addExternalInflows (routing.c): the node's external flow
        // joins newLatFlow either way, but a NEGATIVE one (a withdrawal) is
        // booked as system OUTFLOW (massbal_addOutflowFlow(-q)), not as a
        // negative external inflow — the epanet-swmm-hazen-williams decks
        // draw 950 GPM out of a network fed back through a FIXED outfall,
        // and reported DIRECT_INFLOW 0.9 where legacy reports 950.9 and
        // OUTFALL_FLOWS 0.9 where legacy reports 950.9.
        // Interface file inflows count as external inflow for continuity
        // (legacy addIfaceInflows → massbal_addInflowFlow(EXTERNAL_INFLOW, q))
        {
            const double q_ext = ctx_.nodes.ext_inflow[uj];
            if (q_ext >= 0.0)
                sum_ext += q_ext;
            else
                sum_wd += -q_ext;
        }
        sum_ext += ctx_.nodes.iface_inflow[uj];

        // 2D → 1D coupling (positive coupling_inflow) folds into the
        // routing_external category for continuity reporting; the negative
        // side (1D → 2D spill) is accumulated separately in
        // updateRoutingMassBalance as routing_flooding. See review §11.
        if (ctx_.nodes.coupling_inflow[uj] > 0.0)
            sum_ext += ctx_.nodes.coupling_inflow[uj];
    }

    // One tick of the coupling delivery window per routing step (NOT per
    // node). Clamped at 0; stays 0 until the next 2D advance queues volumes.
    if (ctx_.coupling_delivery_remaining > 0.0)
        ctx_.coupling_delivery_remaining =
            std::max(0.0, ctx_.coupling_delivery_remaining - dt_routing);

    t_nodes.stop();
    perf::ProcessTimer t_scatter(perf::ProcessPhase::step_lat_scatter);
    // Wet-weather runoff: per subcatchment in index order, exactly like
    // legacy addWetWeatherInflows (routing.c:709-717).
    {
        const int n_sub = ctx_.n_subcatches();
        if (static_cast<int>(wet_q_interp_.size()) == n_sub) {
            for (int i = 0; i < n_sub; ++i) {
                auto ui = static_cast<std::size_t>(i);
                int out_node = ctx_.subcatches.outlet_node[ui];
                if (out_node >= 0 && out_node < n_nodes)
                    ctx_.nodes.lat_flow[static_cast<std::size_t>(out_node)] += wet_q_interp_[ui];
            }
        }
        // Groundwater: per subcatchment, matching legacy addGroundwaterInflows.
        if (static_cast<int>(gw_q_interp_.size()) == n_sub) {
            for (int i = 0; i < n_sub; ++i) {
                auto ui = static_cast<std::size_t>(i);
                int gwn = gw_q_node_[ui];
                if (gwn >= 0 && gwn < n_nodes)
                    ctx_.nodes.lat_flow[static_cast<std::size_t>(gwn)] += gw_q_interp_[ui];
            }
        }
    }

    // LID drains (legacy addLidDrainInflows, after groundwater): each unit's
    // interpolated q added on its own, in legacy's unit order. Then RDII,
    // then iface, then engine-only extensions — legacy source order.
    for (const auto& dq : lid_drain_q_units_)
        ctx_.nodes.lat_flow[static_cast<std::size_t>(dq.first)] += dq.second;
    t_scatter.stop();
    perf::ProcessTimer t_nodes2(perf::ProcessPhase::step_lat_nodes2);
    // Pass 3, per node and independent: the remaining sources join lat_flow.
    // Runtime-forced lateral inflow: persistent API value with any active
    // ForcingData forcing overlaid (see effectiveUserLatFlow). Counts as
    // external inflow for continuity, matching legacy addExternalInflows
    // (routing.c: apiExtInflow → massbal_addInflowFlow(EXTERNAL_INFLOW, q),
    // positive only). Without this the routed volume appears in total_out but
    // never in total_in and the continuity error grows unboundedly negative.
    // The cumulative routing_forcing_inflow diagnostic (a subset of
    // routing_external) is accumulated in updateRoutingMassBalance. Issue #113.
    // The forced inflow is kept per node for the serial accumulation below.
    lat_user_q_.resize(static_cast<std::size_t>(n_nodes));
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
    for (int j = 0; j < n_nodes; ++j) {
        auto uj = static_cast<std::size_t>(j);
        ctx_.nodes.lat_flow[uj] += ctx_.nodes.rdii_inflow[uj];
        ctx_.nodes.lat_flow[uj] += ctx_.nodes.iface_inflow[uj];
        const double q_user = effectiveUserLatFlow(ctx_, uj);
        lat_user_q_[uj] = q_user;
        ctx_.nodes.lat_flow[uj] += q_user + ctx_.nodes.coupling_inflow[uj];
#ifdef OPENSWMM_HAS_2D
        if (hasSourceDelivery())
            ctx_.nodes.lat_flow[uj] += sourceDeliveryRate(int(uj));
#endif
    }
    for (int j = 0; j < n_nodes; ++j)
        if (const double q_user = lat_user_q_[static_cast<std::size_t>(j)]; q_user > 0.0)
            sum_ext += q_user;

    ctx_.mass_balance.step_dw_inflow = sum_dw;
    ctx_.mass_balance.step_gw_inflow = sum_gw;
    ctx_.mass_balance.step_rdii_inflow = sum_rdii;
    ctx_.mass_balance.step_ext_inflow = sum_ext;
    ctx_.mass_balance.step_ext_withdrawal = sum_wd;

    // Street inlet capture / backflow: a transfer between the bypass and
    // capture nodes, applied after every other lateral source is summed and
    // before the router runs — legacy inlet_findCapturedFlows (routing.c:244,
    // "called after regular lateral flows to all nodes have been set but
    // before a flow routing step has been taken"). Not a mass-balance source:
    // both sides of the transfer stay inside the system.
    t_nodes2.stop();
    perf::ProcessTimer t_inlets(perf::ProcessPhase::step_lat_inlets);
    inlet_.computeAll(
        ctx_, dt_routing, [this](int j) { return router_.fvNodeKeepsOverflow(j); },
        [this](int j) { return router_.inletNodeStorageArea(j); });
}

// ============================================================================
// isBetweenEvents — check if routing should be skipped between event windows
// Matches legacy routing.c:isBetweenEvents()
// ============================================================================

bool SWMMEngine::isBetweenEvents(double current_date) const {
    if (ctx_.events.empty())
        return false;
    if (next_event_ >= static_cast<int>(ctx_.events.size()))
        return true;

    const auto& ev = ctx_.events[static_cast<size_t>(next_event_)];

    // Past current event → between events
    if (current_date > ev.end)
        return true;

    // Inside current event → not between
    if (current_date >= ev.start)
        return false;

    // Before current event → between events
    return true;
}

// ============================================================================
// isInSteadyState — check if routing can be skipped (steady conditions)
// Matches legacy routing.c:isInSteadyState() + inflowHasChanged()
// ============================================================================

bool SWMMEngine::isInSteadyState(int action_count) const {
#ifdef OPENSWMM_HAS_2D
    // Quiescent 1D inflows do not imply a steady surface or runtime sources.
    if (surface_router_.isActive())
        return false;
#endif
    if (!ctx_.options.skip_steady_state)
        return false;
    // legacy isInSteadyState (routing.c): never on the first step, never
    // after a control action, not when the PREVIOUS step's flow error
    // (massbal_getStepFlowError, its StepFlowTotals) exceeds SysFlowTol —
    // the cumulative routing_error() it used to test is a different
    // quantity — and not when an inflow has changed (inflowHasChanged).
    if (ctx_.old_elapsed_ms == 0.0 && ctx_.elapsed_ms == 0.0)
        return false;
    if (ctx_.current_time == 0.0)
        return false;
    if (action_count > 0)
        return false;
    if (std::fabs(ctx_.mass_balance.last_step_flow_error) > ctx_.options.sys_flow_tol)
        return false;

    // legacy inflowHasChanged: the lateral inflow at every node, and at an
    // outfall or a node with no outflow links the flow inflow as well —
    // oldFlowInflow, rolled only by routeFlow, against the inflow the last
    // routed step left. Without the second test a steady period began a
    // step early while the outfall's inflow was still changing
    // (routing-skip-steady).
    constexpr double TINY = 1e-6;
    for (int j = 0; j < ctx_.n_nodes(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        double qOld = ctx_.nodes.old_lat_flow[uj];
        double qNew = ctx_.nodes.lat_flow[uj];
        double diff;
        if (std::fabs(qOld) > TINY)
            diff = (qNew / qOld) - 1.0;
        else if (std::fabs(qNew) > TINY)
            diff = 1.0;
        else
            diff = 0.0;
        if (std::fabs(diff) > ctx_.options.lat_flow_tol)
            return false;
        if (ctx_.nodes.type[uj] == NodeType::OUTFALL || ctx_.nodes.degree[uj] == 0) {
            qOld = ctx_.nodes.old_inflow[uj];
            qNew = ctx_.nodes.inflow[uj];
            if (std::fabs(qOld) > TINY)
                diff = (qNew / qOld) - 1.0;
            else if (std::fabs(qNew) > TINY)
                diff = 1.0;
            else
                diff = 0.0;
            if (std::fabs(diff) > ctx_.options.lat_flow_tol)
                return false;
        }
    }
    return true;
}

double SWMMEngine::reportedNodeVolume(int i) const noexcept {
    auto ui = static_cast<std::size_t>(i);
    // Plus the surcharge water a SEMI_IMPLICIT junction holds beside its legacy volume.
    return reportedNodeVolume(i, ctx_.nodes.depth[ui], ctx_.nodes.volume[ui]) +
           ctx_.nodes.held_volume[ui];
}

double SWMMEngine::reportedNodeVolume(int i, double depth, double volume) const noexcept {
    auto ui = static_cast<std::size_t>(i);
    if (ctx_.nodes.storage_area[ui] > 0.0)
        return volume;
    if (ctx_.nodes.type[ui] == NodeType::STORAGE)
        return volume + lidnode::heldVolume(ctx_, i); // mobile + retained LID water
    // Kinematic wave / steady flow: legacy setNewNodeState carries a
    // junction's newVolume as the accumulated net inflow (oldVolume +
    // net*dt, kept above fullVolume when it ponds, capped at fullVolume
    // otherwise) and node_getResults reports that number as it is — the
    // depth is a separate quantity, raised from the conduit ends. The
    // depth relation below is the dynamic wave's convention. new-mikeurbancn
    // (KW, ALLOW_PONDING) reported 0 for junction 6032's 7 019 ft3 pond
    // because the raise caps the depth AT the rim.
    if (ctx_.options.routing_model == RoutingModel::KINWAVE ||
        ctx_.options.routing_model == RoutingModel::STEADY)
        return volume;
    // An FV junction at a structure holds real water (see the convention note
    // below); left out, its surface area x depth read as a continuity error,
    // 0.34 % on an 80 ft manhole behind a closed valve.
    if (router_.fvJunctionHoldsWater(i))
        return volume;
    // A pondable FV ALGEBRAIC junction: while it ponds the solver integrates it
    // as base + pond, where the base (MIN_SURFAREA x full depth) is the nominal
    // below-rim junction volume -- not water, because an algebraic junction's
    // water below the rim stands in its cells and is counted with the links.
    // Report the pond alone, and decide "ponding" from the volume, not the
    // depth: the published depth of many junctions is rebuilt from their wet
    // cells and need not exceed the rim while the solver ponds. Reporting the
    // base put every junction that ended a run at or above its rim into Final
    // Stored Volume twice: -5.5 % routing continuity on the coupled Bellinge
    // window (498 junctions, 1,378 of 1,384 m3), -13.8 % on the 1D model with
    // ponding allowed. The published node volume keeps the base: the node
    // flood-time statistic (volume > full volume) reads it. A junction not
    // ponding reports 0, the convention below.
    if (const double base = router_.fvPondBase(i); base > 0.0)
        return volume > base ? volume - base : 0.0;
    // A junction with no full depth (MaxDepth 0 and no link to set it from a crown) still ponds;
    // returning 0 for it here dropped its pond from Final Stored Volume (#239).
    const double fd = ctx_.nodes.full_depth[ui];

    // A street inlet's capture node rises above its rim without flooding (#32)
    // and the dynamic wave books the water above the rim in its volume
    // (DWSolver::commitNodeDepthState, legacy setNodeDepth).
    if (depth > fd && ui < ctx_.inlet_capture_node.size() && ctx_.inlet_capture_node[ui] != 0)
        return volume;

    // A junction an open channel joins holds the water above the channel's crown, and the dynamic
    // wave books it in its volume (DWSolver::commitNodeDepthState, legacy setNodeDepth, #272).
    if (router_.openCrownJunction(i))
        return volume;

    // A PONDING node holds real water above its rim, and both solvers write
    // that volume directly rather than deriving it from depth (DW
    // getFloodedDepth, FV applyNodeCapacity). Reporting the rim relation
    // instead dropped the entire pond out of Final Stored Volume, and the
    // ponded inflow then read as a continuity error — 27 % under FV and 83 %
    // under DW on a two-hour single-junction pond. Reporting the volume is also
    // what keeps the flooding term out of the mass balance for these nodes:
    // updateRoutingMassBalance books overflow as a loss only while the volume
    // is at or below full, which is exactly the ponded/not-ponded distinction.
    // A 2D-coupled node ponds whatever ALLOW_PONDING says (DynamicWave's
    // is_coupled exception), so its pond is reported the same way.
    const bool can_pond = ctx_.nodeMayPond(ui);
    if (can_pond && ctx_.nodes.ponded_area[ui] > 0.0 && depth > fd)
        return volume;

    // Legacy convention: a plain junction contributes ZERO to reported
    // storage, because rpt_full_volume is 0 for it. FV junctions away from
    // structures are algebraic INTERFACES that hold no water of their own — the
    // water at a junction's head stands in the incident cells, already counted
    // through link volumes — so FV shares the convention. (The earlier bucket model
    // DID hold MIN_SURFAREA·depth of real water per junction and reported it
    // here; keeping that relation after the buckets were removed re-counted
    // the cells' water and read as a continuity error proportional to
    // junction count — measured −0.005 % per junction on a 120-junction
    // chain, one MIN_SURFAREA·depth per node.)
    if (!(fd > 0.0))
        return 0.0;
    return ctx_.nodes.rpt_full_volume[ui] * (depth / fd);
}

void SWMMEngine::initMassBalance() noexcept {
    // 14. Mass balance: record initial storage (nodes + links, matching legacy)
    ctx_.mass_balance.reset();
    // A run starts with no previous routing step: its first half-step update
    // reads zero rates (legacy massbal_open), also on a reopened handle.
    routing_prev_rates_ = {};
    ctx_.outfall_exports.water_m3.assign(ctx_.n_nodes(), 0.0);
    ctx_.outfall_exports.reverse_m3.assign(ctx_.n_nodes(), 0.0);
    ctx_.outfall_exports.heat_j.assign(ctx_.n_nodes(), 0.0);
    ctx_.outfall_exports.pollutant_amounts.assign(
        static_cast<std::size_t>(ctx_.n_nodes()) * ctx_.n_pollutants(), 0.0);
    ctx_.negsrc.reset(); // D-NS1 (X6): clamp counters share the lifecycle
    for (int j = 0; j < ctx_.n_nodes(); ++j) {
        // Legacy-convention node volume (junctions => 0) so init storage matches
        // legacy; the internal volume-state is unchanged.
        ctx_.mass_balance.routing_init_storage += reportedNodeVolume(j);
    }
    for (int j = 0; j < ctx_.n_links(); ++j) {
        ctx_.mass_balance.routing_init_storage += ctx_.links.volume[static_cast<std::size_t>(j)];
    }

    // Initial stored pollutant mass, from the concentrations initQuality()
    // seeded out of [POLLUTANTS] Cinit. Legacy: massbal_open() sums
    // Node[j].newQual[p] * Node[j].newVolume + Link[j].newQual[p] * link volume
    // into QualTotals[p].initStorage — with the same legacy-convention node
    // volume as routing_init_storage above (a hot-started DW junction's
    // depth-derived volume is not in legacy's newVolume).
    {
        const int np = ctx_.n_pollutants();
        const bool steady = ctx_.options.routing_model == RoutingModel::STEADY;
        for (int p = 0; p < np; ++p) {
            const auto up = static_cast<std::size_t>(p);
            if (up >= ctx_.mass_balance.qual_routing_init.size())
                break;
            double m = 0.0;
            for (int j = 0; j < ctx_.n_nodes(); ++j) {
                const auto idx = static_cast<std::size_t>(j) * static_cast<std::size_t>(np) + up;
                if (idx < ctx_.nodes.conc.size())
                    m += ctx_.nodes.conc[idx] * reportedNodeVolume(j) +
                         lidnode::heldMass(ctx_, j, p);
            }
            // massbal_getStoredMass leaves the links out under Steady Flow routing.
            for (int j = 0; j < ctx_.n_links() && !steady; ++j) {
                const auto uj = static_cast<std::size_t>(j);
                const auto idx = uj * static_cast<std::size_t>(np) + up;
                if (idx < ctx_.links.conc.size())
                    m += ctx_.links.conc[idx] * ctx_.links.volume[uj];
            }
            ctx_.mass_balance.qual_routing_init[up] = m;
        }
    }

    // A classic FV restart can carry disconnected scalar inventory in V18.
    // It belongs to both opening storage and the current dry-storage ledger;
    // subsequent remobilization books only its delta.
    if (ctx_.state_accessors.get_fv_retained_pollutant_mass) {
        const auto held = ctx_.state_accessors.get_fv_retained_pollutant_mass();
        for (std::size_t p = 0; p < held.size() && p < ctx_.mass_balance.qual_routing_init.size();
             ++p) {
            ctx_.mass_balance.qual_routing_init[p] += held[p];
            ctx_.mass_balance.qual_routing_final_dry[p] = held[p];
        }
    }

    // Record initial runoff storage: ponded depth x subarea area in ft²,
    // as computeFinalStorage() and legacy subcatch_getStorage(). Only a hot
    // start begins with water ponded.
    for (int j = 0; j < ctx_.n_subcatches(); ++j) {
        if (ownsSpatialSource(j))
            continue;
        auto uj = static_cast<std::size_t>(j);
        ctx_.mass_balance.runoff_init_store +=
            ctx_.subcatches.ponded_depth[uj] * runoff_.soa().area[uj];
    }
    // Initial water in LID units (InitSat + wilting-point soil moisture) is
    // part of runoff storage, mirroring the final-storage accounting.
    ctx_.mass_balance.runoff_init_store += lid_.storedVolume();

    // F8 — the pack the deck starts with is water the model was GIVEN, and
    // the ledger had no row for it. Legacy massbal.c:124-129.
    ctx_.mass_balance.runoff_init_snow = snowCoverVolumeFt3(ctx_, snow_.state());

    // Record initial groundwater storage
    // Legacy: GwaterTotals.initStorage += gwater_getVolume(j) * Subcatch[j].area
    // gwater_getVolume = theta * upperDepth + porosity * lowerDepth
    {
        auto& gw = groundwater_.state();
        for (int i = 0; i < gw.n_subcatch; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (gw.total_depth[ui] <= 0.0)
                continue;
            double upper_d = gw.total_depth[ui] - gw.lower_depth[ui];
            double vol = gw.theta[ui] * upper_d + gw.porosity[ui] * gw.lower_depth[ui];
            double area = ctx_.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, ctx_.options);
            ctx_.mass_balance.gw_init_storage += vol * area;
        }
    }
}

#ifdef OPENSWMM_HAS_2D
// ============================================================================
// initSoftGridRuntimes() / stageSoftGridForcings() -- SP4 (SR-2d re-port):
// RUNOFF / INFLOWS targets of [SOFT_RAINFALL_GRID], deterministic /location
// ============================================================================
// Ported verbatim from the pre-port branch (a39471c0 / SR-2d) except for the
// surrounding OPENSWMM_HAS_2D guard (GridFileReader is compiled only with 2D
// on this line). The stage call sits in step() before applyForcings(), as there.

void SWMMEngine::initSoftGridRuntimes() noexcept {
    soft_grid_runtimes_.clear();

    auto nearest_index = [](const std::vector<double>& coords, double value) -> int {
        if (coords.empty()) return -1;
        int best = 0;
        for (int i = 1; i < static_cast<int>(coords.size()); ++i) {
            if (std::abs(value - coords[static_cast<std::size_t>(i)])
                < std::abs(value - coords[static_cast<std::size_t>(best)])) {
                best = i;
            }
        }
        return best;
    };

    auto subcatch_centroid = [this](int idx, double& x, double& y) -> bool {
        auto ui = static_cast<std::size_t>(idx);
        if (ui < ctx_.spatial.subcatch_polygon_x.size() &&
            ui < ctx_.spatial.subcatch_polygon_y.size() &&
            !ctx_.spatial.subcatch_polygon_x[ui].empty() &&
            ctx_.spatial.subcatch_polygon_x[ui].size() == ctx_.spatial.subcatch_polygon_y[ui].size()) {
            const auto& xs = ctx_.spatial.subcatch_polygon_x[ui];
            const auto& ys = ctx_.spatial.subcatch_polygon_y[ui];
            double sx = 0.0, sy = 0.0;
            for (std::size_t k = 0; k < xs.size(); ++k) {
                sx += xs[k];
                sy += ys[k];
            }
            x = sx / static_cast<double>(xs.size());
            y = sy / static_cast<double>(ys.size());
            return true;
        }
        if (ui < ctx_.spatial.subcatch_x.size() && ui < ctx_.spatial.subcatch_y.size()) {
            x = ctx_.spatial.subcatch_x[ui];
            y = ctx_.spatial.subcatch_y[ui];
            return true;
        }
        return false;
    };

    auto trim = [](std::string s) -> std::string {
        const auto first = s.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return {};
        const auto last = s.find_last_not_of(" \t\r\n");
        return s.substr(first, last - first + 1);
    };

    std::string inp_dir;
    if (!ctx_.inp_file_path.empty()) {
        inp_dir = std::filesystem::path(ctx_.inp_file_path).parent_path().string();
    }

    for (const auto& spec : uncertainty_config_.grid_sources) {
        if (!spec.force_location) continue;
        if (spec.target != uncertainty::GridTarget::RUNOFF &&
            spec.target != uncertainty::GridTarget::INFLOWS) continue;

        SoftGridRuntime runtime;
        runtime.target = spec.target;
        runtime.force_location = spec.force_location;
        runtime.file_path = spec.file_path;
        runtime.nodes_file = spec.nodes_file;
        runtime.mapping = spec.mapping;

        std::string resolved = spec.file_path;
        if (!resolved.empty() && resolved[0] != '/' && !inp_dir.empty()) {
            resolved = (std::filesystem::path(inp_dir) / resolved).string();
        }
        if (!runtime.reader.open(resolved) || !runtime.reader.has_location()) {
            continue;
        }

        const int nx = runtime.reader.nx();
        const auto& xs = runtime.reader.x_coords();
        const auto& ys = runtime.reader.y_coords();

        if (spec.target == uncertainty::GridTarget::RUNOFF) {
            // SR-4a: AREA_MEAN uses polygon∩pixel area weights (subcatchments);
            // build a per-target CSR. Falls back to CENTROID (with a warning)
            // for subcatchments lacking a usable polygon.
            const bool want_area_mean =
                (spec.mapping == uncertainty::GridMapping::AREA_MEAN);
            bool area_mean_used = false;
            bool warned_fallback = false;
            if (want_area_mean) {
                runtime.csr_off.push_back(0);
            }
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                double cx = 0.0, cy = 0.0;
                if (!subcatch_centroid(i, cx, cy)) continue;

                if (want_area_mean) {
                    const auto ui = static_cast<std::size_t>(i);
                    std::vector<uint32_t> wpx;
                    std::vector<float> ww;
                    if (ui < ctx_.spatial.subcatch_polygon_x.size() &&
                        ui < ctx_.spatial.subcatch_polygon_y.size()) {
                        uncertainty::polygonPixelWeights(ctx_.spatial.subcatch_polygon_x[ui],
                                              ctx_.spatial.subcatch_polygon_y[ui],
                                              xs, ys, wpx, ww);
                    }
                    if (!wpx.empty()) {
                        runtime.target_indices.push_back(i);
                        for (std::size_t k = 0; k < wpx.size(); ++k) {
                            runtime.csr_px.push_back(wpx[k]);
                            runtime.csr_w.push_back(ww[k]);
                        }
                        runtime.csr_off.push_back(static_cast<int>(runtime.csr_px.size()));
                        // Keep a representative pixel for any CENTROID-style use.
                        runtime.pixel_indices.push_back(wpx[0]);
                        area_mean_used = true;
                        continue;
                    }
                    // Fall back to CENTROID for this subcatchment.
                    if (!warned_fallback) {
                        ctx_.warnings.push_back(
                            "WARNING: AREA_MEAN grid mapping fell back to CENTROID for "
                            "one or more subcatchments without a usable [POLYGONS] outline.");
                        warned_fallback = true;
                    }
                }

                int ix = nearest_index(xs, cx);
                int iy = nearest_index(ys, cy);
                if (ix < 0 || iy < 0) continue;
                runtime.target_indices.push_back(i);
                const auto px = static_cast<uint32_t>(iy * nx + ix);
                runtime.pixel_indices.push_back(px);
                if (want_area_mean) {
                    // Single-pixel CSR row (weight 1) so the staging loop stays uniform.
                    runtime.csr_px.push_back(px);
                    runtime.csr_w.push_back(1.0f);
                    runtime.csr_off.push_back(static_cast<int>(runtime.csr_px.size()));
                }
            }
            // If AREA_MEAN was requested but nothing used real polygon weights,
            // drop the CSR so staging uses the plain CENTROID path.
            if (want_area_mean && !area_mean_used) {
                runtime.mapping = uncertainty::GridMapping::CENTROID;
                runtime.csr_off.clear();
                runtime.csr_px.clear();
                runtime.csr_w.clear();
            }
        } else if (spec.target == uncertainty::GridTarget::INFLOWS) {
            std::vector<int> node_indices;
            if (!spec.nodes_file.empty()) {
                std::string nodes_path = spec.nodes_file;
                if (!nodes_path.empty() && nodes_path[0] != '/' && !inp_dir.empty()) {
                    nodes_path = (std::filesystem::path(inp_dir) / nodes_path).string();
                }
                std::ifstream f(nodes_path);
                std::string line;
                while (std::getline(f, line)) {
                    line = trim(line);
                    if (line.empty() || line[0] == ';' || line[0] == '#') continue;
                    int idx = ctx_.node_names.find(line);
                    if (idx >= 0) node_indices.push_back(idx);
                }
            } else {
                for (int i = 0; i < ctx_.n_nodes(); ++i) node_indices.push_back(i);
            }

            for (int idx : node_indices) {
                auto ui = static_cast<std::size_t>(idx);
                if (ui >= ctx_.spatial.node_x.size() || ui >= ctx_.spatial.node_y.size()) continue;
                int ix = nearest_index(xs, ctx_.spatial.node_x[ui]);
                int iy = nearest_index(ys, ctx_.spatial.node_y[ui]);
                if (ix < 0 || iy < 0) continue;
                runtime.target_indices.push_back(idx);
                runtime.pixel_indices.push_back(static_cast<uint32_t>(iy * nx + ix));
            }
        }

        soft_grid_runtimes_.push_back(std::move(runtime));
    }
}

void SWMMEngine::stageSoftGridForcings() noexcept {
    for (auto& runtime : soft_grid_runtimes_) {
        if (!runtime.reader.has_current()) {
            if (!runtime.reader.advance()) continue;
        }
        while (runtime.reader.has_current() && runtime.reader.spread_next() != nullptr
               && runtime.reader.time_next() < ctx_.current_time) {
            if (!runtime.reader.advance()) break;
        }

        const float* loc = runtime.reader.location_now();
        if (!loc) continue;

        if (runtime.target == uncertainty::GridTarget::RUNOFF) {
            const bool use_csr =
                (runtime.mapping == uncertainty::GridMapping::AREA_MEAN)
                && !runtime.csr_off.empty();
            for (std::size_t k = 0; k < runtime.target_indices.size(); ++k) {
                const int idx = runtime.target_indices[k];
                const auto ui = static_cast<std::size_t>(idx);
                double value;
                if (use_csr) {
                    // Area-weighted mean over the polygon∩pixel intersections.
                    value = 0.0;
                    const int lo = runtime.csr_off[k];
                    const int hi = runtime.csr_off[k + 1];
                    for (int m = lo; m < hi; ++m)
                        value += static_cast<double>(runtime.csr_w[static_cast<std::size_t>(m)])
                                 * static_cast<double>(loc[runtime.csr_px[static_cast<std::size_t>(m)]]);
                } else {
                    value = static_cast<double>(loc[runtime.pixel_indices[k]]);
                }
                ctx_.forcing.subcatch_rainfall_mode[ui] = ForcingMode::OVERRIDE;
                ctx_.forcing.subcatch_rainfall_value[ui] = value;
                ctx_.forcing.subcatch_rainfall_persist[ui] = ForcingPersist::RESET;
            }
        } else if (runtime.target == uncertainty::GridTarget::INFLOWS) {
            for (std::size_t k = 0; k < runtime.target_indices.size(); ++k) {
                const int idx = runtime.target_indices[k];
                const auto ui = static_cast<std::size_t>(idx);
                const uint32_t px = runtime.pixel_indices[k];
                ctx_.forcing.node_lat_inflow_mode[ui] = ForcingMode::ADD;
                ctx_.forcing.node_lat_inflow_value[ui] = static_cast<double>(loc[px]);
                ctx_.forcing.node_lat_inflow_persist[ui] = ForcingPersist::RESET;
            }
        }
    }
}

// ============================================================================
// initSoftRain1D() -- per-active-node gage-level soft rainfall CSR (SP1)
// ============================================================================
//
// Re-home of SR-1b onto the H7 two-plane API. Differences from the pre-port
// version, all deliberate:
//   * Contributions are tagged by coefficient family: UNIFORM gages feed plane
//     B (2u-1 coefficient), NORMAL/LOGNORMAL gages feed plane A (probit
//     coefficient). The two planes are disjoint and sum to the single-plane
//     spread, so there is NO first-family fallback and NO mixed-family warning.
//   * COHERENCE CORR_LEN is parsed but not wired on this line (SP3). A gage
//     carrying it is run with comonotone (FULL) coherence and a one-time
//     warning says so, rather than silently dropping the option.
//
void SWMMEngine::initSoftRain1D(const std::vector<int>& active_map) noexcept {
    const auto n_active = active_map.size();
    // Per-node soft-rain sources for the additive channel (H19), one per
    // coefficient family; sized once here.
    rom1d_add_qa_.assign(n_active, 0.0);
    rom1d_add_qb_.assign(n_active, 0.0);
    rom1d_soft_off_.assign(n_active + 1, 0);
    rom1d_soft_gage_.clear();
    rom1d_soft_is_b_.clear();
    rom1d_soft_sub_.clear();
    soft_rain_1d_active_ = false;
    soft_rain_1d_has_a_ = false;
    soft_rain_1d_has_b_ = false;
    soft_rain_1d_family_a_ = uncertainty::DistType::NORMAL;
    rom1d_soft_corr_len_ = 0.0;
    rom1d_soft_field_built_ = false;
    rom1d_soft_reduced_ = false;
    rom1d_soft_field_.clear();
    rom1d_soft_basis_.clear();
    rom1d_soft_psi_.clear();
    rom1d_soft_a_.clear();

    const auto& sr = ctx_.soft_rain;
    if (sr.count() == 0) return;

    // Reverse map: full node index -> active index (-1 if not in the active set).
    std::vector<int> full_to_active(static_cast<std::size_t>(ctx_.nodes.count()), -1);
    for (std::size_t ai = 0; ai < n_active; ++ai) {
        const auto ui = static_cast<std::size_t>(active_map[ai]);
        if (ui < full_to_active.size())
            full_to_active[ui] = static_cast<int>(ai);
    }

    // Pass 1: count configured contributions per active node and accumulate
    // each node's total drained area (ALL subcatchments, configured or not).
    std::vector<int> counts(n_active, 0);
    const int n_sub = ctx_.subcatches.count();
    bool lognormal_seen = false;
    for (int s = 0; s < n_sub; ++s) {
        const int node = ctx_.subcatches.outlet_node[static_cast<std::size_t>(s)];
        if (node < 0 || node >= ctx_.nodes.count()) continue;
        const int ai = full_to_active[static_cast<std::size_t>(node)];
        if (ai < 0) continue;
        const int g = ctx_.subcatches.gage[static_cast<std::size_t>(s)];
        if (g < 0 || g >= sr.count()) continue;
        const auto ug = static_cast<std::size_t>(g);
        if (!sr.configured[ug]) continue;
        ++counts[static_cast<std::size_t>(ai)];
        if (sr.family[ug] == uncertainty::DistType::UNIFORM) soft_rain_1d_has_b_ = true;
        else {
            soft_rain_1d_has_a_ = true;
            if (sr.family[ug] == uncertainty::DistType::LOGNORMAL) lognormal_seen = true;
        }
        // SP3 (CL-1c v1 policy): one correlation length for the whole 1D field,
        // the max over contributing CORR_LEN gages.
        if (sr.coherence[ug] == uncertainty::GageCoherence::CORR_LEN &&
            sr.corr_len[ug] > rom1d_soft_corr_len_)
            rom1d_soft_corr_len_ = sr.corr_len[ug];
    }

    // CSR offsets.
    for (std::size_t ai = 0; ai < n_active; ++ai)
        rom1d_soft_off_[ai + 1] = rom1d_soft_off_[ai] + counts[ai];
    const auto nnz = static_cast<std::size_t>(rom1d_soft_off_[n_active]);
    if (nnz == 0) return;
    rom1d_soft_gage_.assign(nnz, -1);
    rom1d_soft_is_b_.assign(nnz, 0);
    rom1d_soft_sub_.assign(nnz, -1);

    // Pass 2: fill the CSR (counts reused as a running cursor).
    std::vector<int> cursor(rom1d_soft_off_.begin(),
                            rom1d_soft_off_.begin() + static_cast<std::ptrdiff_t>(n_active));
    for (int s = 0; s < n_sub; ++s) {
        const int node = ctx_.subcatches.outlet_node[static_cast<std::size_t>(s)];
        if (node < 0 || node >= ctx_.nodes.count()) continue;
        const int ai = full_to_active[static_cast<std::size_t>(node)];
        if (ai < 0) continue;
        const int g = ctx_.subcatches.gage[static_cast<std::size_t>(s)];
        if (g < 0 || g >= sr.count()) continue;
        const auto ug = static_cast<std::size_t>(g);
        if (!sr.configured[ug]) continue;
        const auto k = static_cast<std::size_t>(cursor[static_cast<std::size_t>(ai)]++);
        rom1d_soft_gage_[k] = g;
        rom1d_soft_sub_[k]  = s;
        rom1d_soft_is_b_[k] = (sr.family[ug] == uncertainty::DistType::UNIFORM) ? 1 : 0;
    }

    // NORMAL and LOGNORMAL share the same probit member coefficient (the
    // lognormal difference lives in the caller's spread scaling), so one
    // plane serves both. Name the plane after LOGNORMAL only when no NORMAL
    // gage exists -- purely a label, the coefficient is identical.
    soft_rain_1d_family_a_ = (lognormal_seen && !soft_rain_1d_has_a_)
        ? uncertainty::DistType::LOGNORMAL : uncertainty::DistType::NORMAL;

    // H7 scope guard, enforced at the earliest point the network-wide fact is
    // known: the correlated paths carry ONE coefficient family per source, so
    // CORR_LEN x mixed families is refused, not approximated. (Per-line parsing
    // cannot see this; init is the first place that can.)
    if (rom1d_soft_corr_len_ > 0.0 && soft_rain_1d_has_a_ && soft_rain_1d_has_b_) {
        ctx_.errors.push_back(
            "[SOFT_RAINGAGES]: COHERENCE CORR_LEN cannot be combined with mixed "
            "distribution families (UNIFORM together with NORMAL/LOGNORMAL) on one "
            "network: the correlated field carries one coefficient family per "
            "source. Use COHERENCE FULL for mixed families, or a single family with "
            "CORR_LEN. (CORR_LEN x MIXED is additive future work -- PR H7 scope guard.)");
        set_error(SWMM_ERR_PARSE, ctx_.errors.back().c_str());
        soft_rain_1d_active_ = false;
        return;
    }
    soft_rain_1d_active_ = true;
}

// ============================================================================
// buildRom1DSoftField() -- SP3: SPDE reduced spatial basis for CORR_LEN (1D)
// ============================================================================
//
// Re-home of the pre-port CL-2c builder. Called once, lazily, from the first
// soft-forcing step (it needs the ROM's coefficient column, softCoefficients()).
// Marks itself attempted up front so a fallback never retries per step.
//
void SWMMEngine::buildRom1DSoftField() noexcept {
    rom1d_soft_field_built_ = true;
    rom1d_soft_field_.clear();
    rom1d_soft_basis_.clear();
    rom1d_soft_psi_.clear();
    rom1d_soft_a_.clear();
    rom1d_soft_reduced_ = false;

    if (!rom1d_ || !soft_rain_1d_active_ || rom1d_soft_corr_len_ <= 0.0) return;
    const int n_active = static_cast<int>(rom1d_active_map_.size());
    const int M = rom1d_->n_ensemble;
    if (n_active <= 0 || M < 2) return;

    // Mixed families were refused at init, so exactly one family is live.
    const uncertainty::DistType fam = soft_rain_1d_has_b_
        ? uncertainty::DistType::UNIFORM : soft_rain_1d_family_a_;

    // The family's per-member coefficients c_i (mode 0 of the spatial basis).
    const std::vector<double> coeff = rom1d_->softCoefficients(fam);
    if (static_cast<int>(coeff.size()) != M) return;

    // Node [COORDINATES] give the geometry the correlation length acts over.
    // The SPDE basis is analytic (cosine eigenpairs) and 2D-independent.
    // NOTE: PostParseResolver zero-fills spatial.node_x/y to n_nodes whether or
    // not [COORDINATES] was present, so "no coordinates" cannot be detected by
    // emptiness on this line; detect it as a degenerate (zero-extent) point set.
    std::vector<double> nx(static_cast<std::size_t>(n_active));
    std::vector<double> ny(static_cast<std::size_t>(n_active));
    double xmin = 0.0, xmax = 0.0, ymin = 0.0, ymax = 0.0;
    for (int ai = 0; ai < n_active; ++ai) {
        const auto uai = static_cast<std::size_t>(ai);
        const auto ui  = static_cast<std::size_t>(rom1d_active_map_[uai]);
        nx[uai] = (ui < ctx_.spatial.node_x.size()) ? ctx_.spatial.node_x[ui] : 0.0;
        ny[uai] = (ui < ctx_.spatial.node_y.size()) ? ctx_.spatial.node_y[ui] : 0.0;
        if (ai == 0) { xmin = xmax = nx[0]; ymin = ymax = ny[0]; }
        xmin = std::min(xmin, nx[uai]); xmax = std::max(xmax, nx[uai]);
        ymin = std::min(ymin, ny[uai]); ymax = std::max(ymax, ny[uai]);
    }
    if (!(xmax > xmin) && !(ymax > ymin)) {
        if (!rom1d_soft_corr_warned_) {
            ctx_.warnings.push_back(
                "WARNING: COHERENCE CORR_LEN for soft raingages requires node "
                "[COORDINATES]; none found (all active nodes coincide) -- falling "
                "back to comonotone (FULL).");
            rom1d_soft_corr_warned_ = true;
        }
        return;
    }

    try {
        rom1d_soft_basis_.build(nx.data(), ny.data(), n_active, rom1d_soft_corr_len_);
        rom1d_soft_basis_.sampleCoefficients(coeff, fam, UINT64_C(0x1d50f7c0de5eed01),
                                             rom1d_soft_a_);
        const int Ks = rom1d_soft_basis_.n_modes();
        if (Ks < M) {
            // CL-2c reduced projection: fold g(t) into the mode fields (the
            // "seam", SPDE_SPATIAL_BASIS.md s4) and let the ROM assemble
            // R_ij = sum_m a_im (P^T (spread . psi_m))_j per step.
            rom1d_soft_basis_.normalizedModes(rom1d_soft_a_, M, rom1d_soft_psi_);
            rom1d_soft_reduced_ = true;
        } else {
            // K_s >= M: a materialized field is cheaper than the reduced path.
            rom1d_soft_basis_.materializeField(rom1d_soft_a_, M, rom1d_soft_field_.values);
            rom1d_soft_field_.n_members = M;
            rom1d_soft_field_.n_cells   = n_active;
            rom1d_soft_reduced_ = false;
        }
    } catch (const std::exception& e) {
        // Invalid geometry etc. -> comonotone fallback, said once.
        rom1d_soft_field_.clear(); rom1d_soft_psi_.clear(); rom1d_soft_a_.clear();
        rom1d_soft_reduced_ = false;
        if (!rom1d_soft_corr_warned_) {
            ctx_.warnings.push_back(std::string(
                "WARNING: COHERENCE CORR_LEN spatial basis could not be built (")
                + e.what() + "); falling back to comonotone (FULL).");
            rom1d_soft_corr_warned_ = true;
        }
    }
}

// ============================================================================
// buildROM1D() — build + seed the 1D spectral ROM
// ============================================================================

void SWMMEngine::buildROM1D() noexcept {
    const int n_full = ctx_.n_nodes();
    if (n_full < 4) return;

    // Collect conduit node pairs
    std::vector<int> n1_vec, n2_vec;
    rom1d_conduit_link_.clear();
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx_.links.type[uj] != LinkType::CONDUIT) continue;
        n1_vec.push_back(ctx_.links.node1[uj]);
        n2_vec.push_back(ctx_.links.node2[uj]);
        rom1d_conduit_link_.push_back(j);   // PR H14: ci -> link index
    }
    if (n1_vec.empty()) return;
    // PR H17: structures are edges too. A pump, orifice, weir or outlet
    // carries flow between two nodes exactly as a conduit does, and the
    // solver's H has its dQ/dH on the same two rows. Leaving them out cut
    // the graph at every structure, so a deviation upstream of a pump never
    // reached the force main it feeds. Same order as the snapshot's
    // structure list (link order).
    for (int j = 0; j < ctx_.n_links(); ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx_.links.type[uj] == LinkType::CONDUIT) continue;
        n1_vec.push_back(ctx_.links.node1[uj]);
        n2_vec.push_back(ctx_.links.node2[uj]);
        rom1d_conduit_link_.push_back(j);
    }

    // Build outfall flag array
    std::vector<int> is_outfall(static_cast<std::size_t>(n_full), 0);
    for (int i = 0; i < n_full; ++i) {
        auto ui = static_cast<std::size_t>(i);
        if (ctx_.nodes.type[ui] == NodeType::OUTFALL)
            is_outfall[ui] = 1;
    }

    // The 1D ROM holds no eigenbasis (L-9): only the active-node maps are
    // needed. Outfalls are not solved; every other node is an active unknown.
    const int n_conduits = static_cast<int>(n1_vec.size());
    const std::vector<double> weights(static_cast<std::size_t>(n_conduits), 1.0);
    std::vector<int> active_map, full_to_active;
    (void)uncertainty::NetworkLaplacian1D::buildWeighted(
        n_full, n_conduits,
        n1_vec.data(), n2_vec.data(), is_outfall.data(), weights.data(),
        active_map, full_to_active);

    const int n_active = static_cast<int>(active_map.size());
    if (n_active < 4) return;  // fewer than 4 solved nodes: no ROM

    rom1d_ = std::make_unique<uncertainty::SpectralROM1D>();
    rom1d_->n_nodes        = n_active;
    rom1d_->full_to_active = std::move(full_to_active);
    rom1d_->n_full_nodes   = n_full;

    // Inherit ensemble size / Manning's perturbation from the active 2D ROM
    // when it's on, so a coupled 1D+2D uncertainty run shares one perturbation
    // budget by default; otherwise no Manning uncertainty unless an explicit
    // [UNCERTAINTY] 1D MANNINGS_N spec overrides it below. The SpectralROM1D
    // struct default (0.20) is meant for standalone unit tests — in the
    // engine it must not silently inject roughness spread into e.g. a
    // 1D-only run with no uncertainty configured at all.
    if (surface_router_.options().enable_rom) {
        rom1d_->n_ensemble    = std::max(2, surface_router_.options().rom_members);
        rom1d_->mannings_pert = surface_router_.options().rom_mannings_pert;
    } else {
        rom1d_->mannings_pert = 0.0;
    }
    rom1d_->runoff_pert = 0.0;

    // Override with explicit 1D uncertainty specs from [UNCERTAINTY] — these
    // take precedence over whatever the 2D ROM inheritance above set.
    for (const auto& s : uncertainty_config_.sources) {
        if (s.layer != uncertainty::LayerTarget::ONE_D || !s.is_active()) continue;
        if (s.name == "MANNINGS_N") rom1d_->mannings_pert = s.perturbation;
        if (s.name == "RAINFALL")   rom1d_->runoff_pert   = s.perturbation;
    }

    rom1d_->initialize();

    // Store active map + per-step buffers for head extraction in stepRouting
    rom1d_active_map_ = active_map;
    rom1d_h_buf_.assign(static_cast<std::size_t>(n_active), 0.0);
    rom1d_invert_buf_.assign(static_cast<std::size_t>(n_active), 0.0);
    for (int ai = 0; ai < n_active; ++ai) {
        auto ui = static_cast<std::size_t>(active_map[static_cast<std::size_t>(ai)]);
        rom1d_invert_buf_[static_cast<std::size_t>(ai)] = ctx_.nodes.invert_elev[ui];
    }

    // SP1: gage-level soft rainfall. Build a per-active-node CSR of the
    // subcatchments draining to that node whose gage carries a soft-rain
    // spread; each step their runoff x relative spread is the node's extra
    // inflow per unit member coefficient (H19).
    initSoftRain1D(active_map);

    // PR H19: the full-order additive channel carries every additive deviation.
    rom1d_vec_cols_.clear();
    rom1d_fmult_cols_.clear();
    rom1d_add_np_ = 0;
    rom1d_add_state_.clear();
    rom1d_add_kappa_.clear();
    rom1d_add_split_.reset();

    // Generic registered-parameter path (PARAMETER_REGISTRY.md §6). MANNINGS_N/
    // RAINFALL are the built-in path handled above; every other active 1D spec
    // (e.g. an INFLOW FORCING_VECTOR source) gets a registry-generated column.
    // FORCING_VECTOR columns stay with the engine: the full-order additive
    // channel carries them with the node lateral inflow as source, so an INFLOW
    // member with theta = 1.3 receives 30 % more lateral inflow (H19).
    {
        uncertainty::UncertaintyEnsemble reg;
        reg.n_members = rom1d_->n_ensemble;
        reg.registerDefaults();  // occupy legacy seed offsets 0..3
        bool any_extra = false;
        for (const auto& s : uncertainty_config_.specs_for(uncertainty::LayerTarget::ONE_D)) {
            if (s.name == "MANNINGS_N" || s.name == "RAINFALL") continue;
            reg.registerParam(s.name, s.layer, s.entry, s.dist, s.perturbation);
            any_extra = true;
        }
        if (any_extra) {
            reg.generate();
            for (const auto& s : uncertainty_config_.specs_for(uncertainty::LayerTarget::ONE_D)) {
                if (s.name == "MANNINGS_N" || s.name == "RAINFALL") continue;
                const auto* col = reg.column(s.name, uncertainty::LayerTarget::ONE_D);
                if (!col) continue;
                // H19: additive entries stay with the engine's full-order
                // channel; only RATE_MULT / COUPLING_MULT reach the ROM.
                if (s.entry == uncertainty::ParamEntry::FORCING_VECTOR) {
                    rom1d_vec_cols_.push_back(*col);
                    continue;
                }
                if (s.entry == uncertainty::ParamEntry::FORCING_MULT) {
                    rom1d_fmult_cols_.push_back(*col);
                    continue;
                }
                rom1d_->addRegisteredParam(s.entry, *col);
            }
        }
    }

    // Seed: zero all deviations, prime h_det_last_ from current node heads
    std::vector<double> h0(static_cast<std::size_t>(n_active));
    for (int ai = 0; ai < n_active; ++ai) {
        auto ui = static_cast<std::size_t>(active_map[static_cast<std::size_t>(ai)]);
        h0[static_cast<std::size_t>(ai)] = ctx_.nodes.head[ui];
    }
    rom1d_->seed(h0.data());

    rom1d_man_.reset();
    rom1d_man_psi_.clear();
    rom1d_add_split_.reset();
    // FLOW_ROUTING FV: roughness and rain bands are calibrated on the FV
    // chains (H18/H19), but front-arrival timing is ~8x wide and pumped
    // networks are a ranking (FV publishes no pump/orifice dQ/dH). Say so.
    if (ctx_.options.routing_model == RoutingModel::FV) {
        push_report_warning(
            "WARNING: under FLOW_ROUTING FV the 1D uncertainty bands are calibrated "
            "for free-surface and surcharged flow and for soft rain, but not while a "
            "filling front arrives (about 8x wide) nor across pumps and orifices "
            "(a ranking only) (docs/uncertainty/USER_GUIDE.md, limitation 10a).", 0);
    }

    // D10 (L-9) and swmm6_rel ab848c45: with SURCHARGE_METHOD EXTRAN a surcharged
    // junction carries no storage (under EXPLICIT by design, under SEMI_IMPLICIT its
    // capacitance fades to zero), so the Manning plane cannot follow a member's jump
    // when the pipe seals: surcharged-junction bands are a ranking only, in either
    // continuity mode. One warning per run.
    if (ctx_.options.surcharge_method == 0) {
        push_report_warning(
            "WARNING: the 1D uncertainty bands of surcharged junctions are a ranking only "
            "(a surcharged EXTRAN junction carries no storage, so the band cannot follow a "
            "member's jump when the pipe seals); free-surface bands are not affected "
            "(docs/uncertainty/USER_GUIDE.md).", 0);
    }

    // Forward to the 2D module so per-member coupling heads can be read at
    // shared nodes (SpectralROM::applyCouplingFlux -> reconstructHead). A
    // no-op when the 2D module is inactive.
    surface_router_.setROM1D(rom1d_.get());

    // Open CSV for quantile output at report intervals (path = rpt with .uncertainty.csv)
    if (!rpt_path_.empty()) {
        std::string csv_path = rpt_path_;
        const std::string rpt_ext = ".rpt";
        if (csv_path.size() >= rpt_ext.size() &&
            csv_path.compare(csv_path.size() - rpt_ext.size(), rpt_ext.size(), rpt_ext) == 0) {
            csv_path.replace(csv_path.size() - rpt_ext.size(), rpt_ext.size(), ".uncertainty.csv");
        } else {
            csv_path += ".uncertainty.csv";
        }
        rom1d_csv_.open(csv_path);
        if (rom1d_csv_.is_open()) {
            rom1d_csv_ << "time_s,node_name,q05,q50,q95,flag\n";
        }

        // PR H3: <rpt>.rom_diag.csv — Fr-based band-trust diagnostic. Deliberately
        // a SEPARATE sidecar from .uncertainty.csv (schema is scalar-per-timestep,
        // not per-node; widening the node-indexed file would break its schema and
        // downstream scripts, same reasoning as the PR 13a WQ-uncertainty decision).
        std::string diag_csv_path = rpt_path_;
        if (diag_csv_path.size() >= rpt_ext.size() &&
            diag_csv_path.compare(diag_csv_path.size() - rpt_ext.size(), rpt_ext.size(), rpt_ext) == 0) {
            diag_csv_path.replace(diag_csv_path.size() - rpt_ext.size(), rpt_ext.size(), ".rom_diag.csv");
        } else {
            diag_csv_path += ".rom_diag.csv";
        }
        rom_diag_csv_.open(diag_csv_path);
        if (rom_diag_csv_.is_open()) {
            rom_diag_csv_ << "time_s,fr_trust,surcharge_frac,basis_age_s,"
                             "basis_rebuilds,cold_restarts,cache_hits\n";
        }

        // PR H10: companion threshold-crossing file. Deliberately its own file
        // rather than extra columns on .uncertainty.csv — that schema is
        // scalar-per-(node,time) and adding threshold metadata would break it
        // and every downstream script (same reasoning as the PR 13a decision).
        std::string thr_path = rpt_path_;
        if (thr_path.size() >= rpt_ext.size() &&
            thr_path.compare(thr_path.size() - rpt_ext.size(), rpt_ext.size(), rpt_ext) == 0) {
            thr_path.replace(thr_path.size() - rpt_ext.size(), rpt_ext.size(), ".rom_threshold.csv");
        } else {
            thr_path += ".rom_threshold.csv";
        }
        rom_threshold_csv_.open(thr_path);
        if (rom_threshold_csv_.is_open()) {
            rom_threshold_csv_ << "time_s,node_name,threshold_kind,threshold_value,"
                                  "p_exceed,p_ctrl,modality_flag,rim_value,p_rim\n";
        }
    }

    // NOTE: thresholds are NOT resolved here. buildROM1D() runs inside
    // initHydraulics(), which init_modules() calls BEFORE initGeometry() —
    // and initGeometry() is what populates nodes.crown_elev. Resolving here
    // would see crown_elev == 0 on every node, silently fall through to the
    // MaxDepth branch, and lose the crown/surcharge threshold that the spec
    // ranks first — while still producing a perfectly well-formed CSV.
    // buildRom1dThresholds() is therefore called from init_modules() after
    // initGeometry(); see there.
}

// ============================================================================
// buildRom1dThresholds() — PR H10 per-node threshold + control setpoint
// ============================================================================

void SWMMEngine::buildRom1dThresholds() noexcept {
    const int n_active = static_cast<int>(rom1d_active_map_.size());
    rom1d_thresholds_.assign(static_cast<std::size_t>(n_active), Rom1dThreshold{});
    if (n_active == 0) return;

    // Exceedance threshold, in priority order:
    //   1. conduit crown at the node  → surcharge onset
    //   2. node MaxDepth              → flooding
    //   3. neither resolvable         → node skipped (no row emitted)
    // Stored as an ABSOLUTE head so the per-boundary comparison against the
    // reconstructed member values (also absolute heads) needs no arithmetic.
    for (int ai = 0; ai < n_active; ++ai) {
        const auto ui = static_cast<std::size_t>(
            rom1d_active_map_[static_cast<std::size_t>(ai)]);
        auto& th = rom1d_thresholds_[static_cast<std::size_t>(ai)];

        const double invert = ctx_.nodes.invert_elev[ui];
        const double crown  = ctx_.nodes.crown_elev[ui];
        const double full   = ctx_.nodes.full_depth[ui];

        // The flooding level is reported alongside whichever threshold ranks
        // first, so a node with a crown still says how likely it is to
        // overflow (rim_value / p_rim columns).
        if (full > 0.0) {
            th.has_rim = true;
            th.rim_head = invert + full;
        }

        if (crown > invert) {
            th.kind = uncertainty::ThresholdKind::CROWN;
            th.head = crown;                 // crown_elev IS an absolute head
        } else if (full > 0.0) {
            th.kind = uncertainty::ThresholdKind::MAX_DEPTH;
            th.head = invert + full;
        } else {
            th.kind = uncertainty::ThresholdKind::NONE;
        }
    }

    // Control setpoints. REPORTING ONLY — this does not evaluate, re-time or
    // otherwise touch control actions (that is H2's forward note, §7.1); it
    // reports how close the ensemble is to disagreeing about a rule.
    //
    // UNITS: rule thresholds are compared by ControlEngine in DISPLAY units
    // (it converts internal state via `* ucf_len` before comparing — see
    // Controls.cpp::getVariableValue). The reconstructed member values here
    // are INTERNAL, so setpoints are divided back by the same factor. Getting
    // this backwards would silently mis-scale every p_ctrl in non-US models.
    const int fu = static_cast<int>(ctx_.options.flow_units);
    const int us = ucf::getUnitSystem(fu);
    const double ucf_len = ucf::Ucf[3][us];      // internal → display
    if (!(ucf_len > 0.0)) return;

    // full node index → active index, for premise lookup.
    std::vector<int> full_to_active(static_cast<std::size_t>(ctx_.n_nodes()), -1);
    for (int ai = 0; ai < n_active; ++ai)
        full_to_active[static_cast<std::size_t>(
            rom1d_active_map_[static_cast<std::size_t>(ai)])] = ai;

    for (const auto& rule : controls_.rules()) {
        for (const auto& p : rule.premises) {
            if (p.rhs_is_variable) continue;          // sensor-vs-sensor: no fixed setpoint
            if (p.lhs_idx < 0 || p.lhs_idx >= ctx_.n_nodes()) continue;
            const bool is_depth = (p.lhs_var == controls::ConditionVar::NODE_DEPTH);
            const bool is_head  = (p.lhs_var == controls::ConditionVar::NODE_HEAD);
            if (!is_depth && !is_head) continue;

            const int ai = full_to_active[static_cast<std::size_t>(p.lhs_idx)];
            if (ai < 0) continue;                     // outfall / not in the ROM
            auto& th = rom1d_thresholds_[static_cast<std::size_t>(ai)];
            if (th.has_ctrl) continue;                // keep the FIRST setpoint

            const auto uli = static_cast<std::size_t>(p.lhs_idx);
            const double setpoint_internal = p.rhs_value / ucf_len;
            th.ctrl_head = is_depth
                         ? ctx_.nodes.invert_elev[uli] + setpoint_internal
                         : setpoint_internal;
            th.has_ctrl  = true;
        }
    }
}

// ============================================================================
// computeRom1dFlowSource() — PR H17 steady linearized Manning response
// ============================================================================
//
// Manning flow scales as 1/n. Raise every roughness by d(ln n) = eps and each
// conduit loses eps*|Q| of capacity; in the new steady state the heads have
// shifted by eps*phi so that every node balances again. Linearizing
//   |Q| = K(y_up) * sqrt(|dh| / L) / n          (conveyance at the upstream
//                                                 end, as the kinematic wave)
// gives dQ = Ju*dh_up + Jd*dh_dn - eps*|Q| with
//   Ju = |Q| * (1/(2|dh|) + K'(y_up)/K(y_up)),   Jd = -|Q| / (2|dh|).
// Node continuity on the perturbation (outflow minus inflow = 0) is a sparse
// linear system A*phi = s with s = conduit outflow minus conduit inflow.
// Structures add their |dQ/dH| as a plain conductance and no source (they do
// not depend on n). Outfalls are not unknowns (deviation 0).
//
// The two textbook limits come out with no constant put in: a free-surface
// reach (|dh| large, K ~ y^(5/3)) gives phi = 0.6*y; a full pipe (K' = 0)
// gives phi_up - phi_dn = 2*|dh|, twice its friction loss. A node with no
// flow through it has phi = 0, so still water carries no Manning band.
bool SWMMEngine::computeRom1dFlowSource() noexcept {
    if (!rom1d_ || !rom1d_->is_ready()) return false;
    const int na = static_cast<int>(rom1d_active_map_.size());
    if (na <= 0) return false;
    const auto& f2a = rom1d_->full_to_active;
    ensureXspCache();
    auto& edges = rom1d_fs_edges_;
    edges.clear();
    rom1d_rain_pos_.clear();
    rom1d_rain_neg_.clear();
    std::vector<uncertainty::FlowEdge> dry_pos, dry_neg;   // the rain lists' dry pipes, appended last
    auto act = [&](int full) -> int {
        return (full >= 0 && full < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(full)] : -1;
    };
    auto conveyance = [&](const XSectParams& xs, double y) -> double {
        const double a = xsect::getAofY(xs, y);
        const double r = xsect::getRofY(xs, y);
        return (a > 0.0 && r > 0.0) ? a * std::pow(r, 2.0 / 3.0) : 0.0;
    };
    const auto& nodes = ctx_.nodes;
    const auto& links = ctx_.links;
    rom1d_fs_relay_.assign(static_cast<std::size_t>(ctx_.n_links()), 1.0);
    // Structure conductance over the head range the ensemble spans: the
    // secant of the rating, (Q(h+σ) − Q(h−σ)) / 2σ, with σ the upstream
    // node's current half-band. A weir or flow brake just below the level at
    // which it starts has zero local slope, so a linearisation at the
    // deterministic state sees a closed outlet and lets every member's extra
    // water pile up behind it; the members themselves start it within
    // millimetres (Bellinge, real storm, 2026-10-24: G72R basins 2–4 m band
    // against 5–13 mm in the Monte Carlo). The larger of secant and tangent
    // is used, so a flowing structure keeps at least its local slope.
    // The member range a secant spans at active node a. With additive planes:
    // 1.645 x the RMS of the members' rain-channel deviation at a, from the
    // last step's state. Not the report band: a secant over its own output,
    // refreshed once per report, fed back on itself — a wide band made a steep
    // secant, which drained the node, so the next band was narrow and the
    // secant flat (2026-10-31: a dry pipe below a weir flipped 2.7 ft / 0.1 ft
    // every report; Bellinge G71F68Y swung invert to rim at the same cadence).
    // Without additive planes (Manning only) the report band is kept.
    auto memberRange = [&](int a) -> double {
        const auto ua = static_cast<std::size_t>(a);
        const auto uP = static_cast<std::size_t>(std::max(rom1d_add_np_, 0));
        const auto uM = static_cast<std::size_t>(rom1d_->n_ensemble);
        const auto un = static_cast<std::size_t>(rom1d_active_map_.size());
        if (uP > 0 && rom1d_add_state_.size() == uP * un && rom1d_add_kappa_.size() == uM * uP && uM > 0) {
            const bool corr = rom1d_corr_.size() == uM * un;
            double s2 = 0.0;
            for (std::size_t i = 0; i < uM; ++i) {
                double v = corr ? rom1d_corr_[i * un + ua] : 0.0;
                for (std::size_t p = 0; p < uP; ++p) v += rom1d_add_kappa_[i * uP + p] * rom1d_add_state_[p * un + ua];
                s2 += v * v;
            }
            return 1.645 * std::sqrt(s2 / static_cast<double>(uM));
        }
        if (rom1d_->q95.empty() || ua >= rom1d_->q95.size()) return 0.0;
        return 0.5 * (rom1d_->q95[ua] - rom1d_->q05[ua]);
    };
    auto secant = [&](int j, int up_full) -> double {
        if (!rom1d_ || rom1d_->q95.empty()) return 0.0;
        const int a = act(up_full);
        if (a < 0 || static_cast<std::size_t>(a) >= rom1d_->q95.size()) return 0.0;
        const double sig = memberRange(a);
        if (!(sig > 1.0e-6)) return 0.0;
        const double qp = hydstruct_.flowAtShiftedDepth(ctx_, j, up_full, +sig);
        const double qm = hydstruct_.flowAtShiftedDepth(ctx_, j, up_full, -sig);
        if (!std::isfinite(qp) || !std::isfinite(qm)) return 0.0;
        const double sgn = (up_full == ctx_.links.node1[static_cast<std::size_t>(j)]) ? 1.0 : -1.0;
        return std::max(sgn * (qp - qm) / (2.0 * sig), 0.0);
    };
    // O-16b (docs/uncertainty/O16_PLANE_SINKS.md §4): the rain channel carries
    // two planes, one for the members above the main run (kappa > 0) and one
    // for those below (kappa < 0), and each half sees a threshold outlet's
    // rating over ITS half of the member range: sigma+ / sigma- = 1.645 x the
    // RMS of the members' deviation at the node on that side (the members with
    // positive / negative deviation). Without planes, the report band's upper /
    // lower half.
    auto memberRangeHalves = [&](int a, double& sp, double& sm) {
        sp = sm = 0.0;
        const auto ua = static_cast<std::size_t>(a);
        const auto uP = static_cast<std::size_t>(std::max(rom1d_add_np_, 0));
        const auto uM = static_cast<std::size_t>(rom1d_->n_ensemble);
        const auto un = static_cast<std::size_t>(rom1d_active_map_.size());
        if (uP > 0 && rom1d_add_state_.size() == uP * un && rom1d_add_kappa_.size() == uM * uP && uM > 0) {
            const bool corr = rom1d_corr_.size() == uM * un;
            double s2p = 0.0, s2m = 0.0;
            std::size_t np = 0, nm = 0;
            for (std::size_t i = 0; i < uM; ++i) {
                double v = corr ? rom1d_corr_[i * un + ua] : 0.0;
                for (std::size_t p = 0; p < uP; ++p) v += rom1d_add_kappa_[i * uP + p] * rom1d_add_state_[p * un + ua];
                if (v > 0.0) { s2p += v * v; ++np; }
                else if (v < 0.0) { s2m += v * v; ++nm; }
            }
            if (np > 0) sp = 1.645 * std::sqrt(s2p / static_cast<double>(np));
            if (nm > 0) sm = 1.645 * std::sqrt(s2m / static_cast<double>(nm));
            return;
        }
        if (rom1d_->q95.empty() || ua >= rom1d_->q95.size() || ua >= rom1d_->q50.size()) return;
        sp = std::max(rom1d_->q95[ua] - rom1d_->q50[ua], 0.0);
        sm = std::max(rom1d_->q50[ua] - rom1d_->q05[ua], 0.0);
    };
    // One-sided secants of a structure's rating at its upstream node:
    //   d+ = (Q(h* + sigma+) - Q*) / sigma+,  d- = (Q* - Q(h* - sigma-)) / sigma-,
    // floored at 0 (ratings rise with the upstream head). The low member's line
    // Q* + d-·z is >= 0 at z = -sigma-: it never runs a closed outlet backwards.
    auto structHalves = [&](int j, int up_full, double& dp, double& dm) {
        dp = dm = 0.0;
        const int a = act(up_full);
        if (a < 0) return;
        double sp = 0.0, sm = 0.0;
        memberRangeHalves(a, sp, sm);
        if (!(sp > 1.0e-6) && !(sm > 1.0e-6)) return;
        const double sgn = (up_full == ctx_.links.node1[static_cast<std::size_t>(j)]) ? 1.0 : -1.0;
        const double q0 = sgn * hydstruct_.flowAtShiftedDepth(ctx_, j, up_full, 0.0);
        if (!std::isfinite(q0)) return;
        if (sp > 1.0e-6) {
            const double qp = sgn * hydstruct_.flowAtShiftedDepth(ctx_, j, up_full, +sp);
            if (std::isfinite(qp)) dp = std::max((qp - q0) / sp, 0.0);
        }
        if (sm > 1.0e-6) {
            const double qm = sgn * hydstruct_.flowAtShiftedDepth(ctx_, j, up_full, -sm);
            if (std::isfinite(qm)) dm = std::max((q0 - qm) / sm, 0.0);
        }
    };
    // The same for a depth-rated pump (PUMP2/PUMP4: StructureSolver::
    // pumpFlowAtDepth, at the main run's setting, honouring y_on/y_off: the
    // (b1) semantics), about the main run's actual flow Q*. A pump below its
    // capacity (a junction wet well whose pump is limited to its inflow, or a
    // pump about to start) passes a wetter member's extra water: d+ =
    // (Q_cap - Q*)/sigma+. A flat curve has dQ/dH = 0, so its tangent alone left
    // the well with no outlet (Bellinge G70F11P, O-16). Returns false for
    // volume/head/ideal pumps (their flow is not a function of the inlet depth).
    auto pumpHalves = [&](int j, int up_full, double q_star, double& dp, double& dm) -> bool {
        dp = dm = 0.0;
        const auto uu = static_cast<std::size_t>(up_full);
        const double d_star = std::max(nodes.head[uu] - nodes.invert_elev[uu], 0.0);
        const double q_rated = hydstruct_.pumpFlowAtDepth(ctx_, j, d_star);
        if (!std::isfinite(q_rated)) return false;
        const int a = act(up_full);
        if (a < 0) return true;
        double sp = 0.0, sm = 0.0;
        memberRangeHalves(a, sp, sm);
        if (sp > 1.0e-6) dp = std::max((hydstruct_.pumpFlowAtDepth(ctx_, j, d_star + sp) - q_star) / sp, 0.0);
        if (sm > 1.0e-6) {
            dm = std::max((q_star - hydstruct_.pumpFlowAtDepth(ctx_, j, std::max(d_star - sm, 0.0))) / sm, 0.0);
            // A pump running below its curve at the main run's depth is held to
            // its inflow (the wet-well limiter, legacy getModPumpFlow): a member
            // with less inflow pumps less and its well holds, as the main run's
            // does (Bellinge G70F11P: Monte Carlo spread 0.08 ft at 2 ft depth).
            // Its lower line is the secant to zero flow at the bottom of the
            // member range, q*/sigma-. BEYOND THE O-16 NOTE (O16_PLANE_SINKS.md §4):
            // added in O-16b, kept by owner decision 2026-11-23 (VALIDATION.md "O-16b").
            if (q_star < q_rated - 1.0e-6) dm = std::max(dm, q_star / sm);
        }
        return true;
    };
    for (int j = 0; j < ctx_.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const double qs = links.flow[uj];
        const double q = std::fabs(qs);
        const bool is_struct = links.type[uj] != LinkType::CONDUIT && links.type[uj] != LinkType::PUMP;
        // A pipe the main run leaves dry still carries what members put into
        // it: its normal-flow capacity is zero at zero depth (so is the
        // tangent), which would let every member's extra water sit at its
        // upstream end for good (a weir that only the wetter members spill
        // over, 2026-10-24: 11–84 ft bands below it). It gets the secant of its
        // normal-flow rating over the upstream node's member range, one-way
        // downhill, like a structure; an empty pipe carries no backwater.
        if (q < 1.0e-6 && links.type[uj] == LinkType::CONDUIT) {
            const int crow = ctx_.link_subtypes.conduit_row(j);
            if (crow < 0 || uj >= xsp_cache_.size() || !rom1d_ || rom1d_->q95.empty()) continue;
            const auto ucr = static_cast<std::size_t>(crow);
            const double S0 = ctx_.link_subtypes.conduits.slope[ucr];
            if (!(std::fabs(S0) > 1.0e-6)) continue;
            const int up = (S0 >= 0.0) ? links.node1[uj] : links.node2[uj];
            const int dn = (S0 >= 0.0) ? links.node2[uj] : links.node1[uj];
            const int a = act(up);
            if (a < 0 || static_cast<std::size_t>(a) >= rom1d_->q95.size()) continue;
            // The upper half of the member range only (O-16b): a member below
            // the main run puts nothing into a pipe the main run leaves dry, so
            // the dry pipe's line in the lower half is d- = 0.
            double sig = 0.0, sig_lo = 0.0;
            memberRangeHalves(a, sig, sig_lo);
            if (!(sig > 1.0e-6)) continue;
            const XSectParams& xs = xsp_cache_[uj];
            const double off = (up == links.node1[uj]) ? links.offset1[uj] : links.offset2[uj];
            double y = nodes.head[static_cast<std::size_t>(up)] + sig - (nodes.invert_elev[static_cast<std::size_t>(up)] + off);
            if (!(y > 1.0e-4)) continue;
            if (xs.y_full > 0.0) y = std::min(y, xs.y_full);
            const double n = ctx_.link_subtypes.conduits.roughness[ucr];
            const int nbar = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
            const double A = xsect::getAofY(xs, y), R = xsect::getRofY(xs, y);
            if (!(A > 0.0 && R > 0.0 && n > 0.0)) continue;
            const double qn = constants::PHI / n * A * std::pow(R, 2.0 / 3.0) * std::sqrt(std::fabs(S0)) * nbar;
            uncertainty::FlowEdge e;
            e.up = a;
            e.dn = act(dn);
            e.link = j;
            e.conduit = false;
            e.d = qn / sig;
            dry_pos.push_back(e);   // rain channel only: the roughness response is unchanged
            e.d = 0.0;
            dry_neg.push_back(e);
            continue;
        }
        const bool is_pump = links.type[uj] == LinkType::PUMP;
        if (q < 1.0e-6 && !is_struct && !is_pump) continue;   // a still pump: rain channel only (below)
        const bool fwd = q < 1.0e-6 ? true : qs >= 0.0;   // a still structure: its own direction
        const int up = fwd ? links.node1[uj] : links.node2[uj];
        const int dn = fwd ? links.node2[uj] : links.node1[uj];
        uncertainty::FlowEdge e;
        e.up = act(up);
        e.dn = act(dn);
        e.link = j;
        if (e.up < 0) continue;   // flow leaves an outfall: nothing to solve
        if (links.type[uj] != LinkType::CONDUIT) {
            e.conduit = false;
            const double tangent = std::fabs(links.dqdh[uj]);
            // Rain channel (O-16b): one-sided secants per half. A closed
            // structure or a stopped pump (Q* = 0) has no line in the lower
            // half (d- = 0): a member below the main run cannot run it backwards.
            uncertainty::FlowEdge ep = e, em = e;
            ep.d = em.d = tangent;
            bool rated = true;
            double dp = 0.0, dm = 0.0;
            if (is_struct) structHalves(j, up, dp, dm);
            else rated = pumpHalves(j, up, std::max(qs, 0.0), dp, dm);
            if (rated) {
                ep.d = std::max(tangent, dp);
                em.d = (q < 1.0e-6) ? 0.0 : std::max(tangent, dm);
            }
            // Drowned structure (PD-1 law 1; weirs and orifices only, rain planes only):
            // both heads above the crest, so the engine's submerged rating depends on both.
            // The line is two-way: a = dQ/dH_up >= 0 and b = dQ/dH_dn <= 0, with ONE step
            // sigma = the larger member range of its two nodes; b is read from the response
            // to a common shift of both heads (c = a + b), so a head-difference rating gives
            // b = -a. Free structures keep the one-sided secants above.
            if (is_struct && act(dn) >= 0 && links.setting[uj] > 0.0 &&
                (links.type[uj] == LinkType::WEIR || links.type[uj] == LinkType::ORIFICE)) {
                const int n1 = links.node1[uj], n2 = links.node2[uj];
                double hcrest = nodes.invert_elev[static_cast<std::size_t>(n1)];
                if (links.type[uj] == LinkType::WEIR) {
                    const int r = ctx_.link_subtypes.weir_row(j);
                    if (r >= 0) hcrest += ctx_.link_subtypes.weirs.crest_height[static_cast<std::size_t>(r)]
                                        + (1.0 - links.setting[uj]) * links.xsect_y_full[uj];
                } else {
                    hcrest += links.offset1[uj];
                }
                const double hmin = std::min(nodes.head[static_cast<std::size_t>(n1)], nodes.head[static_cast<std::size_t>(n2)]);
                if (hmin > hcrest) {
                    const int adn = act(dn);
                    const double sig = std::max(memberRange(e.up), memberRange(adn));
                    if (sig > 1.0e-6) {
                        const double sg = (up == n1) ? 1.0 : -1.0;
                        const double qup = sg * hydstruct_.flowAtShiftedDepth(ctx_, j, up, +sig);
                        const double qum = sg * hydstruct_.flowAtShiftedDepth(ctx_, j, up, -sig);
                        auto& dd = ctx_.nodes.depth;
                        const auto udn = static_cast<std::size_t>(dn);
                        const double d0 = dd[udn];
                        dd[udn] = std::max(d0 + sig, 0.0);
                        const double qcp = sg * hydstruct_.flowAtShiftedDepth(ctx_, j, up, +sig);
                        dd[udn] = std::max(d0 - sig, 0.0);
                        const double qcm = sg * hydstruct_.flowAtShiftedDepth(ctx_, j, up, -sig);
                        dd[udn] = d0;
                        if (std::isfinite(qup) && std::isfinite(qum) && std::isfinite(qcp) && std::isfinite(qcm)) {
                            const double a = std::max((qup - qum) / (2.0 * sig), 0.0);
                            const double c = (qcp - qcm) / (2.0 * sig);
                            const double b = std::min(c - a, 0.0);
                            ep.d = em.d = a;
                            ep.jd = em.jd = b;
                            rated = true;
                        }
                    }
                }
            }
            if ((q >= 1.0e-6 || ep.d > 0.0 || em.d > 0.0 || ep.jd < 0.0) && (rated || q >= 1.0e-6)) {
                rom1d_rain_pos_.push_back(ep);
                rom1d_rain_neg_.push_back(em);
            }
            // Roughness response: unchanged (symmetric secant for structures,
            // the tangent for pumps; a still pump is not an edge).
            if (is_pump && q < 1.0e-6) continue;
            e.d = tangent;
            if (is_struct) e.d = std::max(e.d, secant(j, up));
            if (q < 1.0e-6 && !(e.d > 0.0)) continue;
            edges.push_back(e);
            continue;
        }
        if (uj >= xsp_cache_.size()) continue;
        const auto uup = static_cast<std::size_t>(up), udn = static_cast<std::size_t>(dn);
        const double dh = std::max(std::fabs(nodes.head[uup] - nodes.head[udn]), 1.0e-4);
        const XSectParams& xs = xsp_cache_[uj];
        const double off = fwd ? links.offset1[uj] : links.offset2[uj];
        const double yfull = xs.y_full;
        double y = nodes.head[uup] - (nodes.invert_elev[uup] + off);
        // A node head need not give a depth at the conduit's upstream end:
        // FLOW_ROUTING FV publishes a piezometric head from the first cell
        // inside the pipe, which on a steep reach lies below the node's own
        // invert. Fall back to the conduit's published depth there.
        if (!(y > 1.0e-3) && links.depth[uj] > 1.0e-3) y = links.depth[uj];
        y = std::clamp(y, 1.0e-3, yfull > 0.0 ? yfull : 1.0e-3);
        double kfac = 0.0;
        if (yfull > 0.0 && y < 0.999 * yfull) {
            const double dy = 1.0e-3 * yfull;
            const double ylo = std::max(y - dy, 1.0e-4), yhi = std::min(y + dy, yfull);
            const double K = conveyance(xs, y);
            if (K > 0.0) kfac = std::max((conveyance(xs, yhi) - conveyance(xs, ylo)) / ((yhi - ylo) * K), 0.0);
        }
        // Supercritical conduits do not feel their downstream head: the flow
        // over a steep reach is set upstream, so a pool below it cannot push a
        // response back up. Ramp the downstream relay out over the same
        // Froude band the one-way operator (H14) uses. The Froude number is
        // the larger of the published mid-conduit value and the one at the
        // conduit's upstream end: a steep reach drowned from below by a pool
        // reads subcritical at mid length (the pool has backed into it) while
        // its inlet is still supercritical, and the head above it is then set
        // at the inlet (2026-10-13: chain C3, Fr 0.38 mid vs 3.57 at the
        // inlet; J3's band read the pool's response, 2.9x the Monte Carlo).
        double relay = 1.0;
        {
            const int crow = ctx_.link_subtypes.conduit_row(j);
            const int nb = (crow >= 0) ? std::max(ctx_.link_subtypes.conduits.barrels[static_cast<std::size_t>(crow)], 1) : 1;
            auto froudeAt = [&](double yy) -> double {
                const double A = xsect::getAofY(xs, yy), W = xsect::getWofY(xs, yy);
                if (!(A > 1.0e-9 && W > 1.0e-9 && yy < 0.999 * yfull)) return 0.0;
                return (q / nb / A) / std::sqrt(constants::GRAVITY * A / W);
            };
            const double ym = std::clamp(links.depth[uj], 0.0, yfull > 0.0 ? yfull : links.depth[uj]);
            const double fr = std::max(froudeAt(ym), froudeAt(y));
            relay = 1.0 - uncertainty::upstreamGate(fr, rom1d_directional_cfg_);
        }
        rom1d_fs_relay_[uj] = relay;
        e.q  = q;
        // A supercritical reach's flow is set by its upstream depth alone (the
        // kinematic limit): both head-gradient terms fade with the relay.
        e.ju = q * (0.5 / dh * relay + kfac);
        e.jd = -q * 0.5 / dh * relay;
        // A pipe near capacity (conveyance no longer growing with depth) on a
        // steep slope would read an unbounded free-surface response here.
        // Such a pipe pressurizes instead, so it is bounded by the full-pipe
        // form: twice its friction loss plus what lies downstream (Bellinge
        // G70F142, 2026-10-13: 92 ft band against 0.27 ft in the Monte Carlo).
        const double j_full = q * 0.5 / dh;
        if (!(e.ju >= j_full)) {
            e.ju = j_full;
            e.jd = -j_full;
        }
        edges.push_back(e);
        rom1d_rain_pos_.push_back(e);   // a flowing conduit: the same line in both halves
        rom1d_rain_neg_.push_back(e);
    }
    rom1d_rain_pos_.insert(rom1d_rain_pos_.end(), dry_pos.begin(), dry_pos.end());
    rom1d_rain_neg_.insert(rom1d_rain_neg_.end(), dry_neg.begin(), dry_neg.end());
    // A node overflowing at its rim has its head pinned by the spill: no
    // roughness change can raise it (2026-10-13: Bellinge G70F143 at its rim
    // with zero Monte Carlo spread read 2x the drop below it, up to 106 ft).
    rom1d_fs_pinned_.assign(static_cast<std::size_t>(na), 0);
    for (int a = 0; a < na; ++a) {
        const auto ui = static_cast<std::size_t>(rom1d_active_map_[static_cast<std::size_t>(a)]);
        if (ui < ctx_.nodes.overflow.size() && ctx_.nodes.overflow[ui] > 0.0)
            rom1d_fs_pinned_[static_cast<std::size_t>(a)] = 1;
    }
    rom1d_->setPinnedNodes(&rom1d_fs_pinned_);
    return true;   // L-9: the Manning plane replaces the phi sweep
}

// MIN_SURFAREA is stored in project units (m2 on metric decks); the ROM works in
// ft2. Same conversion as SWMMEngine.cpp (full_volume setup) and DynamicWave.
static double romMinSurfAreaFt2(const SimulationOptions& o) noexcept {
    if (!(o.min_surf_area > 0.0)) return constants::MIN_SURFAREA;
    const double ucf_len = ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(o.flow_units))];
    return o.min_surf_area / (ucf_len * ucf_len);
}

// ============================================================================
// computeRom1dStorage() — node storage for H18 rates and the H19 channel
// ============================================================================
//
// S_i = storage-curve area + half the top-width area of every attached conduit,
// floored at MIN_SURFAREA: the dynamic-wave findSurfArea rule from published
// state, so every routing method gets it.
void SWMMEngine::computeRom1dStorage() noexcept {
    const int na = static_cast<int>(rom1d_active_map_.size());
    const int ne = static_cast<int>(rom1d_conduit_link_.size());
    if (!rom1d_ || na <= 0) { rom1d_h18_S_.clear(); return; }
    const auto& f2a = rom1d_->full_to_active;
    const auto& links = ctx_.links;
    const auto& nodes = ctx_.nodes;
    ensureXspCache();
    const int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
    const double s_min = romMinSurfAreaFt2(ctx_.options);
    rom1d_h18_S_.assign(static_cast<std::size_t>(na), 0.0);
    for (int a = 0; a < na; ++a) {
        const int i = rom1d_active_map_[static_cast<std::size_t>(a)];
        const double ar = node::getSurfArea(nodes, i, nodes.depth[static_cast<std::size_t>(i)],
                                            &ctx_.tables, unit_sys, &ctx_.node_subtypes);
        rom1d_h18_S_[static_cast<std::size_t>(a)] = std::max(ar, 0.0);
    }
    for (int e = 0; e < ne; ++e) {
        const int j = rom1d_conduit_link_[static_cast<std::size_t>(e)];
        const auto uj = static_cast<std::size_t>(j);
        if (links.type[uj] != LinkType::CONDUIT || uj >= xsp_cache_.size()) continue;
        const int crow = ctx_.link_subtypes.conduit_row(j);
        if (crow < 0) continue;
        const auto ucr = static_cast<std::size_t>(crow);
        const XSectParams& xs = xsp_cache_[uj];
        const double y = std::clamp(links.depth[uj], 0.0, xs.y_full > 0.0 ? xs.y_full : links.depth[uj]);
        double L = ctx_.link_subtypes.conduits.mod_length[ucr];
        if (!(L > 0.0)) L = ctx_.link_subtypes.conduits.length[ucr];
        const int nb = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
        const double half = 0.5 * xsect::getWofY(xs, y) * L * nb;
        if (!(half > 0.0)) continue;
        for (int end : {links.node1[uj], links.node2[uj]}) {
            const int a = (end >= 0 && end < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(end)] : -1;
            if (a >= 0) rom1d_h18_S_[static_cast<std::size_t>(a)] += half;
        }
    }
    for (double& v : rom1d_h18_S_) v = std::max(v, s_min);
}

// ============================================================================
// stepRom1dManningPlane() -- L-9 (docs/uncertainty/notes/L8L9_JOINT_SPEC.md)
// ============================================================================
//
// Reads the 2D state as the 1D routing step ends, builds the outfall pond stores
// (RomOutfallStore.hpp), appends them as unknowns n + slot behind the active
// nodes of the Manning and rain edge lists, ties the coupled manholes standing
// in a pond to its store (and unpins them), and advances the Manning plane
// S dPsi/dt = -J Psi + b (RomManningPlane.hpp). A slot exists for every coupled
// outfall for the whole run; a slot that is not the root of a store is an
// isolated unknown (S = 1, no edge) that stays 0. An outfall whose own seed cells
// are all no deeper than the pond depth (dry surface) has no store this step, and
// its slot is isolated in the same way (its conduit end stays grounded). Without a 2D module there are
// no slots and the lists are the old ones bit for bit.
void SWMMEngine::stepRom1dManningPlane(double dt) noexcept {
    rom1d_l9_ready_ = false;
    rom1d_man_on_ = false;
    rom1d_store_ties_.clear();
    if (!rom1d_ || !rom1d_->is_ready() || dt <= 0.0) return;
    const int na = static_cast<int>(rom1d_active_map_.size());
    const auto un = static_cast<std::size_t>(na);
    if (na <= 0 || rom1d_->n_ensemble <= 0) return;
    computeRom1dStorage();
    if (rom1d_h18_S_.size() != un) return;
    const auto& f2a = rom1d_->full_to_active;
    auto act = [&](int full) -> int {
        return (full >= 0 && full < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(full)] : -1;
    };

    int slots = 0;
    std::vector<int> slot_of_o;                       // per coupled outfall: its store's slot or -1
    std::vector<double> omega;
    std::vector<int> o_nodes;
    std::vector<int> o_of_node;
    std::vector<double> slotS;
    rom1d_pinned_x_.assign(un, 0);
    for (std::size_t a = 0; a < un; ++a) rom1d_pinned_x_[a] = (a < rom1d_fs_pinned_.size()) ? rom1d_fs_pinned_[a] : 0;
    rom1d_rain_pinned_ = rom1d_fs_pinned_;   // 4c: the rain planes keep the pinned set the store ties do not touch
#ifdef OPENSWMM_HAS_2D
    {
        std::vector<std::vector<int>> seeds;
        surface_router_.romStoreOutfalls(o_nodes, seeds);
        slots = static_cast<int>(o_nodes.size());
        if (slots > 0) {
            const auto& mesh = surface_router_.mesh();
            const auto& stt = surface_router_.state();
            const auto& opt = surface_router_.options();
            uncertainty::StoreMesh m;
            m.n_cells = mesh.n_triangles();
            m.n_faces = [&](int c) { return mesh.cell_vertex_count(c); };
            m.neighbour = [&](int c, int e) { return mesh.cell_neighbour(c, e); };
            m.mean_depth = [&](int c) { return stt.depth[static_cast<std::size_t>(c)]; };
            m.area = [&](int c) { return mesh.tri_area[static_cast<std::size_t>(c)]; };
            m.dvol_deta = [&](int c) { return surface_router_.romCellDvolDeta(c); };
            uncertainty::StoreParams prm;
            prm.dry_depth = opt.dry_depth;
            prm.len = opt.len_1d_to_2d;
            uncertainty::buildOutfallStores(rom1d_stores_, m, prm, seeds);
            const auto& st = rom1d_stores_;
            std::vector<int> slot_of_store(static_cast<std::size_t>(st.n_stores), -1);
            slot_of_o.assign(static_cast<std::size_t>(slots), -1);
            omega.assign(static_cast<std::size_t>(slots), 0.0);
            slotS.assign(static_cast<std::size_t>(slots), 1.0);
            for (int o = 0; o < slots; ++o) {
                const int p = st.store_of_outfall[static_cast<std::size_t>(o)];
                if (p < 0) continue;
                if (slot_of_store[static_cast<std::size_t>(p)] < 0) {
                    slot_of_store[static_cast<std::size_t>(p)] = o;
                    slotS[static_cast<std::size_t>(o)] = std::max(st.S_ft2[static_cast<std::size_t>(p)], 1.0e-6);
                }
                slot_of_o[static_cast<std::size_t>(o)] = slot_of_store[static_cast<std::size_t>(p)];
                const int orow = ctx_.node_subtypes.outfall_row(o_nodes[static_cast<std::size_t>(o)]);
                if (orow >= 0 && static_cast<std::size_t>(orow) < ctx_.node_subtypes.outfalls.omega_2d.size())
                    omega[static_cast<std::size_t>(o)] = ctx_.node_subtypes.outfalls.omega_2d[static_cast<std::size_t>(orow)];
            }
            o_of_node.assign(static_cast<std::size_t>(ctx_.n_nodes()), -1);
            for (int o = 0; o < slots; ++o) {
                const int nd = o_nodes[static_cast<std::size_t>(o)];
                if (nd >= 0 && nd < ctx_.n_nodes()) o_of_node[static_cast<std::size_t>(nd)] = o;
            }
            // Coupled manholes standing in a pond.
            if (st.n_stores > 0) {
                std::vector<int> mh_nodes;
                std::vector<std::vector<int>> mh_sten;
                std::vector<double> mh_G;
                surface_router_.romStoreManholes(ctx_, mh_nodes, mh_sten, mh_G);
                for (std::size_t k = 0; k < mh_nodes.size(); ++k) {
                    if (!(mh_G[k] > 0.0)) continue;
                    const int a = act(mh_nodes[k]);
                    if (a < 0) continue;
                    const int p = uncertainty::manholeStore(st, m, prm, mh_sten[k]);
                    if (p < 0 || slot_of_store[static_cast<std::size_t>(p)] < 0) continue;
                    rom1d_store_ties_.push_back({a, slot_of_store[static_cast<std::size_t>(p)], mh_G[k]});
                    rom1d_pinned_x_[static_cast<std::size_t>(a)] = 0;
                    if (static_cast<std::size_t>(a) < rom1d_fs_pinned_.size()) rom1d_fs_pinned_[static_cast<std::size_t>(a)] = 0;
                }
            }
        }
    }
#endif
    // Edge lists: every conduit that drains into a store's outfall now drains into the slot.
    const auto& links = ctx_.links;
    auto remap = [&](const std::vector<uncertainty::FlowEdge>& in) {
        if (slots == 0) return in;
        std::vector<int> es(in.size(), -1);
        std::vector<double> eo(in.size(), 0.0);
        for (std::size_t k = 0; k < in.size(); ++k) {
            const auto& e = in[k];
            if (!e.conduit || e.dn >= 0 || e.up < 0 || e.link < 0) continue;
            const auto ul = static_cast<std::size_t>(e.link);
            const int n1 = links.node1[ul], n2 = links.node2[ul];
            const int dn_full = (act(n1) == e.up) ? n2 : n1;
            if (dn_full < 0 || dn_full >= static_cast<int>(o_of_node.size())) continue;
            const int o = o_of_node[static_cast<std::size_t>(dn_full)];
            if (o < 0 || slot_of_o[static_cast<std::size_t>(o)] < 0) continue;
            es[k] = slot_of_o[static_cast<std::size_t>(o)];
            eo[k] = omega[static_cast<std::size_t>(o)];
        }
        return uncertainty::remapEdgesToStores(in, na, es, eo, rom1d_store_ties_);
    };
    rom1d_man_edges_x_ = remap(rom1d_fs_edges_);
    // The rain planes run on the same store system as the Manning plane when there is a store
    // slot (outfall pond): slots, ties, unpinned manholes. Without a slot they keep their own lists.
    rom1d_rain_pos_x_.clear();
    rom1d_rain_neg_x_.clear();
    if (slots > 0) {
        rom1d_rain_pos_x_ = remap(rom1d_rain_pos_);
        rom1d_rain_neg_x_ = remap(rom1d_rain_neg_);
    }
    rom1d_man_x_ = rom1d_->manningCoefficients();
    // 4c (spec Revision 2026-12-09, T2): a node that receives one-way inflow relays it through the
    // chord of its outlet conduits, over the member range of the Manning coefficient.
    if (uncertainty::manningPlaneNeeded(rom1d_man_x_)) {
        double s2 = 0.0;
        for (double v : rom1d_man_x_) s2 += v * v;
        const double x_ref = rom1d_man_x_.empty() ? 0.0 : 1.645 * std::sqrt(s2 / static_cast<double>(rom1d_man_x_.size()));
        const std::vector<double> q_ref = uncertainty::outletReferenceFlow(na, rom1d_man_edges_x_, rom1d_man_.psi, x_ref);
        bool any = false;
        for (double v : q_ref) if (v > 0.0) { any = true; break; }
        if (any) {
            ensureXspCache();
            auto conveyance = [this](int j) -> std::function<double(double)> {
                const XSectParams& xs = xsp_cache_[static_cast<std::size_t>(j)];
                return [&xs](double y) { const double A = xsect::getAofY(xs, y), R = xsect::getRofY(xs, y); return (A > 0.0 && R > 0.0) ? A * std::pow(R, 2.0 / 3.0) : 0.0; };
            };
            std::vector<uncertainty::OutletRating> flowing(rom1d_man_edges_x_.size());
            for (std::size_t k = 0; k < rom1d_man_edges_x_.size(); ++k) {
                const auto& e = rom1d_man_edges_x_[k];
                if (!e.conduit || e.link < 0 || e.up < 0 || e.up >= na || !(e.q > 0.0)) continue;
                if (!(q_ref[static_cast<std::size_t>(e.up)] > 0.0)) continue;
                const auto uj = static_cast<std::size_t>(e.link);
                if (uj >= xsp_cache_.size()) continue;
                const double yf = xsp_cache_[uj].y_full;
                const int upf = rom1d_active_map_[static_cast<std::size_t>(e.up)];
                const auto uup = static_cast<std::size_t>(upf);
                const double off = (ctx_.links.node1[uj] == upf) ? ctx_.links.offset1[uj] : ctx_.links.offset2[uj];
                double y0 = ctx_.nodes.head[uup] - (ctx_.nodes.invert_elev[uup] + off);
                if (!(y0 > 1.0e-3) && ctx_.links.depth[uj] > 1.0e-3) y0 = ctx_.links.depth[uj];
                y0 = std::clamp(y0, 1.0e-3, yf > 0.0 ? yf : 1.0e-3);
                if (!(yf > 0.0) || !(y0 < 0.999 * yf)) continue;
                flowing[k] = uncertainty::outletFlowingRating(conveyance(e.link), yf, e.q, y0);
            }
            std::vector<uncertainty::DryOutlet> dry;
            const auto& lk = ctx_.links;
            for (int j = 0; j < ctx_.n_links(); ++j) {
                const auto uj = static_cast<std::size_t>(j);
                if (lk.type[uj] != LinkType::CONDUIT || !(std::fabs(lk.flow[uj]) < 1.0e-6)) continue;
                const int crow = ctx_.link_subtypes.conduit_row(j);
                if (crow < 0) continue;
                const double S0 = ctx_.link_subtypes.conduits.slope[static_cast<std::size_t>(crow)];
                if (!(std::fabs(S0) > 1.0e-6)) continue;
                const int upf = (S0 >= 0.0) ? lk.node1[uj] : lk.node2[uj];
                const int dnf = (S0 >= 0.0) ? lk.node2[uj] : lk.node1[uj];
                const int a = act(upf);
                if (a < 0 || !(q_ref[static_cast<std::size_t>(a)] > 0.0)) continue;
                uncertainty::DryOutlet d;
                d.link = j;
                d.up = a;
                d.dn = act(dnf);
                if (d.dn < 0 && slots > 0 && dnf >= 0 && dnf < static_cast<int>(o_of_node.size())) {
                    const int o = o_of_node[static_cast<std::size_t>(dnf)];
                    if (o >= 0 && slot_of_o[static_cast<std::size_t>(o)] >= 0) d.dn = na + slot_of_o[static_cast<std::size_t>(o)];
                }
                if (uj >= xsp_cache_.size()) continue;
                const auto ucr = static_cast<std::size_t>(crow);
                const double nn = ctx_.link_subtypes.conduits.roughness[ucr];
                const int nbar = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
                if (!(nn > 0.0)) continue;
                d.rating = uncertainty::outletNormalRating(conveyance(j), xsp_cache_[uj].y_full,
                                                           constants::PHI / nn * std::sqrt(std::fabs(S0)) * nbar);
                if (d.rating.valid) dry.push_back(std::move(d));
            }
            static const char* chord_log_path = std::getenv("OPENSWMM_L9_CHORD_LOG");
            static std::FILE* cf = (chord_log_path && *chord_log_path) ? std::fopen(chord_log_path, "w") : nullptr;
            std::vector<uncertainty::ChordFire> fires;
            uncertainty::applyOutletChord(rom1d_man_edges_x_, na, q_ref, flowing, dry, cf ? &fires : nullptr);
            if (cf) {
                for (const auto& f : fires)
                    std::fprintf(cf, "%.1f,%s,%s,%.6g,%.6g,%.6g\n", ctx_.current_time,
                                 ctx_.node_names.name_of(rom1d_active_map_[static_cast<std::size_t>(f.node)]).c_str(),
                                 f.dry ? "dry" : "wet", f.q_ref, f.k_edge, f.chord);
                std::fflush(cf);
            }
        }
    }
    rom1d_store_slots_ = slots;
    rom1d_store_Sx_.assign(rom1d_h18_S_.begin(), rom1d_h18_S_.end());
    rom1d_store_Sx_.insert(rom1d_store_Sx_.end(), slotS.begin(), slotS.end());
    rom1d_pinned_x_.resize(un + static_cast<std::size_t>(slots), 0);
    rom1d_l9_ready_ = true;

    // Tie log (diagnostic): OPENSWMM_ADD_SINK_REPORT=1 keeps the first and last time each manhole was tied.
    static const bool rep = [] { const char* e = std::getenv("OPENSWMM_ADD_SINK_REPORT"); return e && *e == '1'; }();
    if (rep && !rom1d_store_ties_.empty()) {
        for (const auto& t : rom1d_store_ties_) {
            const int full = rom1d_active_map_[static_cast<std::size_t>(t.node)];
            auto it = rom1d_tie_log_.find(full);
            if (it == rom1d_tie_log_.end()) rom1d_tie_log_.emplace(full, std::make_pair(ctx_.current_time, ctx_.current_time));
            else it->second.second = ctx_.current_time;
        }
    }

    // The Manning plane.
    if (!uncertainty::manningPlaneNeeded(rom1d_man_x_)) return;
    const int nx = na + slots;
    // R2: conveyance-depth lag. tau per edge (0 = not eligible): a flowing free-surface conduit
    // between two solved, unpinned active nodes; outfall / store ends, ties, full pipes and
    // structures pass through unchanged.
    std::vector<double> lag_tau;
    {
        ensureXspCache();
        lag_tau.assign(rom1d_man_edges_x_.size(), 0.0);
        const auto& nodes = ctx_.nodes;
        for (std::size_t k = 0; k < rom1d_man_edges_x_.size(); ++k) {
            const auto& e = rom1d_man_edges_x_[k];
            const double kk = e.ju + e.jd;
            if (!uncertainty::conduitLagEligible(e, na, rom1d_pinned_x_)) continue;
            const auto uj = static_cast<std::size_t>(e.link);
            const int crow = ctx_.link_subtypes.conduit_row(e.link);
            if (crow < 0 || uj >= xsp_cache_.size()) continue;
            const auto ucr = static_cast<std::size_t>(crow);
            const XSectParams& xs = xsp_cache_[uj];
            const double yf = xs.y_full;
            const double ym = std::clamp(ctx_.links.depth[uj], 0.0, yf > 0.0 ? yf : ctx_.links.depth[uj]);
            if (!(ym < 0.999 * yf)) continue;
            const double A = xsect::getAofY(xs, ym), W = xsect::getWofY(xs, ym);
            if (!(A > 1.0e-9 && W > 1.0e-9)) continue;
            double L = ctx_.link_subtypes.conduits.mod_length[ucr];
            if (!(L > 0.0)) L = ctx_.link_subtypes.conduits.length[ucr];
            const int nb = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
            const auto upf = static_cast<std::size_t>(rom1d_active_map_[static_cast<std::size_t>(e.up)]);
            const auto dnf = static_cast<std::size_t>(rom1d_active_map_[static_cast<std::size_t>(e.dn)]);
            const double fr = (e.q / nb / A) / std::sqrt(constants::GRAVITY * A / W);
            const double rho = uncertainty::conduitRho(fr, nodes.head[upf] >= nodes.head[dnf]);
            const double m = uncertainty::conduitMidShare(rho, W, A, e.q, kk);
            lag_tau[k] = uncertainty::conduitLagTime(m, W, L, nb, kk);
            rom1d_lag_tau_max_ = std::max(rom1d_lag_tau_max_, lag_tau[k]);
        }
    }
    if (rom1d_man_.step(nx, rom1d_man_edges_x_, rom1d_store_Sx_.data(), dt, &rom1d_pinned_x_,
                        &lag_tau)) {
        rom1d_man_psi_.assign(rom1d_man_.psi.begin(), rom1d_man_.psi.begin() + na);
        rom1d_man_on_ = true;
        for (double v : rom1d_man_psi_) rom1d_psi_max_ = std::max(rom1d_psi_max_, std::fabs(v));
        // OPENSWMM_L9_TRACE=<file>: every 600 s, each store slot's level and volume (S*Psi, ft3 per unit coefficient).
        static std::FILE* tf = [] {
            const char* e = std::getenv("OPENSWMM_L9_TRACE");
            std::FILE* f = (e && *e) ? std::fopen(e, "w") : nullptr;
            if (f) std::fprintf(f, "t_s,slot,outfall,S_ft2,psi,volume_ft3\n");
            return f;
        }();
        if (tf && ctx_.current_time - rom1d_l9_trace_t_ >= 600.0) {
            rom1d_l9_trace_t_ = ctx_.current_time;
            for (int o = 0; o < slots; ++o) {
                const auto k = static_cast<std::size_t>(na + o);
                if (!(slotS[static_cast<std::size_t>(o)] > 1.0)) continue;
                std::fprintf(tf, "%.0f,%d,%s,%.6g,%.6g,%.6g\n", ctx_.current_time, o,
                             ctx_.node_names.name_of(o_nodes[static_cast<std::size_t>(o)]).c_str(),
                             rom1d_store_Sx_[k], rom1d_man_.psi[k], rom1d_store_Sx_[k] * rom1d_man_.psi[k]);
            }
            std::fflush(tf);
        }
    }
}

// ============================================================================
// stepRom1dAdditiveChannel() — PR H19 full-order additive channel
// ============================================================================
//
// One head-deviation field Psi_p per additive source, shared by all members,
// advanced one backward-Euler step of S dPsi/dt = -J Psi + dq_p on the
// flow-response Jacobian (docs/uncertainty/ADDITIVE_CHANNEL.md). Planes:
//   soft rain   COHERENCE FULL: plane A (NORMAL/LOGNORMAL gages, kappa = c_i)
//               and plane B (UNIFORM gages, kappa = c_i^B); CORR_LEN: one plane
//               per spatial mode (kappa = a_im) or per member (materialized);
//   runoff      built-in 1D RAINFALL multiplier and FORCING_MULT columns: node
//               runoff, kappa = rm_i * prod(theta_i) - 1;
//   vectors     registered FORCING_VECTOR sources: node lateral inflow,
//               kappa = theta_i - 1.
// Member deviations sum_p kappa_ip Psi_p are added at reconstruction.
void SWMMEngine::stepRom1dAdditiveChannel(double dt) noexcept {
    if (!rom1d_ || !rom1d_->is_ready() || dt <= 0.0) return;
    const int na = static_cast<int>(rom1d_active_map_.size());
    const auto un = static_cast<std::size_t>(na);
    const int M = rom1d_->n_ensemble;
    const auto uM = static_cast<std::size_t>(M);
    if (na <= 0 || M <= 0) return;
    computeRom1dStorage();
    if (rom1d_h18_S_.size() != un) return;

    // Sources (cfs per unit coefficient) and coefficients, plane by plane.
    std::vector<std::vector<double>> q;       // P x n
    std::vector<std::vector<double>> kap;     // P x M
    if (soft_rain_1d_active_ && rom1d_add_qa_.size() == un) {
        const std::vector<double> cA = rom1d_->softCoefficients(soft_rain_1d_family_a_);
        const std::vector<double> cB = rom1d_->softCoefficients(uncertainty::DistType::UNIFORM);
        const bool corr = rom1d_soft_corr_len_ > 0.0 && rom1d_soft_field_built_;
        const std::vector<double>& qs = soft_rain_1d_has_b_ && !soft_rain_1d_has_a_ ? rom1d_add_qb_ : rom1d_add_qa_;
        if (corr && rom1d_soft_reduced_) {
            const int Ks = rom1d_soft_basis_.n_modes();
            for (int m = 0; m < Ks; ++m) {
                std::vector<double> f(un), k(uM);
                for (std::size_t t = 0; t < un; ++t) f[t] = qs[t] * rom1d_soft_psi_[static_cast<std::size_t>(m) * un + t];
                for (std::size_t i = 0; i < uM; ++i) k[i] = rom1d_soft_a_[i * static_cast<std::size_t>(Ks) + static_cast<std::size_t>(m)];
                q.push_back(std::move(f)); kap.push_back(std::move(k));
            }
        } else if (corr && rom1d_soft_field_.is_spatial()) {
            for (int i = 0; i < M; ++i) {
                std::vector<double> f(un), k(uM, 0.0);
                for (std::size_t t = 0; t < un; ++t) f[t] = qs[t] * rom1d_soft_field_.at(i, static_cast<int>(t));
                k[static_cast<std::size_t>(i)] = 1.0;
                q.push_back(std::move(f)); kap.push_back(std::move(k));
            }
        } else if (soft_rain_1d_has_a_ && soft_rain_1d_has_b_) {
            q.push_back(rom1d_add_qa_); kap.push_back(cA);
            q.push_back(rom1d_add_qb_); kap.push_back(cB);
        } else {
            // Single family: its own coefficients (UNIFORM-only networks use plane B).
            q.push_back(qs); kap.push_back(soft_rain_1d_has_a_ ? cA : cB);
        }
    }
    // Runoff multiplier (built-in 1D RAINFALL) and registered FORCING_MULT
    // columns scale the same source: member i's runoff is rm_i * prod(theta_i).
    if (rom1d_->runoff_pert > 0.0 || !rom1d_fmult_cols_.empty()) {
        std::vector<double> f(un, 0.0), k(uM);
        const auto& f2a = rom1d_->full_to_active;
        for (int sc = 0; sc < ctx_.n_subcatches(); ++sc) {
            const int node = ctx_.subcatches.outlet_node[static_cast<std::size_t>(sc)];
            const int a = (node >= 0 && node < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(node)] : -1;
            if (a >= 0) f[static_cast<std::size_t>(a)] += ctx_.subcatches.runoff[static_cast<std::size_t>(sc)];
        }
        for (std::size_t i = 0; i < uM; ++i) {
            double scale = rom1d_->runoff_mult[i];
            for (const auto& col : rom1d_fmult_cols_) scale *= col[i];
            k[i] = scale - 1.0;
        }
        q.push_back(std::move(f)); kap.push_back(std::move(k));
    }
    for (const auto& col : rom1d_vec_cols_) {
        std::vector<double> f(un), k(uM);
        for (std::size_t a = 0; a < un; ++a)
            f[a] = ctx_.nodes.lat_flow[static_cast<std::size_t>(rom1d_active_map_[a])];
        for (std::size_t i = 0; i < uM; ++i) k[i] = col[i] - 1.0;
        q.push_back(std::move(f)); kap.push_back(std::move(k));
    }

    const int P = static_cast<int>(q.size());
    // L-9: with the stores the planes live on na + slots unknowns (the lists, S and
    // the pinned set of stepRom1dManningPlane); the ROM gets the first na entries.
    // With a store slot the rain planes run on the same system as the Manning plane (slots, ties,
    // unpinned manholes, storage of the store system); the state is cut back to the na active nodes
    // for output. Without a slot they run on the na active nodes with their own lists, storage and
    // the pinned set before the store ties unpin manholes.
    const bool xl = rom1d_l9_ready_ && rom1d_store_slots_ > 0 &&
                    rom1d_store_Sx_.size() == un + static_cast<std::size_t>(rom1d_store_slots_) &&
                    rom1d_pinned_x_.size() == rom1d_store_Sx_.size();
    const int nx = xl ? na + rom1d_store_slots_ : na;
    const auto unx = static_cast<std::size_t>(nx);
    const std::vector<uncertainty::FlowEdge>& lpos = xl ? rom1d_rain_pos_x_ : rom1d_rain_pos_;
    const std::vector<uncertainty::FlowEdge>& lneg = xl ? rom1d_rain_neg_x_ : rom1d_rain_neg_;
    const double* Sx = xl ? rom1d_store_Sx_.data() : rom1d_h18_S_.data();
    const std::vector<char>* pinx = xl ? &rom1d_pinned_x_
                                       : ((rom1d_rain_pinned_.size() == un) ? &rom1d_rain_pinned_ : &rom1d_fs_pinned_);
    auto runSplit = [&](const std::vector<std::vector<double>>& qq, const std::vector<std::vector<double>>& kk) -> int {
        if (!xl) return rom1d_add_split_.step(na, lpos, lneg, Sx, dt, pinx, qq, kk, M);
        std::vector<std::vector<double>> qe = qq;
        for (auto& v : qe) v.resize(unx, 0.0);
        const int npl = rom1d_add_split_.step(nx, lpos, lneg, Sx, dt, pinx, qe, kk, M);
        if (npl > 0) {
            std::vector<double> st(static_cast<std::size_t>(npl) * un);
            for (std::size_t p = 0; p < static_cast<std::size_t>(npl); ++p)
                std::copy_n(rom1d_add_split_.state.begin() + static_cast<std::ptrdiff_t>(p * unx), un,
                            st.begin() + static_cast<std::ptrdiff_t>(p * un));
            rom1d_add_split_.state = std::move(st);
        }
        return npl;
    };
    // The planes handed to the ROM: the rain planes, then the Manning plane (kappa = x_i).
    auto handPlanes = [&](int npl) {
        if (rom1d_man_on_ && rom1d_man_psi_.size() == un && rom1d_man_x_.size() == uM) {
            std::vector<double> st(static_cast<std::size_t>(npl + 1) * un, 0.0);
            std::vector<double> kp(uM * static_cast<std::size_t>(npl + 1), 0.0);
            if (npl > 0) std::copy_n(rom1d_add_state_.begin(), static_cast<std::size_t>(npl) * un, st.begin());
            std::copy(rom1d_man_psi_.begin(), rom1d_man_psi_.end(), st.begin() + static_cast<std::ptrdiff_t>(npl) * static_cast<std::ptrdiff_t>(un));
            for (std::size_t i = 0; i < uM; ++i) {
                for (int p = 0; p < npl; ++p) kp[i * static_cast<std::size_t>(npl + 1) + static_cast<std::size_t>(p)] = rom1d_add_kappa_[i * static_cast<std::size_t>(npl) + static_cast<std::size_t>(p)];
                kp[i * static_cast<std::size_t>(npl + 1) + static_cast<std::size_t>(npl)] = rom1d_man_x_[i];
            }
            rom1d_->setAdditivePlanes(npl + 1, st.data(), kp.data());
        } else if (npl > 0) {
            rom1d_->setAdditivePlanes(npl, rom1d_add_state_.data(), rom1d_add_kappa_.data());
        } else {
            rom1d_->setAdditivePlanes(0, nullptr, nullptr);
        }
    };
    if (P == 0) {
        runSplit(q, kap);
        rom1d_add_np_ = 0;
        rom1d_add_state_.clear();
        rom1d_add_kappa_.clear();
        handPlanes(0);
        rom1d_->setMemberAdditive(nullptr);
        return;
    }

    rom1d_add_edges_ = rom1d_rain_pos_;
    rom1d_add_edges_neg_ = rom1d_rain_neg_;
    // O-14: the planes carry the members' extra VOLUME, not their extra head.
    // Member i's balance is d[V(h + Psi_i) - V(h)]/dt = dq_i - dQ_out,i, whose
    // first-order form is d(S Psi)/dt = -J Psi + dq with S = dV/dh of the main
    // run AT THE TIME, so backward Euler is
    //   (S_new/dt + J) Psi_new = (S_old/dt) Psi_old + dq.
    // Holding Psi across a change of S (S dPsi/dt) books (S_new - S_old) Psi_old
    // of water that no member has: at a pipe crown S jumps between MIN_SURFAREA
    // and half the top-width area of the attached pipes, so every surcharge
    // burst that recedes creates extra water out of nothing. Bellinge 1D smoke,
    // 06:19-06:50 (2026-11-18, PORT_HAMILTONIAN O-14): plane volume 120,000 ->
    // 290,000 ft^3 per unit coefficient while the sources added 31,000 and the
    // Monte Carlo's extra network storage per +20 % rain was 12,000-47,000 ft^3;
    // carried as volume, the plane holds 25,000-60,000.
    // O-16b (docs/uncertainty/O16_PLANE_SINKS.md): every plane is carried in two
    // halves, Psi+ for kappa > 0 and Psi- for kappa < 0, each on its own edge
    // list (one-sided secants of threshold outlets and pumps, d- = 0 for a
    // closed outlet or dry pipe). Where the lists coincide and the halves never
    // differed this is the single-plane channel bit for bit (SignSplitPlanes).
    const int np = runSplit(q, kap);
    rom1d_add_sweeps_ = rom1d_add_split_.sweeps;
    rom1d_add_np_ = np;
    rom1d_add_state_ = rom1d_add_split_.state;
    rom1d_add_kappa_ = rom1d_add_split_.kappa;
    // Plane trace (diagnostic only, PORT_HAMILTONIAN O-14): with
    // OPENSWMM_ADD_DUMP_NODES=name,... and OPENSWMM_PH_DUMP_DIR set, every
    // routing step writes one row per named node to <dir>/plane_trace.csv:
    // main-run head, depth and rim, overflow, pinned flag, storage S, the
    // plane-0 source dq (cfs per unit coefficient), the summed runoff of the
    // node's soft-rain contributions, plane 0's level Psi after the step, and
    // every incident flow-response edge (link, role, q, ju, jd, d). From
    // OPENSWMM_PH_DUMP_T0 (s) on. Unset, nothing changes.
    {
        static std::FILE* pf = nullptr;
        static std::vector<std::pair<int, std::string>> pn;
        static double pt0 = 0.0;
        static bool pinit = false;
        if (!pinit) {
            pinit = true;
            const char* nl = std::getenv("OPENSWMM_ADD_DUMP_NODES");
            const char* dd = std::getenv("OPENSWMM_PH_DUMP_DIR");
            if (nl && *nl && dd && *dd) {
                if (const char* t0 = std::getenv("OPENSWMM_PH_DUMP_T0")) pt0 = std::atof(t0);
                const auto& f2a = rom1d_->full_to_active;
                std::string all(nl), tok;
                for (std::size_t k = 0; k <= all.size(); ++k) {
                    if (k == all.size() || all[k] == ',') {
                        const int full = ctx_.node_names.find(tok);
                        const int a = (full >= 0 && full < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(full)] : -1;
                        if (a >= 0) pn.emplace_back(a, tok);
                        if (tok == "*")
                            for (int b = 0; b < static_cast<int>(rom1d_active_map_.size()); ++b)
                                pn.emplace_back(b, ctx_.node_names.name_of(rom1d_active_map_[static_cast<std::size_t>(b)]));
                        tok.clear();
                    } else tok.push_back(all[k]);
                }
                std::error_code ec;
                std::filesystem::create_directories(dd, ec);
                pf = std::fopen((std::string(dd) + "/plane_trace.csv").c_str(), "w");
                if (pf) std::fprintf(pf, "t_s,node,head,depth,rim,overflow,pinned,S,dq,runoff,psi,psi_neg,edges\n");
            }
        }
        static const double pt1 = std::getenv("OPENSWMM_PH_DUMP_T1") ? std::atof(std::getenv("OPENSWMM_PH_DUMP_T1")) : 1.0e300;
        if (pf && ctx_.current_time >= pt0 && ctx_.current_time <= pt1) {
            for (const auto& [a, name] : pn) {
                const auto ua = static_cast<std::size_t>(a);
                const auto ui = static_cast<std::size_t>(rom1d_active_map_[ua]);
                double ro = 0.0;
                if (ua + 1 < rom1d_soft_off_.size())
                    for (int k = rom1d_soft_off_[ua]; k < rom1d_soft_off_[ua + 1]; ++k) {
                        const int sidx = rom1d_soft_sub_[static_cast<std::size_t>(k)];
                        if (sidx >= 0) ro += ctx_.subcatches.runoff[static_cast<std::size_t>(sidx)];
                    }
                // psi_neg: plane 0's lower half after the O-16b split (= psi before it).
                const double psi_neg = (rom1d_add_np_ == 2 * rom1d_add_split_.n_src && rom1d_add_split_.n_src > 0)
                                           ? rom1d_add_state_[static_cast<std::size_t>(rom1d_add_split_.n_src) * rom1d_active_map_.size() + ua]
                                           : rom1d_add_state_[ua];
                std::fprintf(pf, "%.1f,%s,%.4f,%.4f,%.4f,%.4g,%d,%.4g,%.5g,%.5g,%.5g,%.5g,", ctx_.current_time, name.c_str(),
                             ctx_.nodes.head[ui], ctx_.nodes.depth[ui],
                             ctx_.nodes.invert_elev[ui] + ctx_.nodes.full_depth[ui], ctx_.nodes.overflow[ui],
                             (ua < rom1d_fs_pinned_.size() && rom1d_fs_pinned_[ua]) ? 1 : 0, rom1d_h18_S_[ua],
                             q[0][ua], ro, rom1d_add_state_[ua], psi_neg);
                for (std::size_t ke = 0; ke < rom1d_add_edges_.size(); ++ke) {
                    const auto& e = rom1d_add_edges_[ke];
                    if (e.up != a && e.dn != a) continue;
                    const double dm = ke < rom1d_add_edges_neg_.size() ? rom1d_add_edges_neg_[ke].d : e.d;
                    std::fprintf(pf, "%s%s:q%.4g:u%.4g:d%.4g:k%.4g:m%.4g;", e.up == a ? ">" : "<",
                                 ctx_.link_names.name_of(e.link).c_str(), e.q, e.ju, e.jd, e.d, dm);
                }
                std::fputc('\n', pf);
            }
        }
    }
    // The per-member path reads the planes as handed to the ROM: with the split,
    // 2P planes (each source twice, kappa+ then kappa-), so its linear nodes'
    // plane level is u_i = sum_p kappa+_ip Psi+_p + kappa-_ip Psi-_p.
    if (np == P) {
        stepRom1dStorageMembers(dt, q, kap);
    } else {
        std::vector<std::vector<double>> q2(q), kap2;
        q2.insert(q2.end(), q.begin(), q.end());
        kap2.reserve(static_cast<std::size_t>(np));
        for (int h = 0; h < 2; ++h)
            for (int p = 0; p < P; ++p) {
                std::vector<double> k(uM, 0.0);
                for (std::size_t i = 0; i < uM; ++i) k[i] = rom1d_add_kappa_[i * static_cast<std::size_t>(np) + static_cast<std::size_t>(h * P + p)];
                kap2.push_back(std::move(k));
            }
        stepRom1dStorageMembers(dt, q2, kap2);
    }
    handPlanes(np);
    accumulateRom1dSinks();
}

// O-16 sink counter (diagnostic only): with OPENSWMM_ADD_SINK_REPORT=1, every
// routing step counts, per active node, the members whose unclamped level
// (main run + sum_p kappa_ip Psi_p + per-member correction) lies more than
// 0.05 ft below the invert, and keeps the deepest such depth and the largest
// member deviation above the main run. Printed by end(). Unset, nothing runs.
void SWMMEngine::accumulateRom1dSinks() noexcept {
    static const bool on = [] { const char* e = std::getenv("OPENSWMM_ADD_SINK_REPORT"); return e && *e == '1'; }();
    if (!on || !rom1d_) return;
    const auto un = rom1d_active_map_.size();
    const auto uM = static_cast<std::size_t>(rom1d_->n_ensemble);
    const auto uP = static_cast<std::size_t>(std::max(rom1d_add_np_, 0));
    if (uP == 0 || rom1d_add_state_.size() != uP * un || rom1d_add_kappa_.size() != uM * uP) return;
    if (rom1d_sink_cnt_.size() != un) {
        rom1d_sink_cnt_.assign(un, 0);
        rom1d_sink_min_.assign(un, 0.0);
        rom1d_sink_max_.assign(un, 0.0);
    }
    const bool corr = rom1d_nl_enabled_ && rom1d_corr_.size() == uM * un;
    for (std::size_t a = 0; a < un; ++a) {
        const auto ui = static_cast<std::size_t>(rom1d_active_map_[a]);
        const double d0 = ctx_.nodes.head[ui] - ctx_.nodes.invert_elev[ui];
        for (std::size_t i = 0; i < uM; ++i) {
            double v = corr ? rom1d_corr_[i * un + a] : 0.0;
            for (std::size_t p = 0; p < uP; ++p) v += rom1d_add_kappa_[i * uP + p] * rom1d_add_state_[p * un + a];
            const double d = d0 + v;
            if (d < -0.05) {
                ++rom1d_sink_cnt_[a];
                rom1d_sink_min_[a] = std::min(rom1d_sink_min_[a], d);
            }
            rom1d_sink_max_[a] = std::max(rom1d_sink_max_[a], v);
        }
    }
}

// ============================================================================
// stepRom1dStorageMembers() — per-member stores and ports
// ============================================================================
//
// docs/uncertainty/PH_STORES_AND_PORTS.md (PORT_HAMILTONIAN phase 5). The shared
// planes give member i the extra head kappa_i·Psi everywhere, one straight-line
// slope per link. Behind an outlet that starts at a level (weir crest, flow
// brake, a pipe that ends above the next manhole's water) that slope is zero or
// near zero at the main run's level, so the extra water piles up for the whole
// storm (Bellinge G72R basins, 2026-10-24: 1–3 m bands against 5–13 mm in the
// Monte Carlo).
//
// Here every member takes one implicit step of its own water balance on the
// whole active network (uncertainty::PortGraph): admitted nodes are stores with
// a member-level volume V(h) (SWMM's surface-area function, integrated); every
// link touching one is a monotone port with its own rating
// (uncertainty/RomStorePorts.hpp: structure and pump tables at the member's
// level, free-end and raised-end pipes, dry pipes, rim overflow, the street
// orifice); every other link is the planes' edge. Each link is booked once, so a
// store's level travels upstream through the plane edges' backwater and its
// outflow arrives downstream in the same solve; the correction handed to the
// ROM is C_i = z_i − kappa_i·Psi.
//
// Stability: the ports are monotone and conservative, so the step is an
// M-function — unique, order-preserving, non-expansive in l1 of volume
// differences. The quadratic energy ½ zᵀ S z is NOT monotone for one-way ports
// (weir, free outlet, supercritical pipe, pump: note §2.2), so it is not the
// stability notion here.
// The street pond over a coupled manhole is a store of the same solve (O-3):
// linear volume a_pond·p, joined to the manhole by the orifice two-port
// (RomStorePorts.hpp orificePortFlow), no inner integration.
// Approximations kept: structure ratings hold the downstream node at the main
// run (no member submergence); the pond's own 2D dynamics within the step
// (rain, overland flow) stay with the 2D ROM, the pond store carries only the
// exchange; rim overflow is a loss (no ponding).
namespace {
double conveyance1d(const XSectParams& xs, double y) {
    const double a = xsect::getAofY(xs, y);
    const double r = xsect::getRofY(xs, y);
    return (a > 0.0 && r > 0.0) ? a * std::pow(r, 2.0 / 3.0) : 0.0;
}
}  // namespace

void SWMMEngine::stepRom1dStorageMembers(double dt, const std::vector<std::vector<double>>& q,
                                         const std::vector<std::vector<double>>& kap) noexcept {
    namespace PP = uncertainty::ports;
    using uncertainty::PortGraph;
    const int na = static_cast<int>(rom1d_active_map_.size());
    const auto un = static_cast<std::size_t>(na);
    const int M = rom1d_->n_ensemble;
    const auto uM = static_cast<std::size_t>(M);
    const auto P = q.size();
    const auto& f2a = rom1d_->full_to_active;
    auto act = [&](int full) -> int {
        return (full >= 0 && full < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(full)] : -1;
    };
    if (!rom1d_nl_init_) {
        rom1d_nl_init_ = true;
        rom1d_nl_nodes_.clear();
        // Storage nodes with a structure outlet (weir, orifice, outlet): the
        // candidates whose outflow starts at a level. Pipe outlets are checked
        // every step (a pipe ending above the next node's water, or a dry pipe).
        rom1d_nl_struct_.assign(un, 0);
        for (int j = 0; j < ctx_.n_links(); ++j) {
            const auto uj = static_cast<std::size_t>(j);
            const LinkType t = ctx_.links.type[uj];
            if (t != LinkType::WEIR && t != LinkType::ORIFICE && t != LinkType::OUTLET) continue;
            // The structure's upstream node drains over it; its downstream
            // node only receives (G71F04R sits below a weir, 2026-10-24).
            const int nd = ctx_.links.node1[uj];
            const int a = act(nd);
            if (a >= 0 && ctx_.nodes.type[static_cast<std::size_t>(nd)] == NodeType::STORAGE)
                rom1d_nl_struct_[static_cast<std::size_t>(a)] = 1;
        }
        // ... and storage nodes drained by a pipe whose far end is raised
        // above the node's floor, and the node at that raised end: the
        // raised-end two-port is defined by geometry, so both stores exist from
        // the start (Bellinge G72R83B: the pipe climbs 1.78 m to its end in G72UD11).
        for (int j = 0; j < ctx_.n_links(); ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (ctx_.links.type[uj] != LinkType::CONDUIT) continue;
            for (int end = 0; end < 2; ++end) {
                const int nd = end == 0 ? ctx_.links.node1[uj] : ctx_.links.node2[uj];
                const int far = end == 0 ? ctx_.links.node2[uj] : ctx_.links.node1[uj];
                if (nd < 0 || far < 0 || act(nd) < 0) continue;
                if (ctx_.nodes.type[static_cast<std::size_t>(nd)] != NodeType::STORAGE) continue;
                const double off_far = end == 0 ? ctx_.links.offset2[uj] : ctx_.links.offset1[uj];
                const double z_far = ctx_.nodes.invert_elev[static_cast<std::size_t>(far)] + off_far;
                if (off_far > 0.1 && z_far > ctx_.nodes.invert_elev[static_cast<std::size_t>(nd)] + 0.1) {
                    rom1d_nl_struct_[static_cast<std::size_t>(act(nd))] = 1;
                    if (act(far) >= 0) rom1d_nl_struct_[static_cast<std::size_t>(act(far))] = 1;
                }
            }
        }
        // The admission closure's link table (O-8): conduits are free two-way
        // links, except the raised-end pipes above; pumps and structures are
        // one-way. An end that is not an active node is an outfall (-1).
        rom1d_cl_links_.clear();
        for (int j = 0; j < ctx_.n_links(); ++j) {
            const auto uj = static_cast<std::size_t>(j);
            uncertainty::ClosureLink cl;
            cl.a = act(ctx_.links.node1[uj]);
            cl.b = act(ctx_.links.node2[uj]);
            if (cl.a < 0 && cl.b < 0) continue;
            const LinkType t = ctx_.links.type[uj];
            if (t != LinkType::CONDUIT) {
                cl.kind = uncertainty::ClosureLink::ONE_WAY;
            } else {
                for (int end = 0; end < 2; ++end) {
                    const int nd = end == 0 ? ctx_.links.node1[uj] : ctx_.links.node2[uj];
                    const int far = end == 0 ? ctx_.links.node2[uj] : ctx_.links.node1[uj];
                    if (nd < 0 || far < 0 || act(nd) < 0) continue;
                    if (ctx_.nodes.type[static_cast<std::size_t>(nd)] != NodeType::STORAGE) continue;
                    const double off_far = end == 0 ? ctx_.links.offset2[uj] : ctx_.links.offset1[uj];
                    const double z_far = ctx_.nodes.invert_elev[static_cast<std::size_t>(far)] + off_far;
                    if (off_far > 0.1 && z_far > ctx_.nodes.invert_elev[static_cast<std::size_t>(nd)] + 0.1)
                        cl.kind = uncertainty::ClosureLink::RAISED;
                }
            }
            rom1d_cl_links_.push_back(cl);
        }
        rom1d_cl_count_ = static_cast<std::size_t>(-1);
        rom1d_nl_y_.clear();
        rom1d_corr_.assign(uM * un, 0.0);
        rom1d_mem_z_.clear();
        rom1d_mem_dv_.clear();
        rom1d_mem_np_ = -1;
        rom1d_node_links_.assign(static_cast<std::size_t>(ctx_.n_nodes()), {});
        for (int j = 0; j < ctx_.n_links(); ++j)
            for (int nd : {ctx_.links.node1[static_cast<std::size_t>(j)], ctx_.links.node2[static_cast<std::size_t>(j)]})
                if (nd >= 0 && nd < ctx_.n_nodes()) rom1d_node_links_[static_cast<std::size_t>(nd)].push_back(j);
        rom1d_cp_of_active_.assign(un, -1);
#ifdef OPENSWMM_HAS_2D
        const auto& cps = surface_router_.nodeCouplingPoints();
        for (std::size_t k = 0; k < cps.size(); ++k) {
            const int nd = cps[k].node_idx;
            if (cps[k].is_outfall || cps[k].cell_idx < 0 || act(nd) < 0) continue;
            rom1d_cp_of_active_[static_cast<std::size_t>(act(nd))] = static_cast<int>(k);
        }
#endif
    }
    if (!rom1d_nl_enabled_ || P == 0) { rom1d_->setMemberAdditive(nullptr); return; }

    // Members' shared-plane deviation u_i = Σ_p kappa_ip Psi_p (this step).
    std::vector<double> u(uM * un, 0.0);
    for (std::size_t p = 0; p < P; ++p) {
        const double* psi = &rom1d_add_state_[p * un];
        for (std::size_t i = 0; i < uM; ++i) {
            const double k = (i < kap[p].size()) ? kap[p][i] : 0.0;
            if (k == 0.0) continue;
            double* ui = &u[i * un];
            for (std::size_t t = 0; t < un; ++t) ui[t] += k * psi[t];
        }
    }
    // Member state z^n: the planes restart at zero when their count changes, and so do the members.
    // (The O-16b split doubles the planes handed over without restarting them:
    // the state belongs to the source count.)
    if (rom1d_mem_np_ != rom1d_add_split_.n_src || rom1d_mem_z_.size() != uM * un) {
        rom1d_mem_np_ = rom1d_add_split_.n_src;
        rom1d_mem_z_.assign(uM * un, 0.0);
        rom1d_mem_dv_.clear();
        rom1d_store_W_.clear();
    }
    std::vector<int> nl_of(un, -1);
    for (std::size_t b = 0; b < rom1d_nl_nodes_.size(); ++b) nl_of[static_cast<std::size_t>(rom1d_nl_nodes_[b])] = static_cast<int>(b);
    auto isA = [&](int a) { return a >= 0 && nl_of[static_cast<std::size_t>(a)] >= 0; };
    auto admit = [&](int a) {
        nl_of[static_cast<std::size_t>(a)] = static_cast<int>(rom1d_nl_nodes_.size());
        rom1d_nl_nodes_.push_back(a);
        // Diagnostic (O-8): members that are already below the invert when
        // their node becomes a store carry that deficit into it.
        const auto uf = static_cast<std::size_t>(rom1d_active_map_[static_cast<std::size_t>(a)]);
        const double d0 = ctx_.nodes.head[uf] - ctx_.nodes.invert_elev[uf];
        long below = 0;
        for (std::size_t i = 0; i < uM && (i + 1) * un <= rom1d_mem_z_.size(); ++i)
            if (d0 + rom1d_mem_z_[i * un + static_cast<std::size_t>(a)] < -0.05) ++below;
        if (below > 0) {
            rom1d_pg_admit_below_ += below;
            if (rom1d_pg_admit_below_node_.size() != un) rom1d_pg_admit_below_node_.assign(un, 0);
            rom1d_pg_admit_below_node_[static_cast<std::size_t>(a)] += below;
        }
    };
    // Storage nodes join when an outlet starts at a level: a structure, a pipe
    // that ends above the next node's water, or a pipe the main run leaves
    // dry. A storage node draining through plain flowing pipes stays in the
    // planes: the straight line is right there. Once in, they stay (sticky:
    // swapping a link between its linear and its nonlinear law at z != 0
    // would inject volume). A node with a rule-switched pump is admitted with
    // the pump at the main run's setting ((b1), note §2.5).
    {
        std::vector<char> thr(rom1d_nl_struct_.begin(), rom1d_nl_struct_.end());
        thr.resize(un, 0);
        for (const auto& ed : rom1d_add_edges_) {
            if (ed.up < 0 || ed.link < 0) continue;
            const auto uu = static_cast<std::size_t>(ed.up);
            const int fu = rom1d_active_map_[uu];
            if (ctx_.nodes.type[static_cast<std::size_t>(fu)] != NodeType::STORAGE) continue;
            const auto lj = static_cast<std::size_t>(ed.link);
            if (ctx_.links.type[lj] != LinkType::CONDUIT) continue;
            if (!ed.conduit) {   // a dry pipe below a node that holds water
                if (ctx_.nodes.depth[static_cast<std::size_t>(fu)] > 0.03) thr[uu] = 1;
                continue;
            }
            const int fd = ed.dn >= 0 ? rom1d_active_map_[static_cast<std::size_t>(ed.dn)] : -1;
            if (fd < 0) continue;
            const double off_dn = (ctx_.links.node2[lj] == fd) ? ctx_.links.offset2[lj] : ctx_.links.offset1[lj];
            const double z_end = ctx_.nodes.invert_elev[static_cast<std::size_t>(fd)] + off_dn;
            if (z_end > ctx_.nodes.head[static_cast<std::size_t>(fd)]) thr[uu] = 1;   // pours over a raised end
        }
        for (int a = 0; a < na; ++a)
            if (thr[static_cast<std::size_t>(a)] && nl_of[static_cast<std::size_t>(a)] < 0) admit(a);
    }
    // Coupled manholes join when a member can reach the street, when the
    // street above them holds water, or when they overflow; once in, they stay
    // (ADDITIVE_CHANNEL.md §8).
#ifdef OPENSWMM_HAS_2D
    twoD::SpectralROM* rom2d = surface_router_.rom();
    const bool coupled = rom2d && rom2d->is_ready() && !rom1d_cp_of_active_.empty();
    constexpr double kFt = 0.3048;
    if (coupled) {
        const auto& cps = surface_router_.nodeCouplingPoints();
        const auto& mesh = surface_router_.mesh();
        for (int a = 0; a < na; ++a) {
            const auto ua = static_cast<std::size_t>(a);
            const int k = rom1d_cp_of_active_[ua];
            if (k < 0 || nl_of[ua] >= 0 || static_cast<std::size_t>(k) >= cps.size()) continue;
            const auto full = static_cast<std::size_t>(rom1d_active_map_[ua]);
            const double sig = (ua < rom1d_->q95.size()) ? 0.5 * (rom1d_->q95[ua] - rom1d_->q05[ua]) : 0.0;
            const double z = mesh.tri_cz[static_cast<std::size_t>(cps[static_cast<std::size_t>(k)].cell_idx)];
            const bool near = (ctx_.nodes.head[full] + std::max(sig, 0.0)) * kFt >= z - 0.10 ||
                              rom2d->detCouplingDepth(static_cast<std::size_t>(k)) > 0.01 ||
                              (full < ctx_.nodes.overflow.size() && ctx_.nodes.overflow[full] > 0.0);
            if (near) admit(a);
        }
    }
#endif
    // Admission closure (O-8, uncertainty/RomAdmissionClosure.hpp): a node that
    // exchanges water with the rest only through floored or one-way ports (a
    // line into an admitted store, a raised end, a pump, a structure) has no
    // linear path to an outfall, so a member's deficit there can only go below
    // its invert; it becomes a store with a floor, recursively. Sticky, like
    // every admission; re-run whenever the admitted set grew.
    static const bool closure_off = [] { const char* e = std::getenv("OPENSWMM_PH_NO_CLOSURE"); return e && *e == '1'; }();   // diagnostic A/B only
    if (!closure_off && rom1d_nl_nodes_.size() != rom1d_cl_count_) {
        std::vector<char> adm(un, 0);
        for (int a : rom1d_nl_nodes_) adm[static_cast<std::size_t>(a)] = 1;
        const auto add = uncertainty::admissionClosure(na, rom1d_cl_links_, adm);
        for (int a : add) admit(a);
        rom1d_cl_added_ += static_cast<long>(add.size());
        rom1d_cl_count_ = rom1d_nl_nodes_.size();
    }
    // No admitted node: F is the plane system scaled by kappa_i, so C = 0
    // exactly (bit-identical to per-member off).
    if (rom1d_nl_nodes_.empty()) { rom1d_mem_z_ = u; rom1d_pg_S_prev_ = rom1d_h18_S_; rom1d_->setMemberAdditive(nullptr); return; }
    const auto nb = rom1d_nl_nodes_.size();
    const auto& nodes = ctx_.nodes;
    const auto& links = ctx_.links;
    auto fullOf = [&](int a) { return rom1d_active_map_[static_cast<std::size_t>(a)]; };
    auto offAt = [&](std::size_t lj, int full) { return links.node1[lj] == full ? links.offset1[lj] : links.offset2[lj]; };
    auto otherEnd = [&](std::size_t lj, int full) { return links.node1[lj] == full ? links.node2[lj] : links.node1[lj]; };

    // ---- the port graph of this step (shared by members) ----
    PortGraph& g = rom1d_pg_;
    g.resize(na);
    g.dt = dt;
    for (std::size_t t = 0; t < un; ++t) {
        g.S[t] = std::max(rom1d_h18_S_[t], 1.0e-6);
        g.pinned[t] = (t < rom1d_fs_pinned_.size() && rom1d_fs_pinned_[t] && nl_of[t] < 0) ? 1 : 0;
        g.level[t] = ctx_.nodes.head[static_cast<std::size_t>(rom1d_active_map_[t])];   // main-run level h* (ft): the fp floor's scale
    }
    // Level range the members span at node a (the rating tables' half-range).
    auto spanAt = [&](int a) {
        double ymax = 0.0;
        if (a >= 0)
            for (std::size_t i = 0; i < uM; ++i)
                ymax = std::max({ymax, std::fabs(rom1d_mem_z_[i * un + static_cast<std::size_t>(a)]),
                                 std::fabs(u[i * un + static_cast<std::size_t>(a)])});
        return std::max(0.1, 2.0 * ymax + 0.1);
    };
    // Stores. A member's water at an admitted node is V(d*) + dV: one absolute
    // volume curve V(depth) = ∫ A, A = node surface area + ½·top width·length
    // of attached conduits (SWMM's surface-area rule at the member's level),
    // floored at MIN_SURFAREA, so "a member's water >= 0" is exactly "its level
    // >= the invert", which is what the ports' dry factors hold.
    // The main run's own volume change over a step, V(d*_new) − V(d*_old), is
    // not exactly dt × its net inflow through the links the ports are anchored
    // on (the dynamic-wave level carries the conduits' own storage, lagged
    // areas, flap/surcharge weir terms). The unaccounted change m belongs to the
    // storage function: it is shared by every member in proportion to its water,
    // i.e. dV is carried scaled by s = (V(d*_new) − dt·net*) / V(d*_old) = 1 + m/V(d*_old),
    // on a loss AND on a gain (O-15). The earlier rule clamped s ≤ 1: a loss shrank
    // every deviation, a gain left it, so an alternating mismatch ratcheted the
    // band narrower (G72UD11: product 0.51 over 526 loss / 317 gain steps). With
    // s on both sides the product over a cycle that returns the main run's water
    // is exactly 1 (loss m then gain m: (W−m)/W · W/(W−m)). Measured against the
    // additive alternative (dV unchanged, mismatch added to every member alike):
    // the raised-end basin gate R falls 0.952 → 0.624, so the proportional share
    // stays. A member cannot hold negative water: the carried dV is bounded below
    // by −V(d*_new) (carryStoreVolume; monotone, zero stays zero). s is 1 while the
    // main run's water is below the dry threshold, where V(d*_old) is not a divisor.
    std::vector<double> d_eff(un, std::numeric_limits<double>::quiet_NaN());
    std::vector<double> store_sc(nb, 1.0);
    std::vector<double> store_floor(nb, 0.0);   // lower bound of the carried dV: minus the main run's water after the step
    rom1d_pg_wold_.assign(nb, 0.0);
    {
        const int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx_.options.flow_units));
        const double s_min = romMinSurfAreaFt2(ctx_.options);
        const std::size_t nW = rom1d_store_W_.size();
        for (std::size_t b = 0; b < nb; ++b) {
            const int a = rom1d_nl_nodes_[b];
            const int fu = fullOf(a);
            const auto ufu = static_cast<std::size_t>(fu);
            auto area = [&](double depth) {
                double ar = std::max(node::getSurfArea(nodes, fu, std::max(depth, 0.0), &ctx_.tables, unit_sys, &ctx_.node_subtypes), 0.0);
                for (int j : rom1d_node_links_[ufu]) {
                    const auto uj = static_cast<std::size_t>(j);
                    if (links.type[uj] != LinkType::CONDUIT || uj >= xsp_cache_.size()) continue;
                    const int crow = ctx_.link_subtypes.conduit_row(j);
                    if (crow < 0) continue;
                    const auto ucr = static_cast<std::size_t>(crow);
                    const XSectParams& xs = xsp_cache_[uj];
                    const double y = std::clamp(depth - offAt(uj, fu), 0.0, xs.y_full > 0.0 ? xs.y_full : 0.0);
                    double L = ctx_.link_subtypes.conduits.mod_length[ucr];
                    if (!(L > 0.0)) L = ctx_.link_subtypes.conduits.length[ucr];
                    const int nbar = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
                    const double w = xsect::getWofY(xs, y);
                    if (w > 0.0) ar += 0.5 * w * L * nbar;
                }
                return std::max(ar, s_min);
            };
            // Absolute curve on a uniform depth grid from the invert, past the rim.
            const double d_star = std::max(nodes.head[ufu] - nodes.invert_elev[ufu], 0.0);
            const double top = std::max({nodes.full_depth[ufu] + std::max(nodes.sur_depth[ufu], 0.0), d_star, 1.0}) + 2.0 * spanAt(a);
            constexpr int G = 128;
            const double hd = top / G;
            std::vector<double> Vg(G + 1, 0.0), Ag(G + 1);
            for (int m = 0; m <= G; ++m) Ag[static_cast<std::size_t>(m)] = area(m * hd);
            for (int m = 1; m <= G; ++m)
                Vg[static_cast<std::size_t>(m)] = Vg[static_cast<std::size_t>(m) - 1] + 0.5 * (Ag[static_cast<std::size_t>(m)] + Ag[static_cast<std::size_t>(m) - 1]) * hd;
            auto Vabs = [Vg, Ag, hd](double d, double* ar) {
                if (d <= 0.0) { if (ar) *ar = Ag[0]; return Ag[0] * d; }   // below the invert: the floor area (negative water)
                const double x = d / hd;
                const auto k = std::min(static_cast<std::size_t>(x), Vg.size() - 2);
                const double slope = (Vg[k + 1] - Vg[k]) / hd;
                if (ar) *ar = slope;
                return Vg[k] + slope * (d - static_cast<double>(k) * hd);
            };
            const double Wnew = Vabs(d_star, nullptr);
            if (b < nW) {
                rom1d_pg_wold_[b] = rom1d_store_W_[b];
                double net = ufu < nodes.lat_flow.size() ? nodes.lat_flow[ufu] : 0.0;
                for (int j : rom1d_node_links_[ufu]) {
                    const auto uj = static_cast<std::size_t>(j);
                    if (links.node2[uj] == fu) net += links.flow[uj];
                    if (links.node1[uj] == fu) net -= links.flow[uj];
                }
                if (ufu < nodes.overflow.size()) net -= std::max(nodes.overflow[ufu], 0.0);
                store_sc[b] = PP::storeCarryScale(rom1d_store_W_[b], Wnew - dt * net, Ag[0] * PP::kDeltaDry);
                rom1d_pg_rescale_max_ = std::max(rom1d_pg_rescale_max_, std::fabs(store_sc[b] - 1.0));
                rom1d_store_W_[b] = Wnew;
            } else {
                rom1d_store_W_.push_back(Wnew);
            }
            store_floor[b] = -std::max(Wnew, 0.0);
            const double de = d_star;
            if (b >= nW) rom1d_pg_wold_[b] = Wnew;
            d_eff[static_cast<std::size_t>(a)] = de;
            const double V0 = Vabs(de, nullptr);
            PortGraph::Store st;
            st.dV = [Vabs, de, V0](double z, double* ar) {
                const double v = Vabs(de + z, ar);
                return z == 0.0 ? 0.0 : v - V0;
            };
            g.store_of[static_cast<std::size_t>(a)] = static_cast<int>(b);
            g.stores.push_back(std::move(st));
        }
    }
    // Newly admitted stores start from the member's present level.
    for (std::size_t b = rom1d_mem_dv_.size() / std::max<std::size_t>(uM, 1); b < nb; ++b) {
        const auto a = static_cast<std::size_t>(rom1d_nl_nodes_[b]);
        for (std::size_t i = 0; i < uM; ++i) rom1d_mem_dv_.push_back(g.stores[b].dV(rom1d_mem_z_[i * un + a], nullptr));
    }
    // Main-run depth at an active node, for the dry factor a member's outflow
    // from a store carries (the accounted depth d_eff at a store).
    auto depthAt = [&](int a) {
        if (a < 0) return 0.0;
        if (std::isfinite(d_eff[static_cast<std::size_t>(a)])) return d_eff[static_cast<std::size_t>(a)];
        const auto uf = static_cast<std::size_t>(fullOf(a));
        return nodes.head[uf] - nodes.invert_elev[uf];
    };
    // Monotone envelope of a conduit's conveyance A·R^(2/3) (circular falls above ≈0.94 D).
    struct KEnv {
        const XSectParams* xs = nullptr;
        double yfull = 0.0, dy = 0.0;
        std::vector<double> km;
        double eval(double y) const {
            if (!xs || !(yfull > 0.0) || km.empty()) return 0.0;
            y = std::clamp(y, 0.0, yfull);
            const auto m = std::min(static_cast<std::size_t>(y / dy), km.size() - 1);
            return std::max(conveyance1d(*xs, y), km[m]);
        }
    };
    auto kenv = [&](std::size_t lj) {
        KEnv e;
        if (lj >= xsp_cache_.size()) return e;
        e.xs = &xsp_cache_[lj];
        e.yfull = e.xs->y_full;
        if (!(e.yfull > 0.0)) return e;
        constexpr int G = 64;
        e.dy = e.yfull / G;
        e.km.resize(G + 1);
        double run = 0.0;
        for (int m = 0; m <= G; ++m) { run = std::max(run, conveyance1d(*e.xs, m * e.dy)); e.km[static_cast<std::size_t>(m)] = run; }
        return e;
    };
    // The bound every conduit law carries in a member (RomStorePorts.hpp HeadBound, O-13):
    // no flow against the member's own head. fu/fd: full node indices of the main-run
    // up and down ends; q_star: the main run's flow up -> dn.
    auto headBound = [&](int j, int fu, int fd, double q_star) {
        const auto uj = static_cast<std::size_t>(j);
        const int crow = ctx_.link_subtypes.conduit_row(j);
        if (crow < 0 || fu < 0 || fd < 0 || uj >= xsp_cache_.size()) return PP::HeadBound{};
        const auto ucr = static_cast<std::size_t>(crow);
        const double n = ctx_.link_subtypes.conduits.roughness[ucr];
        const double Lc = ctx_.link_subtypes.conduits.length[ucr];
        const int nbar = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
        const KEnv K = kenv(uj);
        if (!(n > 0.0 && Lc > 0.0) || K.km.empty()) return PP::HeadBound{};
        const double Kf = constants::PHI / n * K.km.back() * nbar / std::sqrt(Lc);
        const double z_end = nodes.invert_elev[static_cast<std::size_t>(fd)] + offAt(uj, fd);
        return PP::HeadBound::make(Kf, q_star, nodes.head[static_cast<std::size_t>(fu)], nodes.head[static_cast<std::size_t>(fd)], z_end);
    };
    std::vector<char> is_port(static_cast<std::size_t>(ctx_.n_links()), 0), has_edge(is_port.size(), 0);
    for (const auto& ed : rom1d_add_edges_) if (ed.link >= 0) has_edge[static_cast<std::size_t>(ed.link)] = 1;
    // One-way rated port: a table of the rating at the member's level (the
    // downstream node held at the main run), made monotone, anchored on the
    // main run's actual flow.
    auto addRatedPort = [&](int j, int fu, int fd, double q_star, PP::RatingTable T, double d_star) {
        if (act(fu) < 0) return false;
        T.makeMonotone();
        if (T.raised > 0 && std::find(rom1d_pg_envelope_links_.begin(), rom1d_pg_envelope_links_.end(), j) == rom1d_pg_envelope_links_.end())
            rom1d_pg_envelope_links_.push_back(j);
        const double T0 = T.eval(0.0) * PP::ramp(d_star);
        PortGraph::Port p;
        p.up = act(fu);
        p.dn = act(fd);
        p.dq = [T, T0, q_star, d_star](int, double zu, double) {
            if (zu == 0.0) return 0.0;
            return PP::anchoredRatedFlow(T.eval(zu) * PP::ramp(d_star + zu), T0, q_star, d_star, zu) - q_star;
        };
        g.ports.push_back(std::move(p));
        is_port[static_cast<std::size_t>(j)] = 1;
        return true;
    };
    auto tableOffsets = [&](int a, double d_star) {
        std::vector<double> y = PP::clusteredOffsets(spanAt(a), 17);
        if (-d_star < y.front()) y.insert(y.begin(), -d_star);   // reach down to the dry level
        return y;
    };
    auto structurePort = [&](int j, int fu) {
        const auto uj = static_cast<std::size_t>(j);
        const double sgn = (fu == links.node1[uj]) ? 1.0 : -1.0;
        const double d_star = std::max(nodes.head[static_cast<std::size_t>(fu)] - nodes.invert_elev[static_cast<std::size_t>(fu)], 0.0);
        PP::RatingTable T;
        T.y = tableOffsets(act(fu), d_star);
        for (double y : T.y) {
            const double qq = hydstruct_.flowAtShiftedDepth(ctx_, j, fu, y);
            if (!std::isfinite(qq)) return false;
            T.q.push_back(std::max(sgn * qq, 0.0));
        }
        return addRatedPort(j, fu, otherEnd(uj, fu), std::max(sgn * links.flow[uj], 0.0), std::move(T), d_star);
    };
    // A pump at the main run's setting, curve at the member's depth ((b1)).
    auto pumpPort = [&](int j) {
        const auto uj = static_cast<std::size_t>(j);
        const int fu = links.node1[uj];
        if (fu < 0) return false;
        const double d_star = std::max(nodes.head[static_cast<std::size_t>(fu)] - nodes.invert_elev[static_cast<std::size_t>(fu)], 0.0);
        if (!std::isfinite(hydstruct_.pumpFlowAtDepth(ctx_, j, d_star))) return false;   // volume/head/ideal: plane line
        PP::RatingTable T;
        T.y = tableOffsets(act(fu), d_star);
        for (double y : T.y) T.q.push_back(hydstruct_.pumpFlowAtDepth(ctx_, j, std::max(d_star + y, 0.0)));
        return addRatedPort(j, fu, links.node2[uj], std::max(links.flow[uj], 0.0), std::move(T), d_star);
    };
    // Raised-end pipe (note §1.3): full-pipe friction between the two sides'
    // controlling levels, two-way, positive B -> F.
    auto raisedPort = [&](int j, int fB, int fF) {
        const auto uj = static_cast<std::size_t>(j);
        const int crow = ctx_.link_subtypes.conduit_row(j);
        if (crow < 0 || uj >= xsp_cache_.size() || act(fB) < 0) return false;
        const auto ucr = static_cast<std::size_t>(crow);
        const double n = ctx_.link_subtypes.conduits.roughness[ucr];
        const double Lc = ctx_.link_subtypes.conduits.length[ucr];
        const XSectParams& xs = xsp_cache_[uj];
        const double Af = xsect::getAofY(xs, xs.y_full), Rf = xsect::getRofY(xs, xs.y_full);
        const int nbar = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
        if (!(n > 0.0 && Lc > 0.0 && Af > 0.0 && Rf > 0.0)) return false;
        const double K = constants::PHI / n * Af * std::pow(Rf, 2.0 / 3.0) * nbar / std::sqrt(Lc);
        const double zB = nodes.invert_elev[static_cast<std::size_t>(fB)] + offAt(uj, fB);
        const double zF = nodes.invert_elev[static_cast<std::size_t>(fF)] + offAt(uj, fF);
        const double hB = nodes.head[static_cast<std::size_t>(fB)], hF = nodes.head[static_cast<std::size_t>(fF)];
        const double q0 = PP::raisedEndFlow(K, hB, zB, hF, zF);
        // The main run's own flow B -> F, which the law at h* need not match.
        const double q_star = (links.node1[uj] == fB ? 1.0 : -1.0) * links.flow[uj];
        const double dB = depthAt(act(fB)), dF = depthAt(act(fF));
        // Both ends carry their own floor, admitted or not (O-6, as for the floored lines below).
        const bool flB = act(fB) >= 0, flF = act(fF) >= 0;
        PortGraph::Port p;
        p.up = act(fB);
        p.dn = act(fF);
        p.dq = [=](int, double zu, double zd) {
            if (zu == 0.0 && zd == 0.0) return 0.0;
            const double qm = q_star + PP::raisedEndFlow(K, hB + zu, zB, hF + zd, zF) - q0;
            return PP::flooredFlow(qm, flB ? PP::dryFactor(dB, zu) : 1.0, flF ? PP::dryFactor(dF, zd) : 1.0) - q_star;
        };
        g.ports.push_back(std::move(p));
        is_port[uj] = 1;
        return true;
    };
    // A dry pipe: normal-flow rating at the member's depth over its upstream end, one-way downhill.
    auto dryPort = [&](const uncertainty::FlowEdge& e) {
        const auto uj = static_cast<std::size_t>(e.link);
        const int crow = ctx_.link_subtypes.conduit_row(e.link);
        if (crow < 0 || uj >= xsp_cache_.size()) return false;
        const auto ucr = static_cast<std::size_t>(crow);
        const double S0 = ctx_.link_subtypes.conduits.slope[ucr];
        const double n = ctx_.link_subtypes.conduits.roughness[ucr];
        const int nbar = std::max(ctx_.link_subtypes.conduits.barrels[ucr], 1);
        if (!(n > 0.0) || !(std::fabs(S0) > 1.0e-6)) return false;
        const int fu = fullOf(e.up);
        const double y0 = nodes.head[static_cast<std::size_t>(fu)] - (nodes.invert_elev[static_cast<std::size_t>(fu)] + offAt(uj, fu));
        const double coef = constants::PHI / n * std::sqrt(std::fabs(S0)) * nbar;
        const KEnv K = kenv(uj);
        auto Qn = [K, coef](double y) { return y > 0.0 ? coef * K.eval(y) : 0.0; };
        const double T0 = Qn(y0), q_star = std::fabs(links.flow[uj]), d_star = std::max(y0, 0.0);
        const PP::HeadBound hb = headBound(e.link, fu, otherEnd(uj, fu), q_star);
        PortGraph::Port p;
        p.up = e.up;
        p.dn = act(otherEnd(uj, fu));
        p.dq = [=](int, double zu, double zd) {
            if (zu == 0.0 && zd == 0.0) return 0.0;
            return hb.apply(PP::anchoredRatedFlow(Qn(y0 + zu), T0, q_star, d_star, zu), zu, zd) - q_star;
        };
        g.ports.push_back(std::move(p));
        is_port[uj] = 1;
        return true;
    };
    // A flowing pipe with a free end: q0·K(y_up)/K(y0)·s(H)/s(H0), H the head
    // over the higher of the downstream water and the pipe's downstream end.
    // A drowned end (or a head below δ0) keeps the plane's straight line.
    auto conduitPort = [&](const uncertainty::FlowEdge& e) {
        const auto uj = static_cast<std::size_t>(e.link);
        const int fu = fullOf(e.up), fd = otherEnd(uj, fu);
        if (fd < 0) return false;
        const double off_dn = offAt(uj, fd);
        const double z_end = nodes.invert_elev[static_cast<std::size_t>(fd)] + off_dn;
        const double hu = nodes.head[static_cast<std::size_t>(fu)], hd = nodes.head[static_cast<std::size_t>(fd)];
        const bool free_end = hd < z_end;
        const double y0 = hu - (nodes.invert_elev[static_cast<std::size_t>(fu)] + offAt(uj, fu));
        const KEnv K = kenv(uj);
        const double K0 = K.eval(y0), H0 = hu - std::max(hd, z_end);
        const bool use_dn = uj < rom1d_fs_relay_.size() ? rom1d_fs_relay_[uj] >= 0.5 : true;
        if (e.q > 0.0 && K0 > 0.0 && free_end && H0 > PP::kDelta0) {
            const double q0 = e.q;
            const PP::HeadBound hb = headBound(e.link, fu, fd, q0);
            PortGraph::Port p;
            p.up = e.up;
            p.dn = act(fd);
            p.dq = [=](int, double zu, double zd) {
                if (zu == 0.0 && zd == 0.0) return 0.0;
                const double H = hu + zu - std::max(hd + zd, z_end);
                return hb.apply(PP::freeEndFlow(q0, K.eval(y0 + zu), K0, H, H0, use_dn), zu, zd) - q0;
            };
            g.ports.push_back(std::move(p));
            is_port[uj] = 1;
            return true;
        }
        if (free_end && off_dn > 0.1) return raisedPort(e.link, fu, fd);   // no usable flow, raised far end
        return false;
    };
    // Raised-end geometry first: a storage node whose pipe's far end is raised.
    for (int b = 0; b < static_cast<int>(nb); ++b) {
        const int nd = fullOf(rom1d_nl_nodes_[static_cast<std::size_t>(b)]);
        if (nodes.type[static_cast<std::size_t>(nd)] != NodeType::STORAGE) continue;
        for (int j : rom1d_node_links_[static_cast<std::size_t>(nd)]) {
            const auto uj = static_cast<std::size_t>(j);
            if (links.type[uj] != LinkType::CONDUIT || is_port[uj]) continue;
            const int far = otherEnd(uj, nd);
            if (far < 0) continue;
            const double off_far = offAt(uj, far);
            const double z_far = nodes.invert_elev[static_cast<std::size_t>(far)] + off_far;
            if (off_far > 0.1 && z_far > nodes.invert_elev[static_cast<std::size_t>(nd)] + 0.1) raisedPort(j, nd, far);
        }
    }
    // Plane edges touching an admitted node become ports where their law is nonlinear.
    for (const auto& ed : rom1d_add_edges_) {
        if (ed.link < 0 || is_port[static_cast<std::size_t>(ed.link)] || !(isA(ed.up) || isA(ed.dn))) continue;
        const LinkType t = links.type[static_cast<std::size_t>(ed.link)];
        if (t == LinkType::CONDUIT) { if (!ed.conduit) dryPort(ed); else conduitPort(ed); }
        else if (t == LinkType::PUMP) pumpPort(ed.link);
        else structurePort(ed.link, fullOf(ed.up));
    }
    // One-way structures and pumps (O-9): a weir, orifice, outlet or pump
    // passes water only in its own direction, and its plane line
    // q* + d·z_up runs backwards once a member's deficit exceeds q*/d: the
    // structure would pull water out of the node it drains into (Bellinge
    // G80F13P's pump behind the outlet from G80F310). So every one with an end
    // that is already an unknown of the member graph (an admitted node, or the
    // end of a port above) is a port itself, with the monotone rating floored at
    // zero. The loop repeats while it adds ports (each makes its far end an
    // unknown); a link is a port or a plane edge, never both.
    std::vector<char> nclass(un, 0);
    auto markEnds = [&]() {
        for (std::size_t a = 0; a < un; ++a)
            if (isA(static_cast<int>(a))) nclass[a] = 1;
        for (const auto& pt : g.ports) {
            if (pt.up >= 0 && pt.up < na) nclass[static_cast<std::size_t>(pt.up)] = 1;
            if (pt.dn >= 0 && pt.dn < na) nclass[static_cast<std::size_t>(pt.dn)] = 1;
        }
    };
    auto isUnknown = [&](int a) { return a >= 0 && a < na && nclass[static_cast<std::size_t>(a)]; };
    for (bool grew = true; grew;) {
        grew = false;
        markEnds();
        for (const auto& ed : rom1d_add_edges_) {
            if (ed.link < 0 || is_port[static_cast<std::size_t>(ed.link)]) continue;
            const LinkType t = links.type[static_cast<std::size_t>(ed.link)];
            if (t == LinkType::CONDUIT || !(isUnknown(ed.up) || isUnknown(ed.dn))) continue;
            grew |= (t == LinkType::PUMP) ? pumpPort(ed.link) : structurePort(ed.link, fullOf(ed.up));
        }
    }
    // Structures and pumps the main run leaves without an edge (closed), so a
    // member that rises over them can still spill (Bellinge G71F68Y, 2026-10-24).
    for (int j = 0; j < ctx_.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (is_port[uj] || has_edge[uj]) continue;
        const LinkType t = links.type[uj];
        if (t != LinkType::WEIR && t != LinkType::ORIFICE && t != LinkType::OUTLET && t != LinkType::PUMP) continue;
        const int n1 = links.node1[uj];
        if (act(n1) < 0 || !(isA(act(n1)) || isA(act(links.node2[uj])))) continue;
        if (t == LinkType::PUMP) pumpPort(j); else structurePort(j, n1);
    }
    // The remaining plane edges keep their straight line; one touching an
    // admitted node becomes a port limited by the dry factor of the end the
    // water leaves (a drowned pipe out of an empty member cannot keep draining
    // it: Bellinge 1D smoke, 2026-11-01, members 3,600 ft below G72R83B's invert
    // before this). Both ends carry their floor, admitted or not (O-6): a node
    // that drains only through such a port into an empty admitted store had none,
    // and the line q* + ju·z_up + jd·z_dn pulled it toward the store's deficit
    // (Bellinge G71F06R_ovl -> the empty wet well G71F68Y, members 95–117 ft
    // below the main run, 2026-11-04; residual 1e4 cfs at the storm peak).
    const bool neg_aligned = rom1d_add_edges_neg_.size() == rom1d_add_edges_.size();
    for (std::size_t ke = 0; ke < rom1d_add_edges_.size(); ++ke) {
        const auto& ed = rom1d_add_edges_[ke];
        if (ed.link >= 0 && is_port[static_cast<std::size_t>(ed.link)]) continue;
        const bool fu = isA(ed.up), fd = isA(ed.dn);
        // O-16b: a one-way edge's line is d+ for a member above the main run and
        // d- below it (aligned lists). In the member graph's linear part the
        // planes' edge is the + half's: those nodes ride the planes anyway.
        if (!fu && !fd) { g.edges.push_back(ed); continue; }
        const bool gu = ed.up >= 0, gd = ed.dn >= 0;
        const double q_star = ed.conduit ? ed.q : std::fabs(links.flow[static_cast<std::size_t>(ed.link)]);
        const double ju_p = ed.conduit ? ed.ju : ed.d, jd = ed.conduit ? ed.jd : 0.0;
        const double ju_m = ed.conduit ? ed.ju : (neg_aligned ? rom1d_add_edges_neg_[ke].d : ed.d);
        const double dU = depthAt(ed.up), dD = depthAt(ed.dn);
        const bool one_way = !ed.conduit;   // structure, pump or dry pipe the tables above did not take: never backwards (O-9)
        const bool is_conduit = ed.link >= 0 && links.type[static_cast<std::size_t>(ed.link)] == LinkType::CONDUIT;
        const PP::HeadBound hb = is_conduit ? headBound(ed.link, fullOf(ed.up), ed.dn >= 0 ? fullOf(ed.dn) : otherEnd(static_cast<std::size_t>(ed.link), fullOf(ed.up)), q_star)
                                            : PP::HeadBound{};
        PortGraph::Port p;
        p.up = ed.up;
        p.dn = ed.dn;
        p.dq = [=](int, double zu, double zd) {
            if (zu == 0.0 && zd == 0.0) return 0.0;
            double qm = hb.apply(q_star + (zu >= 0.0 ? ju_p : ju_m) * zu + jd * zd, zu, zd);
            if (one_way) qm = std::max(qm, 0.0);
            return PP::flooredFlow(qm, gu ? PP::dryFactor(dU, zu) : 1.0, gd ? PP::dryFactor(dD, zd) : 1.0) - q_star;
        };
        g.ports.push_back(std::move(p));
    }
    // Rim overflow out of every admitted node: the main run's own spill plus a
    // stiff loss above it (no ponding), so the rim is a port, not a clamp.
    for (std::size_t b = 0; b < nb; ++b) {
        const int a = rom1d_nl_nodes_[b];
        const auto ufu = static_cast<std::size_t>(fullOf(a));
        if (!(nodes.full_depth[ufu] > 0.0)) continue;
        const double z_rim = nodes.invert_elev[ufu] + nodes.full_depth[ufu] + std::max(nodes.sur_depth[ufu], 0.0) - nodes.head[ufu];
        const double q_ovf = ufu < nodes.overflow.size() ? std::max(nodes.overflow[ufu], 0.0) : 0.0;
        const double k = 100.0 * g.S[static_cast<std::size_t>(a)] / dt;
        PortGraph::Port p;
        p.up = a;
        p.dn = -1;
        p.dq = [=](int, double zu, double) { return zu == 0.0 ? 0.0 : PP::overflowFlow(q_ovf, k, z_rim, zu) - q_ovf; };
        g.ports.push_back(std::move(p));
    }
    // A member's negative extra inflow at a store is a sink limited by the
    // member's water, like every outlet: the planes' source (soft rain c·CV·E,
    // E up to 3) can ask a dry member for more than its runoff (Bellinge 1D
    // smoke, 2026-11-01: G72R83B members 170 ft below the invert with zero
    // residual). The port returns what the sink cannot take: |b|·(g − 1) <= 0.
    std::vector<double> b_all(uM * nb, 0.0);
    for (std::size_t i = 0; i < uM; ++i)
        for (std::size_t b = 0; b < nb; ++b) {
            const auto a = static_cast<std::size_t>(rom1d_nl_nodes_[b]);
            double bt = 0.0;
            for (std::size_t p = 0; p < P; ++p) bt += (i < kap[p].size() ? kap[p][i] : 0.0) * q[p][a];
            b_all[b * uM + i] = bt;
        }
    for (std::size_t b = 0; b < nb; ++b) {
        const int a = rom1d_nl_nodes_[b];
        bool any_neg = false;
        for (std::size_t i = 0; i < uM && !any_neg; ++i) any_neg = b_all[b * uM + i] < 0.0;
        if (!any_neg) continue;
        std::vector<double> bneg(uM);
        for (std::size_t i = 0; i < uM; ++i) bneg[i] = std::max(-b_all[b * uM + i], 0.0);
        const double dA = depthAt(a);
        PortGraph::Port p;
        p.up = a;
        p.dn = -1;
        p.dq = [bneg, dA](int i, double zu, double) {
            const double s = bneg[static_cast<std::size_t>(i)];
            return s > 0.0 ? s * (PP::dryFactor(dA, zu) - 1.0) : 0.0;
        };
        g.ports.push_back(std::move(p));
    }
    // Street exchange at coupled manholes (O-3, O-10): the member's street pond
    // is a store of the 2D ROM's footprint (volume a_pond·p, its unknown the
    // pond depth's deviation from the main run's) joined to the manhole by the
    // orifice two-port. Its only port in the step is that orifice, so its level
    // is a scalar function of the manhole's and it is eliminated here: ONE
    // composite port manhole -> street whose law solves the pond's own
    // backward-Euler equation (PondOrificePort::compositeFlow). The pond's start
    // level per member is the 2D ROM's member depth at the coupling cell; its
    // volume change is the exchange, booked by the 2D ROM
    // (addExternalCouplingVolume, summed over the routing steps of its sync
    // batch, then held per cell in its coupling residual).
    constexpr double kCfsPerCms = 1.0 / (0.3048 * 0.3048 * 0.3048);
    struct Pond { int cp = -1; std::size_t port = 0, slot = 0; double p_det_ft = 0.0; };
    std::vector<Pond> ponds;
    std::vector<double> pond_zp(nb * uM, 0.0);   // per pond slot × member: the pond's level deviation at the start of the step
#ifdef OPENSWMM_HAS_2D
    std::vector<double> ext_vol;
    if (coupled) {
        constexpr double kTwoG = 2.0 * 9.80665;
        const double d0_m = PP::kDelta0 * kFt;   // the regularisation length in the law's unit (m)
        ext_vol.assign(surface_router_.nodeCouplingPoints().size() * uM, std::numeric_limits<double>::quiet_NaN());
        for (std::size_t b = 0; b < nb; ++b) {
            const int a = rom1d_nl_nodes_[b];
            const int kcp = rom1d_cp_of_active_[static_cast<std::size_t>(a)];
            if (kcp < 0) continue;
            const auto& cp = surface_router_.nodeCouplingPoints()[static_cast<std::size_t>(kcp)];
            const double c_or = cp.cd * cp.area;
            const double z_or = surface_router_.mesh().tri_cz[static_cast<std::size_t>(cp.cell_idx)];
            const double a_pond = rom2d->pondArea(static_cast<std::size_t>(kcp));
            const double p_det = rom2d->detCouplingDepth(static_cast<std::size_t>(kcp));
            if (!(a_pond > 0.0) || p_det < 0.0 || !(c_or > 0.0)) continue;
            Pond pd;
            pd.cp = kcp;
            pd.p_det_ft = p_det / kFt;
            pd.slot = ponds.size();
            std::vector<double> cd_mem(uM);
            for (std::size_t i = 0; i < uM; ++i) cd_mem[i] = i < rom2d->cd_mult.size() ? rom2d->cd_mult[i] : 1.0;
            PP::PondOrificePort po;
            po.c_or = c_or;
            po.two_g = kTwoG;
            po.d0 = d0_m;
            po.ft_to_m = kFt;
            po.cfs_per_cms = kCfsPerCms;
            po.h_det = nodes.head[static_cast<std::size_t>(fullOf(a))];
            po.z_or = z_or;
            po.p_det = pd.p_det_ft;
            po.d_mh = depthAt(a);
            po.a = a_pond / (kFt * kFt);
            po.anchor();
            long* cnt = &rom1d_pg_cpl_evals_;
            ++*cnt;
            const double* zp_start = pond_zp.data() + pd.slot * uM;
            const double dt_step = dt;
            PortGraph::Port p;
            p.up = a;
            p.dn = -1;
            p.dq = [=](int i, double zu, double) {
                const double cm = cd_mem[static_cast<std::size_t>(i)];
                if (zu == 0.0 && zp_start[i] == 0.0 && cm == 1.0) return 0.0;
                ++*cnt;
                return po.compositeFlow(cm, zu, zp_start[i], dt_step);   // extra flow manhole -> street (cfs)
            };
            pd.port = g.ports.size();
            g.ports.push_back(std::move(p));
            ponds.push_back(pd);
        }
    }
#endif
    rom1d_pg_scale_ = store_sc;
    rom1d_pg_floor_ = store_floor;
    rom1d_pg_carried_.assign(nb * uM, 0.0);
    // Failure dumps (diagnostic, PORT_HAMILTONIAN O-6): every member solve whose
    // Newton fails is written under OPENSWMM_PH_DUMP_DIR; unset, nothing changes.
    if (!rom1d_pg_dump_init_) {
        rom1d_pg_dump_init_ = true;
        if (const char* dd = std::getenv("OPENSWMM_PH_DUMP_DIR"); dd && *dd) {
            std::error_code ec;
            std::filesystem::create_directories(dd, ec);
            uncertainty::dump::installPortGraphDump(g, dd);
        }
    }
    if (g.on_failure) {
        rom1d_pg_names_.assign(static_cast<std::size_t>(g.n), std::string());
        for (std::size_t t = 0; t < un; ++t) rom1d_pg_names_[t] = ctx_.node_names.name_of(rom1d_active_map_[t]);
        g.node_names = &rom1d_pg_names_;
        g.sim_time = ctx_.current_time;
    }
    // Per-node trace (diagnostic only, PORT_HAMILTONIAN O-13): with
    // OPENSWMM_PH_DUMP_NODES=name,name,... and OPENSWMM_PH_DUMP_DIR set, every
    // member's solve writes one row per named node to <dir>/node_trace.csv: the
    // node's class this step (store / port end / linear), main-run depth, the
    // plane level u_i, start and solved level, correction, source, and the extra
    // flow on every incident edge and port at the solved levels (the node's own
    // balance row, linear nodes included: the L recovery). From
    // OPENSWMM_PH_DUMP_T0 (s, default 0) on; rows with every level below 0.01 ft
    // are skipped. Unset, nothing changes.
    struct TraceNode { int a = -1; std::string name; std::vector<std::size_t> e, p; };
    static std::vector<TraceNode> trace_nodes;
    static std::FILE* trace_f = nullptr;
    static double trace_t0 = 0.0;
    static bool trace_init = false;
    if (!trace_init) {
        trace_init = true;
        const char* nl = std::getenv("OPENSWMM_PH_DUMP_NODES");
        const char* dd = std::getenv("OPENSWMM_PH_DUMP_DIR");
        if (nl && *nl && dd && *dd) {
            if (const char* t0 = std::getenv("OPENSWMM_PH_DUMP_T0")) trace_t0 = std::atof(t0);
            std::string all(nl), tok;
            for (std::size_t k = 0; k <= all.size(); ++k) {
                if (k == all.size() || all[k] == ',') {
                    const int full = ctx_.node_names.find(tok);
                    if (full >= 0 && act(full) >= 0) { TraceNode tn; tn.a = act(full); tn.name = tok; trace_nodes.push_back(tn); }
                    tok.clear();
                } else tok.push_back(all[k]);
            }
            std::error_code ec;
            std::filesystem::create_directories(dd, ec);
            trace_f = std::fopen((std::string(dd) + "/node_trace.csv").c_str(), "w");
            if (trace_f) std::fprintf(trace_f, "t_s,member,node,cls,d_star,S,b,u,z_prev,z,C,solved,flows\n");
        }
    }
    const double t_now_s = ctx_.current_time;   // elapsed s
    const bool tracing = trace_f && !trace_nodes.empty() && t_now_s >= trace_t0;
    if (tracing && !g.node_names) {
        rom1d_pg_names_.assign(static_cast<std::size_t>(g.n), std::string());
        for (std::size_t t = 0; t < un; ++t) rom1d_pg_names_[t] = ctx_.node_names.name_of(rom1d_active_map_[t]);
        g.node_names = &rom1d_pg_names_;
    }
    if (tracing) g.sim_time = ctx_.current_time;
    if (tracing)
        for (auto& tn : trace_nodes) {
            tn.e.clear(); tn.p.clear();
            for (std::size_t q = 0; q < g.edges.size(); ++q) if (g.edges[q].up == tn.a || g.edges[q].dn == tn.a) tn.e.push_back(q);
            for (std::size_t q = 0; q < g.ports.size(); ++q) if (g.ports[q].up == tn.a || g.ports[q].dn == tn.a) tn.p.push_back(q);
        }
    // ---- one solve per member ----
    // The linear part (every node no port touches) is the same for all members:
    // factored once here, with its Schur complement on the port/store nodes (O-5).
    g.prepare();
    ++rom1d_pg_steps_;
    const bool pg_S_prev_ok = rom1d_pg_S_prev_.size() == un;
    g.dV_prev.assign(g.stores.size(), 0.0);
    rom1d_nl_y_.assign(nb * uM, 0.0);
    std::vector<double> z(static_cast<std::size_t>(g.n));
    for (std::size_t i = 0; i < uM; ++i) {
        g.member = static_cast<int>(i);
        for (std::size_t t = 0; t < un; ++t) {
            double bt = 0.0;
            for (std::size_t p = 0; p < P; ++p) bt += (i < kap[p].size() ? kap[p][i] : 0.0) * q[p][t];
            g.b[t] = bt;
            // O-14: a linear node carries the member's extra volume S*z, as the
            // planes do (stepRom1dAdditiveChannel): its start level is last
            // step's volume over this step's storage. Stores carry dV themselves.
            const bool lin = nl_of[t] < 0 && pg_S_prev_ok;
            g.z_prev[t] = rom1d_mem_z_[i * un + t] * (lin ? rom1d_pg_S_prev_[t] / g.S[t] : 1.0);
        }
        for (std::size_t b = 0; b < nb; ++b) {
            g.dV_prev[b] = PP::carryStoreVolume(store_sc[b] * rom1d_mem_dv_[b * uM + i], store_floor[b]);
            if (rom1d_mem_dv_[b * uM + i] != g.dV_prev[b])
                rom1d_pg_rescale_max_ = std::max(rom1d_pg_rescale_max_, std::fabs(g.dV_prev[b] - rom1d_mem_dv_[b * uM + i]) / std::max(-store_floor[b], 1e-30));
            rom1d_pg_carried_[b * uM + i] = g.dV_prev[b];
        }
#ifdef OPENSWMM_HAS_2D
        // The member's pond at the start of the step, as the 2D ROM holds it.
        for (const Pond& pd : ponds) {
            const double pm = rom2d->memberCouplingDepth(static_cast<std::size_t>(pd.cp), static_cast<int>(i));
            pond_zp[pd.slot * uM + i] = pm >= 0.0 ? pm / kFt - pd.p_det_ft : 0.0;
        }
#endif
        z = g.z_prev;
        // Test-only seam (member_ports tests): starve this member's solve at one step so it fails for real.
        const bool force_fail = rom1d_pg_fail_member_ == static_cast<int>(i) && rom1d_pg_fail_step_ == rom1d_pg_steps_;
        const int keep_newton = g.max_newton, keep_jacobi = g.max_jacobi;
        if (force_fail) { g.max_newton = 0; g.max_jacobi = 0; }
        const bool solved = g.solve(z);
        g.max_newton = keep_newton; g.max_jacobi = keep_jacobi;
        if (!solved) {
            // R-1: a failed member solve is REJECTED for this step. The member rides the
            // shared plane (C_i = 0, level = plane level), books no street exchange (its
            // ext_vol stays NaN, the 2D ROM's own path handles it as for a non-admitted
            // point), and the next step starts from the plane level, not the iterate.
            ++rom1d_pg_rejected_;
            for (std::size_t t = 0; t < un; ++t) z[t] = u[i * un + t];
        }
        double* c = &rom1d_corr_[i * un];
        for (std::size_t t = 0; t < un; ++t) {
            rom1d_mem_z_[i * un + t] = z[t];
            c[t] = z[t] - u[i * un + t];
            // Diagnostic (O-8): the member's depth at every node, store or linear.
            const double dm = depthAt(static_cast<int>(t)) + z[t];
            if (dm < -0.05 && depthAt(static_cast<int>(t)) + u[i * un + t] >= -0.05) {
                // The shared plane left this member above the invert; the solve put it below (O-9).
                ++rom1d_pg_below_corr_;
                rom1d_pg_min_corr_ = std::min(rom1d_pg_min_corr_, dm);
                if (rom1d_pg_below_corr_node_.size() != un) rom1d_pg_below_corr_node_.assign(un, 0);
                ++rom1d_pg_below_corr_node_[t];
            }
            if (dm < -0.05) {
                ++rom1d_pg_below_all_;
                rom1d_pg_min_all_ = std::min(rom1d_pg_min_all_, dm);
                if (rom1d_pg_below_all_node_.size() != un) rom1d_pg_below_all_node_.assign(un, 0);
                ++rom1d_pg_below_all_node_[t];
            }
        }
        for (std::size_t b = 0; b < nb; ++b) {
            const auto a = static_cast<std::size_t>(rom1d_nl_nodes_[b]);
            rom1d_mem_dv_[b * uM + i] = g.stores[b].dV(z[a], nullptr);
            rom1d_nl_y_[b * uM + i] = z[a];
            const auto ufa = static_cast<std::size_t>(fullOf(static_cast<int>(a)));
            const double dm = depthAt(static_cast<int>(a)) + z[a];   // the member's own depth (accounted)
            rom1d_pg_min_depth_ = std::min(rom1d_pg_min_depth_, dm);
            if (dm < -0.05) {
                ++rom1d_pg_below_floor_;
                if (rom1d_pg_below_floor_node_.size() != un) rom1d_pg_below_floor_node_.assign(un, 0);
                ++rom1d_pg_below_floor_node_[a];
            }
        }
        if (tracing) {
            auto nm = [&](int t) { return t < 0 ? std::string("OUT") : rom1d_pg_names_.size() > static_cast<std::size_t>(t) && !rom1d_pg_names_[static_cast<std::size_t>(t)].empty()
                                                                         ? rom1d_pg_names_[static_cast<std::size_t>(t)] : ctx_.node_names.name_of(fullOf(t)); };
            auto zz = [&](int t) { return (t < 0 || g.pinned[static_cast<std::size_t>(t)]) ? 0.0 : z[static_cast<std::size_t>(t)]; };
            for (const auto& tn : trace_nodes) {
                const auto ua = static_cast<std::size_t>(tn.a);
                if (std::fabs(z[ua]) < 0.01 && std::fabs(u[i * un + ua]) < 0.01 && std::fabs(g.z_prev[ua]) < 0.01) continue;
                bool port_end = false;
                for (std::size_t q : tn.p) port_end |= g.ports[q].up >= 0 || g.ports[q].dn >= 0;
                const int cls = g.store_of[ua] >= 0 ? 2 : (port_end ? 1 : 0);
                std::string fl;
                char buf[160];
                for (std::size_t q : tn.e) {
                    const auto& e = g.edges[q];
                    const double f = e.conduit ? e.ju * zz(e.up) + (e.dn >= 0 ? e.jd * zz(e.dn) : 0.0) : e.d * zz(e.up);
                    const int other = e.up == tn.a ? e.dn : e.up;
                    std::snprintf(buf, sizeof buf, "E%s%s:%.5g:%s%.4g/%.4g;", e.up == tn.a ? ">" : "<", nm(other).c_str(), f,
                                  e.conduit ? "c" : "d", e.conduit ? e.ju : e.d, e.jd);
                    fl += buf;
                }
                for (std::size_t q : tn.p) {
                    const auto& pt = g.ports[q];
                    const double f = g.evalPort(pt, zz(pt.up), zz(pt.dn));
                    const int other = pt.up == tn.a ? pt.dn : pt.up;
                    std::snprintf(buf, sizeof buf, "P%s%s#%zu:%.5g;", pt.up == tn.a ? ">" : "<", nm(other).c_str(), q, f);
                    fl += buf;
                }
                if (g.store_of[ua] >= 0) {   // store: the carry scale, main-run water before/after, carried and solved volume deviation
                    const auto sb = static_cast<std::size_t>(g.store_of[ua]);
                    std::snprintf(buf, sizeof buf, "ST:s=%.9g:floor=%.9g:Wold=%.6g:Wnew=%.6g:carried=%.6g:dv=%.6g;", store_sc[sb], store_floor[sb], rom1d_pg_wold_[sb],
                                  rom1d_store_W_[sb], g.dV_prev[sb], g.stores[sb].dV(z[ua], nullptr));
                    fl += buf;
                }
                std::fprintf(trace_f, "%.1f,%zu,%s,%d,%.4f,%.4g,%.5g,%.5f,%.5f,%.5f,%.5f,%d,%s\n", t_now_s, i, tn.name.c_str(), cls, depthAt(tn.a),
                             g.S[ua], g.b[ua], u[i * un + ua], g.z_prev[ua], z[ua], z[ua] - u[i * un + ua], solved ? 1 : 0, fl.c_str());
                // A full graph dump (RomPortGraphDump format) of a solve that lifts the node
                // more than 1 ft while it is an unknown, at most one per node per 900 s, 40 in all.
                static std::vector<double> last_dump;
                static int n_dumps = 0;
                if (last_dump.size() != trace_nodes.size()) last_dump.assign(trace_nodes.size(), -1.0e30);
                const auto kk = static_cast<std::size_t>(&tn - trace_nodes.data());
                if (cls >= 1 && z[ua] > 1.0 && n_dumps < 40 && t_now_s - last_dump[kk] >= 900.0) {
                    last_dump[kk] = t_now_s;
                    ++n_dumps;
                    PortGraph::FailureInfo info;
                    info.converged = solved;
                    info.z_start = g.z_prev;
                    info.z_newton = z;
                    char path[200];
                    std::snprintf(path, sizeof path, "%s/trace_%s_t%.0f_m%02zu.bin", std::getenv("OPENSWMM_PH_DUMP_DIR"), tn.name.c_str(), t_now_s, i);
                    uncertainty::dump::writePortGraphDump(path, g, info, z);
                }
            }
        }
#ifdef OPENSWMM_HAS_2D
        // Exchange booked to the 2D ROM: dt·Q_port, the orifice two-port's own
        // flow over the step (m^3, positive into the pipe) at the solved levels.
        // The manhole store gained exactly this; the pond store (the unknown)
        // gained it up to the Newton tolerance. Booking the port flow makes the
        // 1D<->2D transfer exact by construction.
        if (solved)
            for (const Pond& pd : ponds)
                ext_vol[static_cast<std::size_t>(pd.cp) * uM + i] = -g.portVolume(pd.port, z) / kCfsPerCms;
#endif
    }
    rom1d_pg_S_prev_.assign(g.S.begin(), g.S.begin() + static_cast<std::ptrdiff_t>(un));
    rom1d_->setMemberAdditive(rom1d_corr_.data());
    // Per-member nodes carry their own level, spilling or not: they are not
    // pinned to the main run's head in the ROM's reconstruction.
    rom1d_rom_pinned_ = rom1d_fs_pinned_;
    for (int a : rom1d_nl_nodes_)
        if (static_cast<std::size_t>(a) < rom1d_rom_pinned_.size()) rom1d_rom_pinned_[static_cast<std::size_t>(a)] = 0;
    rom1d_->setPinnedNodes(&rom1d_rom_pinned_);
#ifdef OPENSWMM_HAS_2D
    if (coupled) {
        // One call per routing step; the 2D ROM adds them up until its next
        // sync batch books the sum (O-7).
        if (rom1d_pg_street_vol_.size() != ext_vol.size()) rom1d_pg_street_vol_.assign(ext_vol.size(), 0.0);
        for (std::size_t k = 0; k < ext_vol.size(); ++k)
            if (std::isfinite(ext_vol[k])) rom1d_pg_street_vol_[k] += ext_vol[k];
        rom2d->addExternalCouplingVolume(ext_vol);
    }
#endif
}

// ============================================================================
// refreshRom1dBandFlags() — PR H17 step 4 per-band validity flags
// ============================================================================
//
// One flag per active node, each naming a regime the Monte Carlo gates
// measured (VALIDATION.md "H17 §6"):
//   no_flow    nothing leaves the node, so the Manning response is zero.
//              Members can still differ by stored volume (a force main after
//              its pump stops, a channel after a weir spills); the band can be
//              too narrow there. Example 8: coverage 0.69, width 0.21.
//   transient  inflow and outflow differ by more than 10 % of the larger: the
//              node is filling or draining, not at the steady response the
//              band relaxes to. Measured both ways (a draining force main runs
//              narrow, a filling pool wide). Example 8: coverage 0.32.
//   steady     neither: the regime the calibrated gates cover. Example 8:
//              coverage 0.90, width 1.33. Not a guarantee on every network:
//              Bellinge's first Monte Carlo gives 0.71 / 1.58 for steady.
// A supercritical flag was measured and dropped: with the directional operator
// (H14) supercritical samples are calibrated on every fixture (0.88-0.91).
void SWMMEngine::refreshRom1dBandFlags() noexcept {
    const int na = static_cast<int>(rom1d_active_map_.size());
    rom1d_flag_.assign(static_cast<std::size_t>(na), 0);
    if (na <= 0 || !rom1d_) return;
    const auto& f2a = rom1d_->full_to_active;
    std::vector<char> has_out(static_cast<std::size_t>(na), 0);
    const auto& links = ctx_.links;
    for (int j = 0; j < ctx_.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const double q = links.flow[uj];
        if (std::fabs(q) < 1.0e-6) continue;
        const int up = (q >= 0.0) ? links.node1[uj] : links.node2[uj];
        const int a_up = (up >= 0 && up < static_cast<int>(f2a.size())) ? f2a[static_cast<std::size_t>(up)] : -1;
        if (a_up >= 0) has_out[static_cast<std::size_t>(a_up)] = 1;
    }
    for (int ai = 0; ai < na; ++ai) {
        const auto uai = static_cast<std::size_t>(ai);
        const auto ui  = static_cast<std::size_t>(rom1d_active_map_[uai]);
        if (!has_out[uai]) { rom1d_flag_[uai] = 1; continue; }
        const double qin = ctx_.nodes.inflow[ui], qout = ctx_.nodes.outflow[ui];
        const double qmax = std::max(std::fabs(qin), std::fabs(qout));
        if (qmax > 0.0 && std::fabs(qin - qout) > 0.10 * qmax) rom1d_flag_[uai] = 2;
    }
}

#endif // OPENSWMM_HAS_2D

} /* namespace openswmm */

namespace openswmm {
const std::vector<int>* SWMMEngine::ordinarySourceOwners() const noexcept {
#ifdef OPENSWMM_HAS_2D
    if (source_delivery_)
        return &source_delivery_->sourceGroups();
    if (split_ && split_->spatial_sources && split_->role == SWMM_SPLIT_NETWORK)
        return &split_->source_groups;
#endif
    return nullptr;
}
bool SWMMEngine::hasSourceDelivery() const noexcept {
#ifdef OPENSWMM_HAS_2D
    return bool(source_delivery_) ||
           (split_ && split_->spatial_sources && split_->role == SWMM_SPLIT_NETWORK);
#else
    return false;
#endif
}
double SWMMEngine::sourceDeliveryRate(int node, bool previous) const {
#ifdef OPENSWMM_HAS_2D
    if (source_delivery_)
        return (previous ? source_delivery_->lastReceipts() : source_delivery_->receipts())[node]
            .rate;
    if (split_ && split_->spatial_sources && split_->role == SWMM_SPLIT_NETWORK)
        return (previous ? split_->source_previous_rates : split_->source_rates)[node];
#endif
    return 0;
}
bool SWMMEngine::shedsToSurface(int s) const noexcept {
#ifdef OPENSWMM_HAS_2D
    return surface_router_.subcatchCells().mapped(s);
#else
    (void)s;
    return false;
#endif
}
bool SWMMEngine::ownsSpatialSource(int source) const noexcept {
    const auto* owners = ordinarySourceOwners();
    return owners && source >= 0 && static_cast<std::size_t>(source) < owners->size() &&
           (*owners)[source] >= 0;
}
#ifdef OPENSWMM_HAS_2D
const runoff::SourceWaterDriver* SWMMEngine::completedSourceDriver() const {
    return source_delivery_ && source_stage_ ? &source_stage_->sources() : nullptr;
}
std::array<double, 6>
SWMMEngine::sourceTotals(const runoff::SourceWaterDriver& source,
                         const runoff::SourceWaterDeliveryBridge& bridge) const {
    std::array<double, 6> totals{};
    for (int sc = 0; sc < ctx_.n_subcatches(); ++sc)
        if (bridge.ownsSubcatch(sc)) {
            const auto& b = source.ledgers()[sc];
            totals[0] += b.rain;
            totals[1] += b.evaporation;
            totals[2] += b.infiltration;
            totals[3] += b.aquifer_return + b.outfall_return;
        }
    if (source.snow().active())
        for (const auto& b : source.snow().ledgers()) {
            totals[0] += b.precipitation - b.liquid + std::max(0., -b.sublimation);
            totals[1] += std::max(0., b.sublimation);
        }
    totals[0] =
        std::max(0., totals[0]); // roundoff when snow liquid exactly cancels the water-ledger input
    for (const auto& b : bridge.received()) {
        totals[4] += b.runoff;
        totals[5] += b.drain;
    }
    return totals;
}
double SWMMEngine::spatialSourceStorage(const runoff::SourceWaterDriver& source) const {
    double total = 0;
    for (const auto& g : source.clocks().groups()) {
        for (int sc : g.subcatches)
            total += source.storedVolume(sc);
        total += source.pendingVolume(source.clocks().groupForSubcatch(g.subcatches.front()));
    }
    return total;
}
#endif
}
