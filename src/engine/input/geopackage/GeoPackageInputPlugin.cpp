/**
 * @file      GeoPackageInputPlugin.cpp
 * @brief     IInputPlugin implementation for GeoPackage format.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "GeoPackageInputPlugin.hpp"
#include "GeoPackageReader.hpp"
#include "ExternalContentReader.hpp"
#include "GeoPackageWriter.hpp"
#include "GeoPackageSchema.hpp"
#include "GpkgUtils.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioHistory.hpp"

#include "core/FileIO.hpp"
#include "core/SimulationContext.hpp"

#include <filesystem>

namespace openswmm::gpkg {

int GeoPackageInputPlugin::initialize(const std::vector<std::string>& init_args,
                                      const IPluginComponentInfo* /*info*/) {
    // Optional args: [0] = simulation_id, [1] = srs_id, [2] = folder for the model's stored input
    // files (empty: <gpkg>.resources, the working copy's)
    if (!init_args.empty())
        simulation_id_ = init_args[0];
    if (init_args.size() > 1) {
        try {
            srs_id_ = std::stoi(init_args[1]);
        } catch (...) {
            srs_id_ = 0;
        }
    }
    if (init_args.size() > 2)
        resources_dir_ = init_args[2];
    state_ = PluginState::INITIALIZED;
    return 0;
}

int GeoPackageInputPlugin::validate(const SimulationContext& /*ctx*/) {
    state_ = PluginState::VALIDATED;
    return 0;
}

int GeoPackageInputPlugin::read(const std::string& path, SimulationContext& ctx) {
    ctx.inp_file_path = path;
    try {
        auto db = open_for_reading(path);

        // write() saves the model under "default" without a simulations row,
        // while a run adds a simulations row with its own model snapshot. When
        // the file holds both, the saved model wins; otherwise fall back to
        // the first available simulation.
        bool has_default_model = false;
        if (simulation_id_ == "default") {
            auto saved =
                prepare(db.get(), "SELECT 1 FROM options WHERE simulation_id='default' LIMIT 1");
            has_default_model = sqlite3_step(saved.get()) == SQLITE_ROW;
        }
        // The model of the revision the working copy is based on, in a project with history.
        std::string head_snapshot;
        if (simulation_id_ == "default" && !has_default_model) {
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db.get(),
                                   "SELECT 'm:' || base_model_hash FROM prov_head WHERE id = 1 "
                                   "AND base_model_hash IS NOT NULL",
                                   -1, &raw, nullptr) == SQLITE_OK &&
                sqlite3_step(raw) == SQLITE_ROW)
                head_snapshot = column_text(raw, 0);
            sqlite3_finalize(raw);
            // Only a snapshot that holds a model; its options may be held by an earlier one.
            if (!head_snapshot.empty()) {
                auto options = prepare(db.get(), "SELECT 1 FROM options WHERE simulation_id = ?1 "
                                                 "LIMIT 1");
                bind_text(options.get(), 1,
                          scn::detail::heldBy(db.get(), head_snapshot, "options"));
                if (sqlite3_step(options.get()) != SQLITE_ROW)
                    head_snapshot.clear();
            }
        }
        if (!head_snapshot.empty()) {
            simulation_id_ = head_snapshot;
        } else if (simulation_id_ == "default" && !has_default_model) {
            // The first simulation that holds a model. A saved project's own
            // row exists even when its rows were moved to another simulation.
            auto stmt = prepare(db.get(), "SELECT s.simulation_id FROM simulations s WHERE "
                                          "EXISTS (SELECT 1 FROM options o WHERE "
                                          "o.simulation_id = s.simulation_id) LIMIT 1");
            if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                simulation_id_ = column_text(stmt.get(), 0);
            } else {
                // No simulations table entry; try to find any simulation_id in nodes
                auto stmt2 = prepare(db.get(), "SELECT DISTINCT simulation_id FROM nodes LIMIT 1");
                if (sqlite3_step(stmt2.get()) == SQLITE_ROW) {
                    simulation_id_ = column_text(stmt2.get(), 0);
                }
            }
        }

        // A run of a project with history holds no model rows of its own: its row names the
        // snapshot that does, and a snapshot may share tables with an earlier one.
        const std::string partition = scn::modelPartition(db.get(), simulation_id_);
        const scn::SharedTableViews shared(db.get(), partition);
        int rc = read_model(db.get(), ctx, partition, scratchDirFor(path), resources_dir_);
        if (rc != 0) {
            error_msg_ =
                ctx.errors.empty() ? "Failed to read model from GeoPackage" : ctx.errors.back();
            return rc;
        }
        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        return -1;
    }
}

int GeoPackageInputPlugin::write(const std::string& path, const SimulationContext& ctx) {
    // A failed save into a new file leaves no file behind (the schema is created before the
    // model's write transaction). An existing file keeps everything the rolled-back write did
    // not reach.
    std::error_code ec;
    const auto file = io::utf8_path(path);
    const bool existed = std::filesystem::exists(file, ec);
    warnings_.clear();
    try {
        auto db = open_database(path);
        create_schema(db.get());

        // Determine SRS ID from CRS string
        int srs_id = srs_id_;
        if (srs_id == 0 && !ctx.spatial.crs.empty()) {
            // Try to parse EPSG code from "EPSG:XXXX" format
            auto pos = ctx.spatial.crs.find(':');
            if (pos != std::string::npos) {
                try {
                    srs_id = std::stoi(ctx.spatial.crs.substr(pos + 1));
                } catch (...) {
                }
            }
            if (srs_id > 0) {
                register_crs(db.get(), srs_id, "EPSG", srs_id, ctx.spatial.crs, ctx.spatial.crs);
            }
        }

        write_model(db.get(), ctx, simulation_id_, srs_id, &warnings_);
        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        if (!existed)
            for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
                auto stub = file;
                stub += suffix;
                std::filesystem::remove(stub, ec);
            }
        return -1;
    }
}

int GeoPackageInputPlugin::finalize(const SimulationContext& /*ctx*/) {
    state_ = PluginState::FINALIZED;
    return 0;
}

} // namespace openswmm::gpkg
