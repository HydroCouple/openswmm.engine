/**
 * @file      GeoPackageOutputPlugin.cpp
 * @brief     IOutputPlugin that writes per-timestep results to a GeoPackage.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "GeoPackageOutputPlugin.hpp"
#include "GeoPackageSchema.hpp"
#include "core/RunId.hpp"
#include "GeoPackageWriter.hpp"
#include "ScenarioHash.hpp"
#include "ScenarioHistory.hpp"

#include "core/FileIO.hpp"
#include "core/RunResultsFile.hpp"
#include "core/SimulationContext.hpp"
#include "core/UnitConversion.hpp"
#include <openswmm/plugin_sdk/SimulationSnapshot.hpp>

#include <version.h>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <sstream>
#include <iomanip>

namespace openswmm::gpkg {

namespace {

/**
 * @brief Select static pollutant concentration-unit metadata.
 *
 * Reserved/reaction rows are handled separately in register_species_variables().
 *
 * @param[in] u MassUnits value; UG_PER_L and COUNTS_PER_L have explicit labels, all other values
 *     use mg/L.
 * @return Borrowed static literal ug/L, #/L or mg/L; never free.
 */
const char* species_units_label(MassUnits u) {
    switch (u) {
    case MassUnits::UG_PER_L:
        return "ug/L";
    case MassUnits::COUNTS_PER_L:
        return "#/L";
    case MassUnits::MG_PER_L:
        break;
    }
    return "mg/L";
}

} // namespace

int GeoPackageOutputPlugin::register_species_variables(const SimulationContext& ctx) {
    // Mirrors DefaultOutputPlugin: IGNORE_QUALITY means no species columns
    // anywhere, so nothing is registered and update()'s lookups keep
    // returning −1 as before.
    if (ctx.options.ignore_quality)
        return 0;

    const int nr = ctx.n_reported_species();
    if (nr <= 0)
        return 0;

    // The REPORTED stride (pollutants, then __WATER_AGE__ when enabled) —
    // the same single truth the .out writer strides by. Indices at or past
    // n_pollutants() are the reserved age row.
    const int np = ctx.n_pollutants();

    // All three object types: update() already reads subcatch_quality,
    // node_quality and link_quality and looks each species up per type.
    // Subcatchment age reports 0 until plan phase A3; that is a VALUE
    // question, not a registration one, and the .out already carries the
    // same zero column, so the two outputs stay consistent.
    static const char* const kObjTypes[] = {"NODE", "LINK", "SUBCATCH"};

    auto probe = gpkg::prepare(db_.get(),
                               "SELECT category FROM variables WHERE name = ? AND object_type = ?");
    // A species' units are the same in a US and an SI run.
    auto ins = gpkg::prepare(
        db_.get(),
        "INSERT INTO variables (name, object_type, category, units, units_us, description) "
        "VALUES (?, ?, 'QUALITY', ?, ?, ?)");
    // A file written before units_us has no US label in its species rows.
    auto fill = gpkg::prepare(db_.get(), "UPDATE variables SET units_us = units WHERE name = ? "
                                         "AND object_type = ? AND units_us IS NULL");

    for (int s = 0; s < nr; ++s) {
        const std::string& sname = ctx.reported_species_names[static_cast<std::size_t>(s)];
        const bool is_age = (s >= np);
        // E1 (2026-10-14): reactions-component species trail the reserved
        // rows (open() builds the list; the .out writer strides the same
        // way) and carry their [REACTION_SPECIES] unit token.
        const int msx =
            s - np - (ctx.options.water_age ? 1 : 0) - (ctx.options.heat_transport ? 1 : 0);
        const bool is_msx = msx >= 0 && msx < ctx.reactions.n_species();
        const std::string units =
            is_msx   ? ctx.reactions.species_units[static_cast<std::size_t>(msx)]
            : is_age ? "hours"
                     : species_units_label(ctx.pollutants.units[static_cast<std::size_t>(s)]);
        const std::string desc = is_msx   ? "Reaction species concentration"
                                 : is_age ? "Water age"
                                          : "Species concentration";

        for (const char* obj : kObjTypes) {
            sqlite3_reset(probe.get());
            sqlite3_clear_bindings(probe.get());
            bind_text(probe.get(), 1, sname);
            bind_text(probe.get(), 2, obj);

            if (sqlite3_step(probe.get()) == SQLITE_ROW) {
                // A row already exists for this (name, object_type).
                if (column_text(probe.get(), 0) == "QUALITY") {
                    // re-run into the same file
                    sqlite3_reset(fill.get());
                    bind_text(fill.get(), 1, sname);
                    bind_text(fill.get(), 2, obj);
                    sqlite3_step(fill.get());
                    continue;
                }

                // NAME COLLISION with a hydraulic variable. This must not be
                // ignored: `variables` is UNIQUE(name, object_type), so an
                // INSERT OR IGNORE here would leave the hydraulic row in
                // place and update()'s lookup_variable(sname, obj) would
                // resolve to ITS id — writing species concentrations into,
                // say, the node depth series. Silently corrupting an
                // existing result is worse than refusing to open, and the
                // condition is entirely under the user's control (rename the
                // pollutant), so this fails loudly instead.
                error_msg_ = "GeoPackage output: species '" + sname +
                             "' collides with the built-in " + obj +
                             " variable of the same name. Rename the "
                             "pollutant; writing it would overwrite that "
                             "variable's results.";
                return -1;
            }

            sqlite3_reset(ins.get());
            sqlite3_clear_bindings(ins.get());
            bind_text(ins.get(), 1, sname);
            bind_text(ins.get(), 2, obj);
            bind_text(ins.get(), 3, units);
            bind_text(ins.get(), 4, units);
            bind_text(ins.get(), 5, desc);
            sqlite3_step(ins.get());
        }
    }
    return 0;
}

int GeoPackageOutputPlugin::initialize(const std::vector<std::string>& init_args,
                                       const IPluginComponentInfo* /*info*/) {
    if (init_args.size() < 1) {
        error_msg_ = "GeoPackageOutputPlugin requires at least 1 argument: output path";
        return -1;
    }
    const bool project = isHdf5Project(init_args[0]);
    alone_ = hdf5_ && !project && init_args[0].ends_with(".h5");
    if (hdf5_ && !project && !alone_ && !init_args[0].ends_with(".gpkg")) {
        error_msg_ =
            "HDF5 results go to an .h5 file, or beside a GeoPackage project (.gpkg), not to " +
            init_args[0];
        return -1;
    }
    db_path_ = init_args[0];
    simulation_id_ = init_args.size() > 1 ? init_args[1] : "";
    state_ = PluginState::INITIALIZED;
    return 0;
}

int GeoPackageOutputPlugin::validate(const SimulationContext& /*ctx*/) {
    state_ = PluginState::VALIDATED;
    return 0;
}

/// The place of each named object among the reported ones.
static std::vector<std::size_t> reportedRows(const std::vector<std::string>& ids,
                                             const NameIndex& names,
                                             const std::vector<char>& reported) {
    std::vector<std::size_t> place(names.names().size(), 0), out;
    std::size_t n = 0;
    for (std::size_t i = 0; i < place.size(); ++i) {
        place[i] = n;
        n += i >= reported.size() || reported[i];
    }
    for (const auto& id : ids)
        out.push_back(place[static_cast<std::size_t>(names.find(id))]);
    return out;
}

int GeoPackageOutputPlugin::prepare(const SimulationContext& ctx) {
    try {
        // Every execution is its own run unless the caller named one.
        if (simulation_id_.empty())
            simulation_id_ = ctx.run_id.empty() ? newRunId() : ctx.run_id;
        if (isHdf5Project(db_path_)) {
            project_ = openHdf5Project(db_path_);
            db_path_ = project_->workingFile();
        }
        db_ = open_database(alone_ ? ":memory:" : db_path_);
        create_schema(db_.get());

        // A model the file already holds is not written again: the run points at it. The check
        // only saves work, so a failure in it leaves the model to be written as usual.
        scn::ObjectHashes stored_model;
        try {
            if (!alone_ && scn::holdsRunModels(db_.get())) {
                const auto staged = stage_model(ctx, db_path_, simulation_id_);
                auto objects = scn::hashPartition(staged.get(), simulation_id_);
                if (scn::keepStoredModel(db_.get(), scn::modelHash(objects)))
                    stored_model = std::move(objects);
            }
        } catch (const std::exception&) {
        }
        if (stored_model.empty() && !alone_)
            write_model(db_.get(), ctx, simulation_id_);

        // Register simulation run
        auto now = std::chrono::system_clock::now();
        auto now_t = std::chrono::system_clock::to_time_t(now);
        std::tm utc{};
#ifdef _WIN32
        gmtime_s(&utc, &now_t);
#else
        gmtime_r(&now_t, &utc);
#endif
        std::ostringstream ts;
        ts << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");

        // write_model() created the row, if it ran. Update it in place: replacing it would
        // delete it first and cascade its hot start slots and climate rows away.
        // The row also names who started the run, when the caller said
        // (swmm_engine_set_run_actor), and what drives it (swmm_engine_set_run_controller).
        auto stmt = gpkg::prepare(
            db_.get(), "INSERT INTO simulations "
                       "(simulation_id, name, created_at, engine_version, status, author, "
                       "agent_session, app, controller_name, controller_version, "
                       "controller_digest, controller_uri) "
                       "VALUES (?, ?, ?, ?, 'running', ?, ?, ?, ?, ?, ?, ?) "
                       "ON CONFLICT(simulation_id) DO "
                       "UPDATE SET created_at=excluded.created_at, "
                       "engine_version=excluded.engine_version, status='running', "
                       "author=excluded.author, agent_session=excluded.agent_session, "
                       "app=excluded.app, controller_name=excluded.controller_name, "
                       "controller_version=excluded.controller_version, "
                       "controller_digest=excluded.controller_digest, "
                       "controller_uri=excluded.controller_uri");
        bind_text(stmt.get(), 1, simulation_id_);
        bind_text(stmt.get(), 2, simulation_id_);
        bind_text(stmt.get(), 3, ts.str());
        bind_text(stmt.get(), 4, OPENSWMM_VERSION_FULL);
        const auto& who = ctx.run_actor;
        const bool named = !who.author.empty();
        int column = 5;
        for (const std::string* text : {&who.author, &who.agent_session, &who.app}) {
            if (named && !text->empty())
                bind_text(stmt.get(), column, *text);
            else
                bind_null(stmt.get(), column);
            ++column;
        }
        const auto& controller = ctx.run_controller;
        const bool driven = !controller.name.empty();
        for (const std::string* text :
             {&controller.name, &controller.version, &controller.digest, &controller.uri}) {
            if (driven && !text->empty())
                bind_text(stmt.get(), column, *text);
            else
                bind_null(stmt.get(), column);
            ++column;
        }
        checked_model_step(db_.get(), stmt.get());
        // A run ID used again starts its control record afresh.
        for (const char* table : {"result_control_actions", "result_run_events"}) {
            auto clear = gpkg::prepare(db_.get(), std::string("DELETE FROM ") + table +
                                                      " WHERE simulation_id = ?");
            bind_text(clear.get(), 1, simulation_id_);
            checked_model_step(db_.get(), clear.get());
        }
        // Record which model the run used. The file keeps a model once, as a snapshot its runs
        // point at. A failure here leaves the run its own copy, when it wrote one.
        if (!stored_model.empty()) {
            scn::linkRun(db_.get(), simulation_id_, ctx.inp_file_path, &stored_model);
        } else if (!alone_) {
            try {
                scn::linkRun(db_.get(), simulation_id_, ctx.inp_file_path);
            } catch (const std::exception&) {
            }
        }
        // A run started from a restart record names it as its parent.
        if (!ctx.restart_receipt.run_id.empty()) {
            auto parent = gpkg::prepare(
                db_.get(), "UPDATE simulations SET parent_run_id = ?, parent_record_id = ?, "
                           "restart_mode = ?, restart_source = ? WHERE simulation_id = ?");
            bind_text(parent.get(), 1, ctx.restart_receipt.run_id);
            bind_text(parent.get(), 2, ctx.restart_receipt.record_id);
            bind_text(parent.get(), 3, ctx.restart_receipt.mode);
            bind_text(parent.get(), 4, ctx.restart_receipt.source);
            bind_text(parent.get(), 5, simulation_id_);
            checked_model_step(db_.get(), parent.get());
        }

        populate_default_variables(db_.get());

        // Species are model-dependent, so they cannot live in the static
        // default list. MUST run before the variable-ID cache below, which
        // is built once from the table.
        if (register_species_variables(ctx) != 0) {
            state_ = PluginState::ERROR;
            return -1;
        }
        registerSeriesVariables(db_.get(), ctx.result_series);

        // Per-timestep results arrive pre-converted to display units (engine
        // boundary); no plugin-side conversion factors needed.

        // Cache variable IDs
        auto var_stmt =
            gpkg::prepare(db_.get(), "SELECT variable_id, name, object_type FROM variables");
        while (sqlite3_step(var_stmt.get()) == SQLITE_ROW) {
            int vid = column_int(var_stmt.get(), 0);
            std::string key = column_text(var_stmt.get(), 1) + ":" + column_text(var_stmt.get(), 2);
            variable_ids_[key] = vid;
        }

        // Values are kept as the binary output file keeps them, in single precision, unless the
        // model asks for double.
        bool doubles = false;
        if (const auto precision = ctx.options.ext_options.find("IO_OUTPUT_PRECISION");
            precision != ctx.options.ext_options.end()) {
            doubles = precision->second == "DOUBLE";
            if (!doubles && precision->second != "SINGLE")
                throw GpkgError("IO_OUTPUT_PRECISION is SINGLE or DOUBLE, not " +
                                precision->second);
        }
        // The objects the report options select, in the model's order.
        {
            Transaction txn(db_.get());
            open_results(ctx, doubles);
            auto declare = [&](const char* type, const std::vector<std::string>& names,
                               const std::vector<char>& report) {
                std::vector<std::string> ids;
                std::vector<std::size_t> indexes;
                for (std::size_t i = 0; i < names.size(); ++i)
                    if (i >= report.size() || report[i]) {
                        ids.push_back(names[i]);
                        indexes.push_back(i);
                    }
                results_->objects(type, ids, std::move(indexes), {});
            };
            declare("SUBCATCH", ctx.subcatch_names.names(), ctx.subcatches.rpt_flag);
            declare("NODE", ctx.node_names.names(), ctx.nodes.rpt_flag);
            declare("LINK", ctx.link_names.names(), ctx.links.rpt_flag);
            declare("SYSTEM", {"system"}, {});
            // The optional series. Those of whole objects go with the objects declared above:
            // all of them in the same order, or the ones a table with rows names.
            series_.clear();
            for (const auto& table : ctx.result_series.tables) {
                if (!table.sub_ids.empty())
                    results_->objects(table.object_type, table.ids,
                                      std::vector<std::size_t>(table.ids.size()), table.sub_ids);
                std::vector<std::size_t> rows;
                if (table.sub_ids.empty() && !table.rows.empty()) {
                    const bool node = table.object_type == "NODE";
                    const bool link = table.object_type == "LINK";
                    rows = reportedRows(table.ids,
                                        node   ? ctx.node_names
                                        : link ? ctx.link_names
                                               : ctx.subcatch_names,
                                        node   ? ctx.nodes.rpt_flag
                                        : link ? ctx.links.rpt_flag
                                               : ctx.subcatches.rpt_flag);
                }
                for (std::size_t v = 0; v < table.variables.size(); ++v)
                    series_.push_back({table.object_type,
                                       lookup_variable(table.variables[v].name, table.object_type),
                                       table.variables.size(), table.first + v, rows});
            }
            txn.commit();
        }
        action_stmt_ = gpkg::prepare(
            db_.get(), "INSERT INTO result_control_actions (simulation_id, seq, elapsed_seconds, "
                       "date_time, link_id, source, rule_name, action_kind, setting_before, "
                       "setting_after) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        event_stmt_ = gpkg::prepare(
            db_.get(), "INSERT INTO result_run_events (simulation_id, seq, elapsed_seconds, "
                       "date_time, api_call, rule_name, rule_text_before, rule_text_after) "
                       "VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
        link_ids_ = ctx.link_names.names();

        exec(db_.get(), "PRAGMA synchronous=NORMAL");

        state_ = PluginState::PREPARED;
        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        state_ = PluginState::ERROR;
        return -1;
    }
}

int GeoPackageOutputPlugin::update(const SimulationSnapshot& snapshot) {
    try {
        // Values arrive in display units; a link's sign is applied in the snapshot builder.
        results_->beginStep(snapshot.sim_time);
        auto put = [&](const char* type, const std::string& name, const std::vector<double>& values,
                       std::size_t stride = 1, std::size_t offset = 0) {
            results_->put(type, lookup_variable(name, type), values, stride, offset);
        };
        auto species = [&](const char* type, const std::vector<double>& values) {
            for (int p = 0; snapshot.pollut_names && p < snapshot.pollut_count; ++p)
                put(type, (*snapshot.pollut_names)[static_cast<std::size_t>(p)], values,
                    static_cast<std::size_t>(snapshot.pollut_count), static_cast<std::size_t>(p));
        };

        put("SUBCATCH", "rainfall", snapshot.subcatch.rainfall);
        put("SUBCATCH", "snow_depth", snapshot.subcatch.snow_depth);
        put("SUBCATCH", "evap_loss", snapshot.subcatch.evap);
        put("SUBCATCH", "infil_loss", snapshot.subcatch.infil);
        put("SUBCATCH", "runoff", snapshot.subcatch.runoff);
        put("SUBCATCH", "gw_flow", snapshot.subcatch.gw_flow);
        put("SUBCATCH", "gw_elev", snapshot.subcatch.gw_elev);
        put("SUBCATCH", "soil_moist", snapshot.subcatch.soil_moist);
        species("SUBCATCH", snapshot.subcatch_quality);

        put("NODE", "depth", snapshot.nodes.depth);
        put("NODE", "head", snapshot.nodes.head);
        put("NODE", "volume", snapshot.nodes.volume);
        put("NODE", "lateral_inflow", snapshot.nodes.lateral_inflow);
        put("NODE", "total_inflow", snapshot.nodes.total_inflow);
        put("NODE", "overflow", snapshot.nodes.overflow);
        species("NODE", snapshot.node_quality);

        put("LINK", "flow", snapshot.links.flow);
        put("LINK", "depth", snapshot.links.depth);
        put("LINK", "velocity", snapshot.links.velocity);
        put("LINK", "volume", snapshot.links.volume);
        put("LINK", "capacity", snapshot.links.capacity);
        species("LINK", snapshot.link_quality);

        put("SYSTEM", "air_temp", {snapshot.sys_temperature});
        put("SYSTEM", "rainfall", {snapshot.sys_rainfall});
        put("SYSTEM", "snow_depth", {snapshot.sys_snow_depth});
        put("SYSTEM", "infil", {snapshot.sys_infil});
        put("SYSTEM", "runoff", {snapshot.sys_runoff});
        put("SYSTEM", "dw_inflow", {snapshot.sys_dw_inflow});
        put("SYSTEM", "gw_inflow", {snapshot.sys_gw_inflow});
        put("SYSTEM", "ii_inflow", {snapshot.sys_ii_inflow});
        put("SYSTEM", "ext_inflow", {snapshot.sys_ext_inflow});
        put("SYSTEM", "total_inflow",
            {snapshot.sys_runoff + snapshot.sys_dw_inflow + snapshot.sys_gw_inflow +
             snapshot.sys_ii_inflow + snapshot.sys_ext_inflow});
        put("SYSTEM", "flooding", {snapshot.sys_flooding});
        put("SYSTEM", "outflow", {snapshot.sys_outflow});
        put("SYSTEM", "storage", {snapshot.sys_storage});
        put("SYSTEM", "evap", {snapshot.sys_evap});
        put("SYSTEM", "pet", {snapshot.sys_pet});

        for (const auto& s : series_)
            results_->putRows(s.type, s.variable, snapshot.series, s.stride, s.offset, s.rows);

        std::size_t queued = 0;
        {
            std::lock_guard<std::mutex> lock(control_mutex_);
            queued = control_actions_.size() + run_events_.size();
        }
        if (results_->due() || queued >= FLUSH_THRESHOLD)
            flush_buffer();

        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        return -1;
    }
}

int GeoPackageOutputPlugin::finalize(const SimulationContext& /*ctx*/) {
    try {
        if (state_ == PluginState::PREPARED) {
            // Also writes the control records still queued.
            flush_buffer();
            results_->finish();

            // Update simulation status
            auto stmt = gpkg::prepare(
                db_.get(),
                "UPDATE simulations SET status = 'completed', "
                "finished_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') WHERE simulation_id = ?");
            bind_text(stmt.get(), 1, simulation_id_);
            checked_model_step(db_.get(), stmt.get());
        } else if (db_) {
            // prepare() refused the run: it has no results, and its row may be there already.
            auto stmt = gpkg::prepare(
                db_.get(),
                "UPDATE simulations SET status = 'failed', "
                "finished_at = strftime('%Y-%m-%dT%H:%M:%SZ','now') WHERE simulation_id = ? "
                "AND status = 'running'");
            bind_text(stmt.get(), 1, simulation_id_);
            checked_model_step(db_.get(), stmt.get());
        }

        results_.reset();
        action_stmt_.reset();
        event_stmt_.reset();
        db_.reset();
        if (project_)
            project_->store();
        project_.reset();
        state_ = PluginState::FINALIZED;
        return 0;
    } catch (const std::exception& e) {
        error_msg_ = e.what();
        state_ = PluginState::ERROR;
        return -1;
    }
}

void GeoPackageOutputPlugin::controlAction(ControlActionRecord record) noexcept {
    try {
        std::lock_guard<std::mutex> lock(control_mutex_);
        control_actions_.push_back(std::move(record));
    } catch (...) {
    }
}

void GeoPackageOutputPlugin::runEvent(RunEventRecord record) noexcept {
    try {
        std::lock_guard<std::mutex> lock(control_mutex_);
        run_events_.push_back(std::move(record));
    } catch (...) {
    }
}

void GeoPackageOutputPlugin::flush_buffer() {
    std::vector<ControlActionRecord> actions;
    std::vector<RunEventRecord> events;
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        actions.swap(control_actions_);
        events.swap(run_events_);
    }
    auto text_or_null = [](sqlite3_stmt* stmt, int column, const std::string& text) {
        if (text.empty())
            bind_null(stmt, column);
        else
            bind_text(stmt, column, text);
    };
    Transaction txn(db_.get());
    for (const auto& action : actions) {
        sqlite3_stmt* s = action_stmt_.get();
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
        bind_text(s, 1, simulation_id_);
        sqlite3_bind_int64(s, 2, ++action_seq_);
        bind_double(s, 3, action.elapsed);
        bind_double(s, 4, action.date);
        if (action.link >= 0 && static_cast<std::size_t>(action.link) < link_ids_.size())
            bind_text(s, 5, link_ids_[static_cast<std::size_t>(action.link)]);
        else
            bind_null(s, 5);
        bind_text(s, 6, action.source);
        text_or_null(s, 7, action.rule);
        bind_text(s, 8, action.kind);
        bind_double(s, 9, action.before);
        bind_double(s, 10, action.after);
        checked_model_step(db_.get(), s);
    }
    for (const auto& event : events) {
        sqlite3_stmt* s = event_stmt_.get();
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
        bind_text(s, 1, simulation_id_);
        sqlite3_bind_int64(s, 2, ++event_seq_);
        bind_double(s, 3, event.elapsed);
        bind_double(s, 4, event.date);
        bind_text(s, 5, event.call);
        text_or_null(s, 6, event.rule);
        text_or_null(s, 7, event.before);
        text_or_null(s, 8, event.after);
        checked_model_step(db_.get(), s);
    }
    results_->write();
    txn.commit();
}

void GeoPackageOutputPlugin::open_results(const SimulationContext& ctx, bool doubles) {
    // A run ID used again starts afresh, whichever store it had.
    if (const std::string old = resultsFileOf(db_.get(), simulation_id_); !old.empty()) {
        std::error_code ec;
        std::filesystem::remove(io::utf8_path(old), ec);
        // The 2D writer replaces its own file, which may be open already.
        if (!hdf5_)
            std::filesystem::remove(io::utf8_path(surfaceFileFor(old)), ec);
    }
    const std::string path = alone_  ? db_path_
                             : hdf5_ ? resultsPathFor(db_path_, simulation_id_)
                                     : std::string();
    auto store = gpkg::prepare(db_.get(), "UPDATE simulations SET results_store = ?1, "
                                          "results_path = ?2 WHERE simulation_id = ?3");
    if (hdf5_) {
        bind_text(store.get(), 1, "hdf5");
        bind_text(store.get(), 2, path);
    }
    bind_text(store.get(), 3, simulation_id_);
    checked_model_step(db_.get(), store.get());
    if (!hdf5_) {
        results_ = std::make_unique<ResultWriter>(db_.get(), simulation_id_, doubles);
        return;
    }
#ifdef OPENSWMM_HAS_HDF5_MODEL
    deleteResults(db_.get(), simulation_id_);
    const int flow = static_cast<int>(ctx.options.flow_units);
    const bool si = flow >= 3;
    RunVariables variables;
    auto s = gpkg::prepare(db_.get(), "SELECT variable_id, object_type, name, category, "
                                      "coalesce(units, ''), coalesce(units_us, '') FROM variables");
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        std::string units = column_text(s.get(), si ? 4 : 5);
        if (units == "FLOW_UNITS")
            units = ucf::flowUnitsName(flow);
        variables[{column_text(s.get(), 1), column_int(s.get(), 0)}] = {
            column_text(s.get(), 2), column_text(s.get(), 3), units};
    }
    auto run =
        gpkg::prepare(db_.get(), "SELECT coalesce(revision_id, ''), "
                                 "coalesce(model_hash, ''), created_at FROM simulations WHERE "
                                 "simulation_id = ?1");
    bind_text(run.get(), 1, simulation_id_);
    sqlite3_step(run.get());
    const std::string file = resultsFileOf(db_.get(), simulation_id_);
    if (!alone_)
        std::filesystem::create_directories(io::utf8_path(file).parent_path());
    else if (std::filesystem::exists(io::utf8_path(file)))
        openRunResults(file); // throws for a file that is not a run's results, such as a model
    // As the project's options table keeps them, for a reader without the project.
    const auto number = [](double v) {
        char text[32];
        std::snprintf(text, sizeof text, "%.17g", v);
        return std::string(text);
    };
    results_ = createRunResults(file,
                                {{"run_id", simulation_id_},
                                 {"created_at", column_text(run.get(), 2)},
                                 {"engine_version", OPENSWMM_VERSION_FULL},
                                 {"revision_id", column_text(run.get(), 0)},
                                 {"model_hash", column_text(run.get(), 1)},
                                 {"start_date", number(ctx.options.start_date)},
                                 {"end_date", number(ctx.options.end_date)},
                                 {"report_step", number(ctx.options.report_step)},
                                 {"flow_units", ucf::flowUnitsName(flow)},
                                 {"unit_system", si ? "SI" : "US"}},
                                std::move(variables), doubles);
#endif
}

int GeoPackageOutputPlugin::lookup_variable(const std::string& name, const std::string& obj_type) {
    auto it = variable_ids_.find(name + ":" + obj_type);
    return it != variable_ids_.end() ? it->second : -1;
}

} // namespace openswmm::gpkg
