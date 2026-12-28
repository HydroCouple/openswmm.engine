/**
 * @file      openswmm_geopackage_impl.cpp
 * @brief     C API implementation for GeoPackage I/O.
 *
 * @details Model definitions and simulation results are read-only.
 *          Only observed/sensor timeseries data is writable through this API.
 *
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <openswmm/engine/openswmm_geopackage.h>

#include "GpkgHandle.hpp"
#include "GpkgUtils.hpp"
#include "GeoPackageSchema.hpp"
#include "GeoPackagePluginInfo.hpp"
#include "ResultBlocks.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioHistory.hpp"
#include "core/RunResultsFile.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <cstring>
#include <vector>

using namespace openswmm;
using namespace openswmm::gpkg;

// ============================================================================
// Internal handle
// ============================================================================

// GpkgHandle and as_handle() are in GpkgHandle.hpp, shared with openswmm_scenario_impl.cpp.

/**
 * @brief Substitute an empty static token for a NULL SQLite string.
 *
 * @param[in] s Borrowed NUL-terminated string pointer or NULL.
 * @return s unchanged when non-NULL, otherwise a static empty literal; never free the fallback.
 */
static const char* safe_str(const char* s) {
    return s ? s : "";
}

// Variable ID lookup helper (cached per query, not per handle — simple enough)
/**
 * @brief Look up a variable ID by exact stored name and object category.
 *
 * Prepare failures can throw; bind/step status is not propagated separately. No per-handle cache or
 * ownership transfer.
 *
 * @param[in,out] db Borrowed open schema-compatible SQLite connection; query statement is
 *     scoped/released locally.
 * @param[in] name Borrowed NUL-terminated variable name, bound to first parameter.
 * @param[in] obj_type Borrowed NUL-terminated object-category token.
 * @return First result ID, or -1 when sqlite3_step yields no row, including step errors.
 */
static int lookup_variable_id(sqlite3* db, const char* name, const char* obj_type) {
    auto stmt = prepare(db, "SELECT variable_id FROM variables WHERE name = ? AND object_type = ?");
    bind_text(stmt.get(), 1, name);
    bind_text(stmt.get(), 2, obj_type);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW)
        return column_int(stmt.get(), 0);
    return -1;
}

/**
 * @brief Read the first integer result from a caller-supplied query.
 *
 * Prepare failures can throw; caller controls SQL and validates count range. Bind/step errors are
 * not returned distinctly from an empty result.
 *
 * @param[in,out] db Borrowed open SQLite connection; locally prepared statement is finalized on
 *     return.
 * @param[in] sql Complete SQL expected to return an integer count in column zero.
 * @param[in] param Optional NUL-terminated value bound to parameter one; NULL leaves parameters
 *     unbound.
 * @return First column converted by SQLite to int, or zero if no row/step refusal.
 */
static int count_query(sqlite3* db, const std::string& sql, const char* param = nullptr) {
    auto stmt = prepare(db, sql);
    if (param)
        bind_text(stmt.get(), 1, param);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW)
        return column_int(stmt.get(), 0);
    return 0;
}

// ============================================================================
// C API
// ============================================================================

/// Why the last swmm_gpkg_open() of this thread returned no handle.
static thread_local std::string open_error;

extern "C" {

// ---------- Lifecycle -------------------------------------------------------

SWMM_ENGINE_API SWMM_Gpkg swmm_gpkg_open(const char* path) {
    if (!path)
        return nullptr;
    open_error.clear();
    try {
        std::unique_ptr<Hdf5Project> project;
        if (isHdf5Project(path)) {
            project = openHdf5Project(path);
        } else if (std::string(path).ends_with(".h5")) {
            auto results = openResultsFile(path);
            auto* h = new GpkgHandle();
            h->db = std::move(results);
            return h;
        }
        auto* h = new GpkgHandle();
        // Default flags are SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE.
        // Matches the contract used by GeoPackageOutputPlugin / GeoPackageWriter
        // and the Python binding's "open creates file" semantics
        // (see python/tests/engine/test_geopackage.py::test_open_creates_file).
        h->db = open_database(project ? project->workingFile() : path);
        h->project = std::move(project);
        // Idempotent: create_schema / populate_default_variables use
        // CREATE TABLE IF NOT EXISTS and write only catalog labels that differ,
        // so this is a no-op on an already-initialised GeoPackage.
        // The working file of an HDF5 project has had it.
        if (!h->project) {
            create_schema(h->db.get());
            populate_default_variables(h->db.get());
        }
        return h;
    } catch (const std::exception& e) {
        open_error = e.what();
        return nullptr;
    }
}

SWMM_ENGINE_API void swmm_gpkg_close(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return;
    auto* h = as_handle(gpkg);
    if (h->in_transaction) {
        sqlite3_exec(h->db.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    h->db.reset();
    delete h;
}

SWMM_ENGINE_API const char* swmm_gpkg_last_error(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return open_error.c_str();
    return as_handle(gpkg)->error_msg.c_str();
}

// ---------- Transactions ----------------------------------------------------

SWMM_ENGINE_API int swmm_gpkg_begin(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    if (h->in_transaction) {
        h->error_msg = "Transaction already active";
        return SWMM_GPKG_ERR;
    }
    try {
        exec(h->db.get(), "BEGIN IMMEDIATE");
        h->in_transaction = true;
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_commit(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    if (!h->in_transaction) {
        h->error_msg = "No active transaction";
        return SWMM_GPKG_ERR;
    }
    try {
        exec(h->db.get(), "COMMIT");
        h->in_transaction = false;
        if (h->project)
            h->project->store();
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_rollback(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    if (!h->in_transaction)
        return SWMM_GPKG_OK; // no-op
    try {
        exec(h->db.get(), "ROLLBACK");
        h->in_transaction = false;
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Registration ----------------------------------------------------

SWMM_ENGINE_API int swmm_gpkg_register(const char* license_key, const char* organization,
                                       const char* contact_email, const char* deployment_id) {
    RegistrationInfo info;
    info.license_key = safe_str(license_key);
    info.organization = safe_str(organization);
    info.contact_email = safe_str(contact_email);
    info.deployment_id = safe_str(deployment_id);
    return GeoPackagePluginInfo::instance().register_plugin(info) ? 1 : 0;
}

SWMM_ENGINE_API int swmm_gpkg_is_registered(void) {
    return GeoPackagePluginInfo::instance().registered() ? 1 : 0;
}

// ---------- Read: Simulation metadata ---------------------------------------

SWMM_ENGINE_API int swmm_gpkg_simulation_count(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return -1;
    try {
        return count_query(as_handle(gpkg)->db.get(),
                           "SELECT count(*) FROM simulations WHERE status IS NOT 'model' AND "
                           "status IS NOT 'snapshot'");
    } catch (...) {
        return -1;
    }
}

SWMM_ENGINE_API int swmm_gpkg_simulation_id(SWMM_Gpkg gpkg, int index, char* buf, int bufsz) {
    if (!gpkg || !buf || bufsz <= 0)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(h->db.get(),
                            "SELECT simulation_id FROM simulations WHERE status IS NOT 'model' "
                            "AND status IS NOT 'snapshot' ORDER BY created_at LIMIT 1 OFFSET ?");
        bind_int(stmt.get(), 1, index);
        if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            std::string id = column_text(stmt.get(), 0);
            std::strncpy(buf, id.c_str(), static_cast<size_t>(bufsz - 1));
            buf[bufsz - 1] = '\0';
            return SWMM_GPKG_OK;
        }
        return SWMM_GPKG_ERR;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Read: Model object counts ---------------------------------------

SWMM_ENGINE_API int swmm_gpkg_node_count(SWMM_Gpkg gpkg, const char* sim_id) {
    if (!gpkg || !sim_id)
        return -1;
    try {
        sqlite3* db = as_handle(gpkg)->db.get();
        return count_query(
            db, "SELECT count(*) FROM nodes WHERE simulation_id = ?",
            scn::detail::heldBy(db, scn::modelPartition(db, sim_id), "nodes").c_str());
    } catch (...) {
        return -1;
    }
}

SWMM_ENGINE_API int swmm_gpkg_link_count(SWMM_Gpkg gpkg, const char* sim_id) {
    if (!gpkg || !sim_id)
        return -1;
    try {
        sqlite3* db = as_handle(gpkg)->db.get();
        return count_query(
            db, "SELECT count(*) FROM links WHERE simulation_id = ?",
            scn::detail::heldBy(db, scn::modelPartition(db, sim_id), "links").c_str());
    } catch (...) {
        return -1;
    }
}

SWMM_ENGINE_API int swmm_gpkg_subcatch_count(SWMM_Gpkg gpkg, const char* sim_id) {
    if (!gpkg || !sim_id)
        return -1;
    try {
        sqlite3* db = as_handle(gpkg)->db.get();
        return count_query(
            db, "SELECT count(*) FROM subcatchments WHERE simulation_id = ?",
            scn::detail::heldBy(db, scn::modelPartition(db, sim_id), "subcatchments").c_str());
    } catch (...) {
        return -1;
    }
}

SWMM_ENGINE_API int swmm_gpkg_gage_count(SWMM_Gpkg gpkg, const char* sim_id) {
    if (!gpkg || !sim_id)
        return -1;
    try {
        sqlite3* db = as_handle(gpkg)->db.get();
        return count_query(
            db, "SELECT count(*) FROM rain_gages WHERE simulation_id = ?",
            scn::detail::heldBy(db, scn::modelPartition(db, sim_id), "rain_gages").c_str());
    } catch (...) {
        return -1;
    }
}

SWMM_ENGINE_API int swmm_gpkg_topology_edge_count(SWMM_Gpkg gpkg, const char* sim_id) {
    if (!gpkg || !sim_id)
        return -1;
    try {
        sqlite3* db = as_handle(gpkg)->db.get();
        return count_query(
            db, "SELECT count(*) FROM node_links WHERE simulation_id = ?",
            scn::detail::heldBy(db, scn::modelPartition(db, sim_id), "node_links").c_str());
    } catch (...) {
        return -1;
    }
}

SWMM_ENGINE_API int swmm_gpkg_variable_count(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return -1;
    try {
        return count_query(as_handle(gpkg)->db.get(), "SELECT count(*) FROM variables");
    } catch (...) {
        return -1;
    }
}

// ---------- Read: Result timeseries -----------------------------------------

SWMM_ENGINE_API int swmm_gpkg_result_ts_count(SWMM_Gpkg gpkg, const char* simulation_id,
                                              const char* object_type, const char* object_id,
                                              const char* variable_name) {
    if (!gpkg || !simulation_id || !object_type || !object_id || !variable_name)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        int vid = lookup_variable_id(h->db.get(), variable_name, object_type);
        if (vid < 0)
            return 0;
        return seriesLength(h->db.get(), simulation_id, object_type, object_id, vid);
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_read_result_ts(SWMM_Gpkg gpkg, const char* simulation_id,
                                             const char* object_type, const char* object_id,
                                             const char* variable_name, double* times,
                                             double* values, int max_count) {
    if (!gpkg || !simulation_id || !object_type || !object_id || !variable_name || !times ||
        !values || max_count <= 0)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        int vid = lookup_variable_id(h->db.get(), variable_name, object_type);
        if (vid < 0) {
            h->error_msg = "Unknown variable";
            return 0;
        }

        return readSeries(h->db.get(), simulation_id, object_type, object_id, vid, times, values,
                          max_count);
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_read_result_part_ts(SWMM_Gpkg gpkg, const char* simulation_id,
                                                  const char* object_type, const char* object_id,
                                                  const char* sub_id, const char* variable_name,
                                                  double* times, double* values, int max_count) {
    if (!gpkg || !simulation_id || !object_type || !object_id || !variable_name || !times ||
        !values || max_count <= 0)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        const int vid = lookup_variable_id(h->db.get(), variable_name, object_type);
        if (vid < 0) {
            h->error_msg = "Unknown variable";
            return 0;
        }
        return readSeries(h->db.get(), simulation_id, object_type, object_id, vid, times, values,
                          max_count, sub_id ? sub_id : "");
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Read: What a run reports ----------------------------------------

SWMM_ENGINE_API int swmm_gpkg_result_objects(SWMM_Gpkg gpkg, const char* simulation_id,
                                             const char* object_type, SWMM_GpkgResultObjects* out) {
    if (out)
        *out = nullptr;
    if (!gpkg || !simulation_id || !object_type || !out)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        *out =
            new std::vector<ResultObject>(resultObjects(h->db.get(), simulation_id, object_type));
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_result_object_count(SWMM_GpkgResultObjects objects) {
    return objects ? static_cast<int>(static_cast<std::vector<ResultObject>*>(objects)->size())
                   : -1;
}

SWMM_ENGINE_API int swmm_gpkg_result_object_get(SWMM_GpkgResultObjects objects, int index,
                                                SWMM_GpkgResultObject* out) {
    if (!objects || !out || index < 0 || index >= swmm_gpkg_result_object_count(objects))
        return SWMM_GPKG_ERR;
    const auto& object =
        (*static_cast<std::vector<ResultObject>*>(objects))[static_cast<std::size_t>(index)];
    out->object_id = object.id.c_str();
    out->sub_id = object.sub_id.empty() ? nullptr : object.sub_id.c_str();
    return SWMM_GPKG_OK;
}

SWMM_ENGINE_API void swmm_gpkg_result_objects_free(SWMM_GpkgResultObjects objects) {
    delete static_cast<std::vector<ResultObject>*>(objects);
}

SWMM_ENGINE_API int swmm_gpkg_result_variables(SWMM_Gpkg gpkg, const char* simulation_id,
                                               const char* object_type,
                                               SWMM_GpkgResultVariables* out) {
    if (out)
        *out = nullptr;
    if (!gpkg || !simulation_id || !object_type || !out)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        *out = new std::vector<ResultVariable>(
            resultVariables(h->db.get(), simulation_id, object_type));
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_result_variable_count(SWMM_GpkgResultVariables variables) {
    return variables
               ? static_cast<int>(static_cast<std::vector<ResultVariable>*>(variables)->size())
               : -1;
}

SWMM_ENGINE_API int swmm_gpkg_result_variable_get(SWMM_GpkgResultVariables variables, int index,
                                                  SWMM_GpkgResultVariable* out) {
    if (!variables || !out || index < 0 || index >= swmm_gpkg_result_variable_count(variables))
        return SWMM_GPKG_ERR;
    const auto& variable =
        (*static_cast<std::vector<ResultVariable>*>(variables))[static_cast<std::size_t>(index)];
    out->name = variable.name.c_str();
    out->category = variable.category.c_str();
    out->units = variable.units.empty() ? nullptr : variable.units.c_str();
    out->units_us = variable.units_us.empty() ? nullptr : variable.units_us.c_str();
    return SWMM_GPKG_OK;
}

SWMM_ENGINE_API void swmm_gpkg_result_variables_free(SWMM_GpkgResultVariables variables) {
    delete static_cast<std::vector<ResultVariable>*>(variables);
}

SWMM_ENGINE_API int swmm_gpkg_read_result_times(SWMM_Gpkg gpkg, const char* simulation_id,
                                                double* times, int max_count) {
    if (!gpkg || !simulation_id || (times && max_count < 0))
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        const auto dates = resultTimes(h->db.get(), simulation_id);
        if (!times)
            return static_cast<int>(dates.size());
        const auto n = std::min(dates.size(), static_cast<std::size_t>(max_count));
        std::copy_n(dates.begin(), n, times);
        return static_cast<int>(n);
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_read_result_step(SWMM_Gpkg gpkg, const char* simulation_id,
                                               const char* object_type, const char* variable_name,
                                               int step, double* values, int max_count) {
    if (!gpkg || !simulation_id || !object_type || !variable_name || !values || max_count <= 0)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        const int vid = lookup_variable_id(h->db.get(), variable_name, object_type);
        if (vid < 0) {
            h->error_msg = "Unknown variable";
            return 0;
        }
        const auto row = readStep(h->db.get(), simulation_id, object_type, vid, step);
        const auto n = std::min(row.size(), static_cast<std::size_t>(max_count));
        std::copy_n(row.begin(), n, values);
        return static_cast<int>(n);
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_run_facts(SWMM_Gpkg gpkg, const char* simulation_id,
                                        SWMM_GpkgRunFacts* out) {
    if (!gpkg || !simulation_id || !out)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        sqlite3* db = h->db.get();
        auto run = prepare(db, "SELECT status, engine_version, continuity_error_runoff, "
                               "continuity_error_flow, continuity_error_quality FROM simulations "
                               "WHERE simulation_id = ?");
        bind_text(run.get(), 1, simulation_id);
        if (sqlite3_step(run.get()) != SQLITE_ROW) {
            h->error_msg = "Unknown run";
            return SWMM_GPKG_ERR;
        }
        constexpr double kNone = std::numeric_limits<double>::quiet_NaN();
        auto number = [&](sqlite3_stmt* s, int column) {
            return column_is_null(s, column) ? kNone : column_double(s, column);
        };
        SWMM_GpkgRunFacts facts{};
        std::strncpy(facts.status, column_text(run.get(), 0).c_str(), sizeof facts.status - 1);
        std::strncpy(facts.engine_version, column_text(run.get(), 1).c_str(),
                     sizeof facts.engine_version - 1);
        facts.continuity_error_runoff = number(run.get(), 2);
        facts.continuity_error_flow = number(run.get(), 3);
        facts.continuity_error_quality = number(run.get(), 4);
        // The options are those of the model the run used.
        auto option = prepare(db, "SELECT CAST(value AS REAL) FROM options WHERE simulation_id = ? "
                                  "AND key = ?");
        const std::string holder =
            scn::detail::heldBy(db, scn::modelPartition(db, simulation_id), "options");
        auto optionValue = [&](const char* key) {
            sqlite3_reset(option.get());
            bind_text(option.get(), 1, holder);
            bind_text(option.get(), 2, key);
            return sqlite3_step(option.get()) == SQLITE_ROW ? number(option.get(), 0) : kNone;
        };
        facts.start_date = optionValue("START_DATE");
        facts.end_date = optionValue("END_DATE");
        facts.report_step = optionValue("REPORT_STEP");
        const double units = optionValue("FLOW_UNITS");
        facts.flow_units = std::isnan(units) ? -1 : static_cast<int>(units);
        // A run whose results file is missing, or still being written, has no steps to read.
        try {
            facts.step_count = static_cast<int>(resultTimes(db, simulation_id).size());
        } catch (const std::exception& e) {
            h->error_msg = e.what();
        }
        *out = facts;
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_run_surface_file(SWMM_Gpkg gpkg, const char* simulation_id, char* buf,
                                               int bufsz) {
    if (!gpkg || !simulation_id || (buf && bufsz <= 0))
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        std::string file = gpkg::resultsFileOf(h->db.get(), simulation_id);
        if (!file.empty())
            file = surfaceFileFor(file);
        if (std::error_code ec; !file.empty() && !std::filesystem::exists(io::utf8_path(file), ec))
            file.clear();
        if (buf) {
            const std::size_t n = std::min(file.size(), static_cast<std::size_t>(bufsz - 1));
            std::memcpy(buf, file.data(), n);
            buf[n] = '\0';
        }
        return static_cast<int>(file.size());
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Read: Summary statistics ----------------------------------------

SWMM_ENGINE_API int swmm_gpkg_read_summary(SWMM_Gpkg gpkg, const char* simulation_id,
                                           const char* object_type, const char* object_id,
                                           const char* variable_name, double* value) {
    if (!gpkg || !simulation_id || !object_type || !object_id || !variable_name || !value)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        int vid = lookup_variable_id(h->db.get(), variable_name, object_type);
        if (vid < 0)
            return SWMM_GPKG_ERR;

        auto stmt = prepare(
            h->db.get(),
            "SELECT value FROM result_summary "
            "WHERE simulation_id = ? AND object_type = ? AND object_id = ? AND variable_id = ?");
        bind_text(stmt.get(), 1, simulation_id);
        bind_text(stmt.get(), 2, object_type);
        bind_text(stmt.get(), 3, object_id);
        bind_int(stmt.get(), 4, vid);
        if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            *value = column_double(stmt.get(), 0);
            return SWMM_GPKG_OK;
        }
        h->error_msg = "Summary value not found";
        return SWMM_GPKG_ERR;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Read: What controls did during a run ---------------------------

namespace {

struct ControlActionRow {
    long long seq = 0;
    double elapsed = 0.0, date = 0.0, before = 0.0, after = 0.0;
    std::string link, source, rule, kind;
};
struct ControlActionList {
    std::vector<ControlActionRow> rows;
};
struct RunEventRow {
    long long seq = 0;
    double elapsed = 0.0, date = 0.0;
    std::string call, rule, before, after;
};
struct RunEventList {
    std::vector<RunEventRow> rows;
};

bool has_table(sqlite3* db, const char* table) {
    auto s = prepare(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
    bind_text(s.get(), 1, table);
    return sqlite3_step(s.get()) == SQLITE_ROW;
}

/// Stored text, or NULL for none (the writer stores an empty string as NULL).
const char* or_null(const std::string& s) {
    return s.empty() ? nullptr : s.c_str();
}

} // namespace

SWMM_ENGINE_API int swmm_gpkg_control_actions(SWMM_Gpkg gpkg, const char* simulation_id,
                                              SWMM_GpkgControlActions* out) {
    if (out)
        *out = nullptr;
    if (!gpkg || !simulation_id || !out)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto list = std::make_unique<ControlActionList>();
        if (has_table(h->db.get(), "result_control_actions")) {
            auto s = prepare(h->db.get(),
                             "SELECT seq, elapsed_seconds, date_time, link_id, source, rule_name, "
                             "action_kind, setting_before, setting_after FROM "
                             "result_control_actions WHERE simulation_id = ? ORDER BY seq");
            bind_text(s.get(), 1, simulation_id);
            while (sqlite3_step(s.get()) == SQLITE_ROW) {
                ControlActionRow row;
                row.seq = sqlite3_column_int64(s.get(), 0);
                row.elapsed = column_double(s.get(), 1);
                row.date = column_double(s.get(), 2);
                row.link = column_text(s.get(), 3);
                row.source = column_text(s.get(), 4);
                row.rule = column_text(s.get(), 5);
                row.kind = column_text(s.get(), 6);
                row.before = column_double(s.get(), 7);
                row.after = column_double(s.get(), 8);
                list->rows.push_back(std::move(row));
            }
        }
        *out = list.release();
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_control_action_count(SWMM_GpkgControlActions actions) {
    return actions ? static_cast<int>(static_cast<ControlActionList*>(actions)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_gpkg_control_action_get(SWMM_GpkgControlActions actions, int index,
                                                 SWMM_GpkgControlAction* out) {
    if (!actions || !out || index < 0 || index >= swmm_gpkg_control_action_count(actions))
        return SWMM_GPKG_ERR;
    const auto& row =
        static_cast<ControlActionList*>(actions)->rows[static_cast<std::size_t>(index)];
    out->seq = row.seq;
    out->elapsed_seconds = row.elapsed;
    out->date = row.date;
    out->link_id = or_null(row.link);
    out->source = row.source.c_str();
    out->rule_name = or_null(row.rule);
    out->kind = row.kind.c_str();
    out->before = row.before;
    out->after = row.after;
    return SWMM_GPKG_OK;
}

SWMM_ENGINE_API void swmm_gpkg_control_actions_free(SWMM_GpkgControlActions actions) {
    delete static_cast<ControlActionList*>(actions);
}

SWMM_ENGINE_API int swmm_gpkg_read_part_summary(SWMM_Gpkg gpkg, const char* simulation_id,
                                                const char* object_type, const char* object_id,
                                                const char* sub_id, const char* variable_name,
                                                double* value) {
    if (!sub_id || !*sub_id)
        return swmm_gpkg_read_summary(gpkg, simulation_id, object_type, object_id, variable_name,
                                      value);
    if (!gpkg || !simulation_id || !object_type || !object_id || !variable_name || !value)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        const int vid = lookup_variable_id(h->db.get(), variable_name, object_type);
        // A file no newer engine has run into has no such table.
        if (vid >= 0 && has_table(h->db.get(), "result_part_summary")) {
            auto stmt = prepare(h->db.get(),
                                "SELECT value FROM result_part_summary WHERE simulation_id = ? "
                                "AND object_type = ? AND object_id = ? AND sub_id = ? AND "
                                "variable_id = ?");
            bind_text(stmt.get(), 1, simulation_id);
            bind_text(stmt.get(), 2, object_type);
            bind_text(stmt.get(), 3, object_id);
            bind_text(stmt.get(), 4, sub_id);
            bind_int(stmt.get(), 5, vid);
            if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                *value = column_double(stmt.get(), 0);
                return SWMM_GPKG_OK;
            }
        }
        h->error_msg = "Summary value not found";
        return SWMM_GPKG_ERR;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_run_events(SWMM_Gpkg gpkg, const char* simulation_id,
                                         SWMM_GpkgRunEvents* out) {
    if (out)
        *out = nullptr;
    if (!gpkg || !simulation_id || !out)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto list = std::make_unique<RunEventList>();
        if (has_table(h->db.get(), "result_run_events")) {
            auto s = prepare(h->db.get(),
                             "SELECT seq, elapsed_seconds, date_time, api_call, rule_name, "
                             "rule_text_before, rule_text_after FROM result_run_events WHERE "
                             "simulation_id = ? ORDER BY seq");
            bind_text(s.get(), 1, simulation_id);
            while (sqlite3_step(s.get()) == SQLITE_ROW) {
                RunEventRow row;
                row.seq = sqlite3_column_int64(s.get(), 0);
                row.elapsed = column_double(s.get(), 1);
                row.date = column_double(s.get(), 2);
                row.call = column_text(s.get(), 3);
                row.rule = column_text(s.get(), 4);
                row.before = column_text(s.get(), 5);
                row.after = column_text(s.get(), 6);
                list->rows.push_back(std::move(row));
            }
        }
        *out = list.release();
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_run_event_count(SWMM_GpkgRunEvents events) {
    return events ? static_cast<int>(static_cast<RunEventList*>(events)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_gpkg_run_event_get(SWMM_GpkgRunEvents events, int index,
                                            SWMM_GpkgRunEvent* out) {
    if (!events || !out || index < 0 || index >= swmm_gpkg_run_event_count(events))
        return SWMM_GPKG_ERR;
    const auto& row = static_cast<RunEventList*>(events)->rows[static_cast<std::size_t>(index)];
    out->seq = row.seq;
    out->elapsed_seconds = row.elapsed;
    out->date = row.date;
    out->call = row.call.c_str();
    out->rule_name = or_null(row.rule);
    out->rule_text_before = or_null(row.before);
    out->rule_text_after = or_null(row.after);
    return SWMM_GPKG_OK;
}

SWMM_ENGINE_API void swmm_gpkg_run_events_free(SWMM_GpkgRunEvents events) {
    delete static_cast<RunEventList*>(events);
}

// ---------- Write: Observed data (the only writable section) ----------------

SWMM_ENGINE_API int swmm_gpkg_create_observed_series(SWMM_Gpkg gpkg, const char* name,
                                                     const char* variable_name,
                                                     const char* object_type, const char* object_id,
                                                     const char* source, const char* units) {
    if (!gpkg || !name || !variable_name)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        std::string obj_type = object_type ? object_type : "NODE";
        int vid = lookup_variable_id(h->db.get(), variable_name, obj_type.c_str());
        if (vid < 0) {
            // Create a new variable entry for this observed measurement, its units as given
            // for a US and an SI model alike.
            auto ins = prepare(h->db.get(), "INSERT INTO variables (name, object_type, category, "
                                            "units, units_us) VALUES (?, ?, 'STATE', ?, ?)");
            bind_text(ins.get(), 1, variable_name);
            bind_text(ins.get(), 2, obj_type);
            bind_text(ins.get(), 3, safe_str(units));
            bind_text(ins.get(), 4, safe_str(units));
            if (sqlite3_step(ins.get()) != SQLITE_DONE) {
                h->error_msg = sqlite3_errmsg(h->db.get());
                return SWMM_GPKG_ERR;
            }
            vid = static_cast<int>(sqlite3_last_insert_rowid(h->db.get()));
        }

        auto stmt =
            prepare(h->db.get(), "INSERT INTO observed_series "
                                 "(name, variable_id, object_type, object_id, source, units) "
                                 "VALUES (?, ?, ?, ?, ?, ?)");
        bind_text(stmt.get(), 1, name);
        bind_int(stmt.get(), 2, vid);
        if (object_type)
            bind_text(stmt.get(), 3, object_type);
        else
            bind_null(stmt.get(), 3);
        if (object_id)
            bind_text(stmt.get(), 4, object_id);
        else
            bind_null(stmt.get(), 4);
        if (source)
            bind_text(stmt.get(), 5, source);
        else
            bind_null(stmt.get(), 5);
        if (units)
            bind_text(stmt.get(), 6, units);
        else
            bind_null(stmt.get(), 6);
        // A failed insert (e.g. UNIQUE violation on name) previously went
        // unchecked, and sqlite3_last_insert_rowid() then returned a stale or
        // zero rowid — callers wrote observed values into a bogus series_id.
        if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
            h->error_msg = sqlite3_errmsg(h->db.get());
            return SWMM_GPKG_ERR;
        }

        return static_cast<int>(sqlite3_last_insert_rowid(h->db.get()));
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_write_observed_value(SWMM_Gpkg gpkg, int series_id,
                                                   const char* timestamp, double value,
                                                   const char* quality_flag) {
    if (!gpkg || !timestamp)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(
            h->db.get(), "INSERT INTO observed_values (series_id, timestamp, value, quality_flag) "
                         "VALUES (?, ?, ?, ?)");
        bind_int(stmt.get(), 1, series_id);
        bind_text(stmt.get(), 2, timestamp);
        bind_double(stmt.get(), 3, value);
        if (quality_flag)
            bind_text(stmt.get(), 4, quality_flag);
        else
            bind_null(stmt.get(), 4);
        if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
            h->error_msg = sqlite3_errmsg(h->db.get());
            return SWMM_GPKG_ERR;
        }
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_write_observed_values(SWMM_Gpkg gpkg, int series_id,
                                                    const char** timestamps, const double* values,
                                                    const char** quality_flags, int count) {
    if (!gpkg || !timestamps || !values || count <= 0)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(
            h->db.get(), "INSERT INTO observed_values (series_id, timestamp, value, quality_flag) "
                         "VALUES (?, ?, ?, ?)");

        for (int i = 0; i < count; ++i) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_int(stmt.get(), 1, series_id);
            bind_text(stmt.get(), 2, timestamps[i]);
            bind_double(stmt.get(), 3, values[i]);
            if (quality_flags && quality_flags[i])
                bind_text(stmt.get(), 4, quality_flags[i]);
            else
                bind_null(stmt.get(), 4);
            int rc = sqlite3_step(stmt.get());
            if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                h->error_msg = sqlite3_errmsg(h->db.get());
                return SWMM_GPKG_ERR;
            }
        }
        return SWMM_GPKG_OK;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Read: Observed data ---------------------------------------------

SWMM_ENGINE_API int swmm_gpkg_observed_series_count(SWMM_Gpkg gpkg) {
    if (!gpkg)
        return SWMM_GPKG_ERR;
    try {
        return count_query(as_handle(gpkg)->db.get(), "SELECT count(*) FROM observed_series");
    } catch (...) {
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_observed_value_count(SWMM_Gpkg gpkg, int series_id) {
    if (!gpkg)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt =
            prepare(h->db.get(), "SELECT count(*) FROM observed_values WHERE series_id = ?");
        bind_int(stmt.get(), 1, series_id);
        if (sqlite3_step(stmt.get()) == SQLITE_ROW)
            return column_int(stmt.get(), 0);
        return 0;
    } catch (...) {
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_read_observed_values(SWMM_Gpkg gpkg, int series_id, char* timestamps,
                                                   int ts_buf_len, double* values, int max_count) {
    if (!gpkg || !values || max_count <= 0)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(h->db.get(), "SELECT timestamp, value FROM observed_values "
                                         "WHERE series_id = ? ORDER BY timestamp LIMIT ?");
        bind_int(stmt.get(), 1, series_id);
        bind_int(stmt.get(), 2, max_count);

        int n = 0;
        while (sqlite3_step(stmt.get()) == SQLITE_ROW && n < max_count) {
            if (timestamps && ts_buf_len > 0) {
                std::string ts = column_text(stmt.get(), 0);
                char* dst = timestamps + n * ts_buf_len;
                std::strncpy(dst, ts.c_str(), static_cast<size_t>(ts_buf_len - 1));
                dst[ts_buf_len - 1] = '\0';
            }
            values[n] = column_double(stmt.get(), 1);
            ++n;
        }
        return n;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

// ---------- Read: Ad-hoc queries --------------------------------------------

SWMM_ENGINE_API int swmm_gpkg_query_int(SWMM_Gpkg gpkg, const char* sql) {
    if (!gpkg || !sql)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(h->db.get(), sql);
        if (sqlite3_step(stmt.get()) == SQLITE_ROW)
            return column_int(stmt.get(), 0);
        return SWMM_GPKG_ERR;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_query_double(SWMM_Gpkg gpkg, const char* sql, double* result) {
    if (!gpkg || !sql || !result)
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(h->db.get(), sql);
        if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            *result = column_double(stmt.get(), 0);
            return SWMM_GPKG_OK;
        }
        return SWMM_GPKG_ERR;
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

SWMM_ENGINE_API int swmm_gpkg_query_text(SWMM_Gpkg gpkg, const char* sql, char* buf, int bufsz) {
    if (!gpkg || !sql || (buf && bufsz <= 0))
        return SWMM_GPKG_ERR;
    auto* h = as_handle(gpkg);
    try {
        auto stmt = prepare(h->db.get(), sql);
        if (sqlite3_step(stmt.get()) != SQLITE_ROW)
            return SWMM_GPKG_ERR;
        const std::string value = column_text(stmt.get(), 0);
        if (buf) {
            const std::size_t n = std::min(value.size(), static_cast<std::size_t>(bufsz - 1));
            std::memcpy(buf, value.data(), n);
            buf[n] = '\0';
        }
        return static_cast<int>(value.size());
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_GPKG_ERR;
    }
}

} // extern "C"
