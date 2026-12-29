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
 * @file      GeoPackageOutputPlugin.hpp
 * @brief     IOutputPlugin that writes per-timestep results to a GeoPackage.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_OUTPUT_PLUGIN_HPP
#define OPENSWMM_GEOPACKAGE_OUTPUT_PLUGIN_HPP

#include "GpkgUtils.hpp"
#include "Hdf5Project.hpp"
#include "ResultBlocks.hpp"
#include "core/ControlRecorder.hpp"
#include <openswmm/plugin_sdk/IOutputPlugin.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace openswmm::gpkg {

/**
 * @brief Own configuration and output IO state for a GeoPackage adapter.
 *
 * Caller follows initialize/validate/prepare/update/finalize ordering as applicable and serializes
 * all calls. State markers are descriptive; most methods do not enforce ordering. SQLite handles
 * are privately owned; borrowed contexts/snapshots must remain valid during synchronous calls.
 * As a ControlRecordSink it also keeps what controls did during the run (#399): records arrive on
 * the routing thread and are written with the result rows.
 */
class GeoPackageOutputPlugin : public IOutputPlugin, public ControlRecordSink {
public:
    /**
     * @brief Create an unloaded output adapter with no open database.
     * @param[in] hdf5 Keep the run's time series in an HDF5 file beside the project
     *     (RunResultsFile.hpp); everything else about the run stays in the project. Given an .h5
     *     path instead of a project, write that file alone.
     */
    explicit GeoPackageOutputPlugin(bool hdf5 = false) : hdf5_(hdf5) {}

    /**
     * @brief Read the stored adapter lifecycle marker.
     * @return Last assigned PluginState; individual operations do not independently enforce ordering.
     */
    PluginState state() const noexcept override { return state_; }

    /**
     * @brief Copy output adapter configuration without opening the database.
     *
     * Sets INITIALIZED on success. Does not clear prior diagnostic/cache/buffer state; use a fresh
     * adapter per independently configured run. Allocation exceptions can propagate during argument
     * copying.
     *
     * @param[in] init_args Borrowed arguments: [0] required database path, [1] optional simulation ID
     *     (default: the engine's run ID for this execution). Extra arguments are ignored.
     * @param[in] info Unused borrowed metadata pointer; NULL is accepted.
     * @return Zero after configuration; -1 with diagnostic when no database-path argument exists.
     */
    int initialize(const std::vector<std::string>& init_args,
                   const IPluginComponentInfo* info) override;

    /**
     * @brief Mark the adapter validated without inspecting the model.
     *
     * @param[in] ctx Unused borrowed context; no model/schema/file validation is performed.
     * @return Always zero; sets VALIDATED.
     */
    int validate(const SimulationContext& ctx) override;
    /**
     * @brief Open/create the results database, write model metadata and prepare result insertion.
     *
     * Creates schema, writes the selected model/run, populates variables/species metadata, caches
     * variable IDs and declares the reported objects. Sets PREPARED on success, ERROR on
     * handled failure. Does not roll back all earlier model/run setup after a later refusal. Connection
     * and statement remain adapter-owned until finalize/destruction.
     *
     * @param[in] ctx Borrowed aligned model context; retained scalar/vector metadata is copied where
     *     needed, not owned through this reference.
     * @return Zero for normal preparation, -1 for reported species-name collision or caught
     *     std::exception.
     */
    int prepare(const SimulationContext& ctx) override;
    /**
     * @brief Copy a snapshot's report-selected values into the results in memory.
     *
     * Variables missing from the catalog are skipped. Writes to the database when the results are
     * due (ResultWriter::due()) or >=5000 control records wait. No PREPARED guard and no
     * state-marker transition on update failure.
     *
     * @param[in] snapshot Borrowed snapshot with valid counts/parallel arrays and reported-species
     *     names. Values are already in display units, sim_time is elapsed seconds; no conversion here.
     * @return Zero after normal buffering or writing; -1 after caught std::exception.
     */
    int update(const SimulationSnapshot& snapshot) override;
    /**
     * @brief Write the remaining results, mark the run completed and release database resources.
     *
     * Requires a successfully prepared connection. Finalizes its statements before closing DB and
     * sets FINALIZED; handled failure sets ERROR and may leave resources/buffer for destruction. SQL
     * step status for run completion is not checked.
     *
     * @param[in] ctx Unused borrowed context.
     * @return Zero after normal cleanup; -1 after caught std::exception.
     */
    int finalize(const SimulationContext& ctx) override;

    /**
     * @brief Borrow the most recently stored failure diagnostic.
     *
     * Success does not consistently clear an earlier diagnostic.
     * @return Adapter-owned NUL-terminated string; empty initially. Copy before a later diagnostic
     *     mutation or destruction.
     */
    const char* last_error_message() const noexcept override { return error_msg_.c_str(); }

    /**
     * @brief Queue one control action for the run's result_control_actions rows.
     *
     * Thread-safe against update(); a record that cannot be queued (out of memory) is dropped.
     * @param[in] record The action; its link indexes the links at prepare.
     */
    void controlAction(ControlActionRecord record) noexcept override;
    /**
     * @brief Queue one run event for the run's result_run_events rows.
     *
     * Thread-safe against update(); a record that cannot be queued (out of memory) is dropped.
     * @param[in] record The event.
     */
    void runEvent(RunEventRecord record) noexcept override;

private:
    PluginState state_ = PluginState::UNLOADED;
    std::string error_msg_;
    std::string db_path_;
    std::string simulation_id_;
    std::unique_ptr<Hdf5Project> project_; ///< The HDF5 project the run goes to, if it is one.
    DbPtr db_;
    bool hdf5_;          ///< Keep the time series in an HDF5 file.
    bool alone_ = false; ///< No project: db_ is in memory and db_path_ is the results file.
    std::unique_ptr<RunResultsBuffer> results_; ///< From prepare() to finalize().
    /// Where each variable of the optional series is in SimulationSnapshot::series.
    struct SeriesColumn {
        std::string type;
        int variable;
        std::size_t stride, offset;
        std::vector<std::size_t> rows; ///< The declared object of each value; empty for all.
    };
    std::vector<SeriesColumn> series_;

    // Cached variable IDs
    std::unordered_map<std::string, int> variable_ids_;

    // Control records queued before they are written without waiting for the results.
    static constexpr size_t FLUSH_THRESHOLD = 5000;

    // Control records queued from the routing thread; guarded by control_mutex_.
    std::mutex control_mutex_;
    std::vector<ControlActionRecord> control_actions_;
    std::vector<RunEventRecord> run_events_;
    // Written so far, numbering the next row of each table.
    std::int64_t action_seq_ = 0;
    std::int64_t event_seq_ = 0;
    // Link IDs at prepare, by index.
    std::vector<std::string> link_ids_;
    StmtPtr action_stmt_;
    StmtPtr event_stmt_;

    /**
     * @brief Write the results in memory and the queued control records in one transaction.
     *
     * Requires a prepared connection. Takes the queued control records first (a failure loses
     * them). Database exceptions propagate and the transaction rolls back. Caller serializes
     * updates.
     */
    void flush_buffer();
    /// Create the run's store of time series, and note it on the run's row.
    void open_results(const SimulationContext& ctx, bool doubles);
    /**
     * @brief Resolve a cached exact-byte variable/object-type key.
     *
     * No database query; caller prepares the cache first.
     *
     * @param[in] name Borrowed case-sensitive variable name.
     * @param[in] obj_type Borrowed exact object-category token.
     * @return Cached variable ID or -1 for no name:object_type entry.
     */
    int lookup_variable(const std::string& name, const std::string& obj_type);

    /**
     * @brief Register model-dependent quality variable rows for node/link/subcatchment reports.
     *
     * Requires prepared DB/schema. Existing QUALITY rows are reused. Pollutants use declared
     * concentration units and reaction species their declared units; current reserved nonreaction
     * entries use hours metadata. Does not wrap all insertions in its own transaction or check every
     * SQLite insert-step status; SQL preparation exceptions propagate.
     *
     * @param[in] ctx Borrowed aligned model context; retained scalar/vector metadata is copied where
     *     needed, not owned through this reference.
     * @return Zero normally or when quality ignored/no species; -1 after a QUALITY-name collision with
     *     an existing nonquality variable.
     */
    int register_species_variables(const SimulationContext& ctx);

    // Per-timestep results arrive pre-converted to display units (engine
    // boundary), so no plugin-side unit-conversion factors are required.
};

} // namespace openswmm::gpkg

#endif // OPENSWMM_GEOPACKAGE_OUTPUT_PLUGIN_HPP
