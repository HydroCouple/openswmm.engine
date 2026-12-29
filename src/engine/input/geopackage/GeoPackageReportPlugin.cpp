/**
 * @file      GeoPackageReportPlugin.cpp
 * @brief     IReportPlugin that writes summary statistics to a GeoPackage.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "GeoPackageReportPlugin.hpp"
#include "GeoPackageSchema.hpp"
#include "core/RunId.hpp"
#include "GeoPackageWriter.hpp"
#include "ResultBlocks.hpp"
#include <version.h>

#include "core/SimulationContext.hpp"
#include "data/NodeData.hpp"
#include "data/LinkData.hpp"
#include "data/SubcatchData.hpp"

namespace openswmm::gpkg {

int GeoPackageReportPlugin::initialize(const std::vector<std::string>& init_args,
                                       const IPluginComponentInfo* /*info*/) {
    if (init_args.size() < 1) {
        error_msg_ = "GeoPackageReportPlugin requires at least 1 argument: db path";
        return -1;
    }
    if (init_args[0].ends_with(".h5") && !isHdf5Project(init_args[0])) {
        error_msg_ = "a GeoPackage cannot have the name of an HDF5 file: " + init_args[0];
        return -1;
    }
    db_path_ = init_args[0];
    simulation_id_ = init_args.size() > 1 ? init_args[1] : "";
    state_ = PluginState::INITIALIZED;
    return 0;
}

int GeoPackageReportPlugin::validate(const SimulationContext& /*ctx*/) {
    state_ = PluginState::VALIDATED;
    return 0;
}

int GeoPackageReportPlugin::prepare(const SimulationContext& ctx) {
    try {
        // The results writer of the same execution uses the same run ID.
        if (simulation_id_.empty())
            simulation_id_ = ctx.run_id.empty() ? newRunId() : ctx.run_id;
        if (isHdf5Project(db_path_)) {
            project_ = openHdf5Project(db_path_);
            db_path_ = project_->workingFile();
        }
        db_ = open_database(db_path_);
        auto schema = gpkg::prepare(
            db_.get(), "SELECT 1 FROM sqlite_master WHERE type='table' AND name='variables'");
        const bool exists = sqlite3_step(schema.get()) == SQLITE_ROW;
        schema.reset();
        if (!exists)
            create_schema(db_.get());
        auto run = gpkg::prepare(db_.get(), "SELECT 1 FROM simulations WHERE simulation_id=?");
        bind_text(run.get(), 1, simulation_id_);
        const bool hasRun = sqlite3_step(run.get()) == SQLITE_ROW;
        run.reset();
        // A report writer may be selected independently of the results writer.
        if (!hasRun) {
            write_model(db_.get(), ctx, simulation_id_);
            // write_model() created the row as a model; mark it as this run.
            auto insert = gpkg::prepare(
                db_.get(), "INSERT INTO simulations "
                           "(simulation_id,name,created_at,engine_version,status) "
                           "VALUES (?,?,strftime('%Y-%m-%dT%H:%M:%SZ','now'),?,'running') "
                           "ON CONFLICT(simulation_id) DO UPDATE SET status='running'");
            bind_text(insert.get(), 1, simulation_id_);
            bind_text(insert.get(), 2, simulation_id_);
            bind_text(insert.get(), 3, OPENSWMM_VERSION_FULL);
            if (sqlite3_step(insert.get()) != SQLITE_DONE)
                throw GpkgError(sqlite3_errmsg(db_.get()));
        }

        registerSeriesVariables(db_.get(), ctx.result_series);

        // Cache variable IDs
        auto stmt =
            gpkg::prepare(db_.get(), "SELECT variable_id, name, object_type FROM variables");
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            int vid = column_int(stmt.get(), 0);
            std::string key = column_text(stmt.get(), 1) + ":" + column_text(stmt.get(), 2);
            variable_ids_[key] = vid;
        }

        state_ = PluginState::PREPARED;
        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        return -1;
    }
}

int GeoPackageReportPlugin::update(const SimulationSnapshot& /*snapshot*/) {
    return 0; // No per-timestep accumulation needed; stats are in NodeData/LinkData
}

int GeoPackageReportPlugin::write_summary(const SimulationContext& ctx) {
    try {
        // report() follows end(), which has already finalized plugin handles.
        if (!db_)
            db_ = open_database(db_path_);
        auto stmt =
            gpkg::prepare(db_.get(), "INSERT OR REPLACE INTO result_summary "
                                     "(simulation_id, object_type, object_id, variable_id, value) "
                                     "VALUES (?, ?, ?, ?, ?)");

        Transaction txn(db_.get());

        auto insert = [&](const std::string& obj_type, const std::string& obj_id,
                          const std::string& var_name, double value) {
            int vid = lookup_variable(var_name, obj_type);
            if (vid < 0)
                return;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, simulation_id_);
            bind_text(stmt.get(), 2, obj_type);
            bind_text(stmt.get(), 3, obj_id);
            bind_int(stmt.get(), 4, vid);
            bind_double(stmt.get(), 5, value);
            if (sqlite3_step(stmt.get()) != SQLITE_DONE)
                throw GpkgError(sqlite3_errmsg(db_.get()));
        };

        // Node statistics
        for (int i = 0; i < ctx.node_names.size(); ++i) {
            if (!ctx.nodes.rpt_flag[static_cast<std::size_t>(i)])
                continue;
            const auto& name = ctx.node_names.name_of(i);
            if (i < (int)ctx.nodes.stat_max_depth.size())
                insert("NODE", name, "max_depth", ctx.nodes.stat_max_depth[i]);
            if (i < (int)ctx.nodes.stat_max_overflow.size())
                insert("NODE", name, "max_overflow", ctx.nodes.stat_max_overflow[i]);
            if (i < (int)ctx.nodes.stat_time_flooded.size())
                insert("NODE", name, "time_flooded", ctx.nodes.stat_time_flooded[i]);
            if (i < (int)ctx.nodes.stat_vol_flooded.size())
                insert("NODE", name, "volume_flooded", ctx.nodes.stat_vol_flooded[i]);
        }

        // Link statistics
        for (int i = 0; i < ctx.link_names.size(); ++i) {
            if (!ctx.links.rpt_flag[static_cast<std::size_t>(i)])
                continue;
            const auto& name = ctx.link_names.name_of(i);
            if (i < (int)ctx.links.stat_max_flow.size())
                insert("LINK", name, "max_flow", ctx.links.stat_max_flow[i]);
            if (i < (int)ctx.links.stat_max_veloc.size())
                insert("LINK", name, "max_velocity", ctx.links.stat_max_veloc[i]);
            if (i < (int)ctx.links.stat_max_filling.size())
                insert("LINK", name, "max_filling", ctx.links.stat_max_filling[i]);
            if (i < (int)ctx.links.stat_time_surcharged.size())
                insert("LINK", name, "time_surcharged", ctx.links.stat_time_surcharged[i]);
        }

        // Subcatchment statistics
        for (int i = 0; i < ctx.subcatch_names.size(); ++i) {
            if (!ctx.subcatches.rpt_flag[static_cast<std::size_t>(i)])
                continue;
            const auto& name = ctx.subcatch_names.name_of(i);
            if (i < (int)ctx.subcatches.stat_precip_vol.size())
                insert("SUBCATCH", name, "precip_volume", ctx.subcatches.stat_precip_vol[i]);
            if (i < (int)ctx.subcatches.stat_runoff_vol.size())
                insert("SUBCATCH", name, "runoff_volume", ctx.subcatches.stat_runoff_vol[i]);
        }

        // Totals and peaks of the optional series
        auto part = gpkg::prepare(
            db_.get(), "INSERT OR REPLACE INTO result_part_summary (simulation_id, object_type, "
                       "object_id, sub_id, variable_id, value) VALUES (?, ?, ?, ?, ?, ?)");
        for (const auto& s : ctx.result_series.summaries) {
            if (s.sub_id.empty()) {
                insert(s.object_type, s.id, s.variable, s.value);
                continue;
            }
            sqlite3_reset(part.get());
            bind_text(part.get(), 1, simulation_id_);
            bind_text(part.get(), 2, s.object_type);
            bind_text(part.get(), 3, s.id);
            bind_text(part.get(), 4, s.sub_id);
            bind_int(part.get(), 5, lookup_variable(s.variable, s.object_type));
            bind_double(part.get(), 6, s.value);
            checked_model_step(db_.get(), part.get());
        }

        // Update simulation continuity errors
        auto upd =
            gpkg::prepare(db_.get(), "UPDATE simulations SET "
                                     "continuity_error_runoff = ?, continuity_error_flow = ?, "
                                     "continuity_error_quality = ?, status = 'completed', "
                                     "finished_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') "
                                     "WHERE simulation_id = ?");
        bind_double(upd.get(), 1, ctx.mass_balance.runoff_error());
        bind_double(upd.get(), 2, ctx.mass_balance.routing_error());
        bind_double(upd.get(), 3, 0.0); // quality error not yet tracked
        bind_text(upd.get(), 4, simulation_id_);
        if (sqlite3_step(upd.get()) != SQLITE_DONE)
            throw GpkgError(sqlite3_errmsg(db_.get()));

        txn.commit();
        if (project_)
            project_->store();
        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        return -1;
    }
}

int GeoPackageReportPlugin::finalize(const SimulationContext& /*ctx*/) {
    db_.reset();
    state_ = PluginState::FINALIZED;
    return 0;
}

int GeoPackageReportPlugin::lookup_variable(const std::string& name, const std::string& obj_type) {
    auto it = variable_ids_.find(name + ":" + obj_type);
    return it != variable_ids_.end() ? it->second : -1;
}

} // namespace openswmm::gpkg
