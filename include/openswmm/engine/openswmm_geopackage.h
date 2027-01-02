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
 * @file      openswmm_geopackage.h
 * @brief     OpenSWMM Engine — GeoPackage C API.
 *
 * @details Provides a C89-compatible API for interacting with GeoPackage files
 *          produced by the OpenSWMM engine. The API has two modes:
 *
 *          **Read-only access** to model definitions, simulation results, and
 *          summary statistics. These are written by the engine's plugin system
 *          (GeoPackageInputPlugin, GeoPackageOutputPlugin, GeoPackageReportPlugin)
 *          and are read by the domain-specific accessors. The low-level SQL
 *          helpers execute caller-provided statements without a read-only guard.
 *
 *          **Read-write access** to observed / sensor timeseries data. This API
 *          is designed for calibration and comparison workflows: import measured
 *          data from external sources, associate it with model objects, and
 *          query it alongside simulation results.
 *
 *          Transactions are available for bulk operations. Wrapping observed
 *          data imports in a transaction (swmm_gpkg_begin / swmm_gpkg_commit)
 *          speeds up inserts, because the rows are committed together.
 *
 *          This header is only available when compiled with
 *          OPENSWMM_WITH_GEOPACKAGE=ON. Link against openswmm_geopackage.
 *
 *          Usage:
 *          @code{.c}
 *          #include <openswmm/engine/openswmm_geopackage.h>
 *
 *          SWMM_Gpkg gpkg = swmm_gpkg_open("model.gpkg");
 *
 *          // Read model metadata
 *          int nn = swmm_gpkg_node_count(gpkg, "run_1");
 *
 *          // Read simulation results
 *          double values[100];
 *          double times[100];
 *          int n = swmm_gpkg_read_result_ts(gpkg, "run_1", "NODE", "J1",
 *                                            "depth", times, values, 100);
 *
 *          // Import observed data (in a transaction for speed)
 *          swmm_gpkg_begin(gpkg);
 *          int sid = swmm_gpkg_create_observed_series(gpkg, "USGS_flow",
 *                       "flow", "LINK", "C1", "USGS", "CMS");
 *          double ts_vals[] = {1.5, 2.3, 1.8};
 *          const char* ts_times[] = {"2026-01-15T08:00:00Z",
 *                                     "2026-01-15T09:00:00Z",
 *                                     "2026-01-15T10:00:00Z"};
 *          swmm_gpkg_write_observed_values(gpkg, sid, ts_times, ts_vals, NULL, 3);
 *          swmm_gpkg_commit(gpkg);
 *
 *          swmm_gpkg_close(gpkg);
 *          @endcode
 *
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_H
#define OPENSWMM_GEOPACKAGE_H

#include "openswmm_engine_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Opaque handle
 * ========================================================================= */

/** @brief Opaque handle to an open GeoPackage database. */
typedef void* SWMM_Gpkg;

/* =========================================================================
 * Return codes
 * ========================================================================= */

#define SWMM_GPKG_OK 0   /**< Success. */
#define SWMM_GPKG_ERR -1 /**< General error (call swmm_gpkg_last_error). */

/* =========================================================================
 * Lifecycle
 * ========================================================================= */

/**
 * @brief Open or create a writable GeoPackage and ensure its OpenSWMM schema exists.
 *
 * Uses SQLite READWRITE|CREATE and idempotently creates schema/default variable rows, so this is
 * not a read-only open even when the caller intends only to query. Model/result APIs below read
 * those tables; observed-series APIs perform user writes.
 *
 * An .h5 file a run wrote without a project ("org.hydrocouple.openswmm.plugins.hdf5" with an .h5
 * path) opens too: its one run reads as a run of a GeoPackage does. The file is only read, so
 * nothing written through the handle is kept.
 *
 * An .h5 model opens as a project, with its history and runs. The handle works on a database file
 * beside it, "<path>-history", which goes when the last handle in the process closes; what a call
 * changes is written into the .h5 before the call returns, or when the handle closes. A model
 * saved into the .h5 meanwhile becomes the working copy at the next open. One process at a time
 * can have it open.
 *
 * @param[in] path Non-null NUL-terminated database path, borrowed for the call. An absent file may
 *     be created, except an .h5 file.
 * @return Caller-owned handle, or NULL for a null path or caught database/schema-open failure;
 *     swmm_gpkg_last_error(NULL) then says why. Release with swmm_gpkg_close().
 */
SWMM_ENGINE_API SWMM_Gpkg swmm_gpkg_open(const char* path);

/**
 * @brief Roll back an outstanding transaction and delete the database handle.
 *
 * Attempts rollback when marked in a transaction, closes the database and frees its wrapper. Does
 * not report rollback failure.
 *
 * @param[in] gpkg Caller-owned handle, or NULL for a no-op. All borrowed diagnostics become
 *     invalid; do not use the handle afterward.
 */
SWMM_ENGINE_API void swmm_gpkg_close(SWMM_Gpkg gpkg);

/**
 * @brief Borrow the last stored handle diagnostic.
 *
 * Not every refusal stores a diagnostic and successful operations do not uniformly clear old text.
 * Use the operation return code as the primary result.
 *
 * @param[in] gpkg Live handle, or NULL to obtain an empty static string.
 * @return Borrowed NUL-terminated string; do not free it and copy before another operation replaces
 *     it or the handle is closed.
 */
SWMM_ENGINE_API const char* swmm_gpkg_last_error(SWMM_Gpkg gpkg);

/* =========================================================================
 * Transactions
 * ========================================================================= */

/**
 * @brief Begin an immediate SQLite transaction on this handle.
 *
 * Uses BEGIN IMMEDIATE. Further observed inserts share this transaction until commit/rollback;
 * closing the handle attempts rollback.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @return SWMM_GPKG_OK on success, SWMM_GPKG_ERR for null handle, an already active transaction or
 *     a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_begin(SWMM_Gpkg gpkg);

/**
 * @brief Commit this handle active transaction.
 *
 * The active flag clears only after successful commit; after refusal the caller can inspect the
 * diagnostic and roll back.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @return SWMM_GPKG_OK on success, SWMM_GPKG_ERR for null handle, no active transaction or a caught
 *     commit error.
 */
SWMM_ENGINE_API int swmm_gpkg_commit(SWMM_Gpkg gpkg);

/**
 * @brief Roll back this handle active transaction if one exists.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @return SWMM_GPKG_OK after rollback or when no transaction is active; SWMM_GPKG_ERR for null
 *     handle or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_rollback(SWMM_Gpkg gpkg);

/* =========================================================================
 * Registration
 * ========================================================================= */

/**
 * @brief Submit process-global GeoPackage plugin registration metadata.
 *
 * Does not take or return a database handle; registration does not itself open a file.
 *
 * @param[in] license_key Optional borrowed NUL-terminated registration key/token; NULL becomes
 *     empty.
 * @param[in] organization Optional borrowed organization name; NULL becomes empty.
 * @param[in] contact_email Optional borrowed contact email; NULL becomes empty.
 * @param[in] deployment_id Optional borrowed deployment identifier; NULL becomes empty.
 * @return 1 when the plugin registration hook accepts the copied metadata, otherwise 0.
 */
SWMM_ENGINE_API int swmm_gpkg_register(const char* license_key, const char* organization,
                                       const char* contact_email, const char* deployment_id);

/**
 * @brief Read process-global GeoPackage plugin registration state.
 * @return 1 when registered, otherwise 0.
 */
SWMM_ENGINE_API int swmm_gpkg_is_registered(void);

/* =========================================================================
 * Read: Simulation metadata
 * ========================================================================= */

/**
 * @brief Count stored simulation-run rows.
 *
 * A project model saved to the file has a row marked 'model' and is not counted.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @return Nonnegative count, or -1 for null handle/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_simulation_count(SWMM_Gpkg gpkg);

/**
 * @brief Copy one simulation-run ID in creation-time order.
 *
 * Saved project models are skipped, as in swmm_gpkg_simulation_count().
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] index Zero-based query offset. Supply a valid nonnegative index; ordering ties follow
 *     the database result order.
 * @param[out] buf Non-null caller-owned ID destination, NUL-terminated and silently truncated to
 *     bufsz-1 bytes.
 * @param[in] bufsz Positive byte capacity including NUL.
 * @return SWMM_GPKG_OK after copying a row; SWMM_GPKG_ERR for invalid buffer/handle, no row or
 *     caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_simulation_id(SWMM_Gpkg gpkg, int index, char* buf, int bufsz);

/* =========================================================================
 * Read: Model object counts
 * ========================================================================= */

/**
 * @brief Count node rows for one simulation.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @return Nonnegative row count (zero for an absent simulation key), or -1 for null
 *     arguments/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_node_count(SWMM_Gpkg gpkg, const char* simulation_id);
/**
 * @brief Count link rows for one simulation.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @return Nonnegative row count (zero for an absent simulation key), or -1 for null
 *     arguments/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_link_count(SWMM_Gpkg gpkg, const char* simulation_id);
/**
 * @brief Count subcatchment rows for one simulation.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @return Nonnegative row count (zero for an absent simulation key), or -1 for null
 *     arguments/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_subcatch_count(SWMM_Gpkg gpkg, const char* simulation_id);
/**
 * @brief Count rain-gage rows for one simulation.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @return Nonnegative row count (zero for an absent simulation key), or -1 for null
 *     arguments/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_gage_count(SWMM_Gpkg gpkg, const char* simulation_id);
/**
 * @brief Count node-link topology edge rows for one simulation.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @return Nonnegative row count (zero for an absent simulation key), or -1 for null
 *     arguments/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_topology_edge_count(SWMM_Gpkg gpkg, const char* simulation_id);
/**
 * @brief Count catalogue variables, including added observed-data variables.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @return Nonnegative count, or -1 for null handle/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_variable_count(SWMM_Gpkg gpkg);

/* =========================================================================
 * Read: Simulation result timeseries
 * ========================================================================= */

/**
 * @brief Copy the first time-ordered result rows for one simulation/object/variable.
 *
 * Ordered by elapsed_time; ties follow query order. Does not interpolate, transform units or report
 * an additional required size. On failure earlier rows may already have been copied.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @param[in] object_type Non-null object category token as stored (for example NODE, LINK, SUBCATCH
 *     or SYSTEM); matched by the database query.
 * @param[in] object_id Non-null NUL-terminated object ID as stored.
 * @param[in] variable_name Non-null NUL-terminated variable name resolved with object_type in the
 *     variable catalogue.
 * @param[out] times Non-null caller-owned max_count-double array for report dates: days since
 *     12/30/1899 (the elapsed_time column holds the date, not elapsed seconds).
 * @param[out] values Non-null caller-owned max_count-double array for stored values, in the run's
 *     display units: the catalog's units label for an SI run, units_us for a US run, and a flow in
 *     the model's FLOW_UNITS. No conversion here.
 * @param[in] max_count Positive array capacity/SQL row limit.
 * @return Number of rows copied (>=0), or SWMM_GPKG_ERR for null required arguments/nonpositive
 *     capacity/caught query error. An unknown variable sets a diagnostic and returns 0.
 */
SWMM_ENGINE_API int swmm_gpkg_read_result_ts(SWMM_Gpkg gpkg, const char* simulation_id,
                                             const char* object_type, const char* object_id,
                                             const char* variable_name, double* times,
                                             double* values, int max_count);

/**
 * @brief Count result rows for one simulation/object/variable key.
 *
 * Use to allocate result arrays; count and later read are separate database queries and can observe
 * intervening writes.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @param[in] object_type Non-null object category token as stored (for example NODE, LINK, SUBCATCH
 *     or SYSTEM); matched by the database query.
 * @param[in] object_id Non-null NUL-terminated object ID as stored.
 * @param[in] variable_name Non-null NUL-terminated variable name resolved with object_type in the
 *     variable catalogue.
 * @return Nonnegative row count, including zero for an unknown variable or no matches;
 *     SWMM_GPKG_ERR for null required arguments or a caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_result_ts_count(SWMM_Gpkg gpkg, const char* simulation_id,
                                              const char* object_type, const char* object_id,
                                              const char* variable_name);

/**
 * @brief Read one series of a part of an object.
 *
 * For the optional series of [REPORT] SERIES: object type RDII holds a node's flow by unit
 * hydrograph group, COVERAGE a subcatchment's buildup and washoff by land use.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID.
 * @param[in] object_type Non-null object type, as for swmm_gpkg_result_objects().
 * @param[in] object_id Non-null object ID.
 * @param[in] sub_id The part, as swmm_gpkg_result_object_get() gives it; NULL or empty reads the
 *     object itself, as swmm_gpkg_read_result_ts() does.
 * @param[in] variable_name Non-null variable name, for example rdii_flow or washoff:TSS.
 * @param[out] times Non-null max_count-double array for report dates, days since 12/30/1899.
 * @param[out] values Non-null max_count-double array, in the run's display units.
 * @param[in] max_count Positive array capacity; the run's step count is enough.
 * @return Steps copied, 0 when the run has no such series; SWMM_GPKG_ERR for null required
 *     arguments, a nonpositive capacity or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_read_result_part_ts(SWMM_Gpkg gpkg, const char* simulation_id,
                                                  const char* object_type, const char* object_id,
                                                  const char* sub_id, const char* variable_name,
                                                  double* times, double* values, int max_count);

/**
 * @brief Read one summary value of a part of an object.
 *
 * RDII has rdii_volume (ft3) and rdii_peak (cfs); COVERAGE has `total_washoff:<pollutant>` and
 * `remaining_buildup:<pollutant>`, in kg or lbs, or a number of counts.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID.
 * @param[in] object_type Non-null object type.
 * @param[in] object_id Non-null object ID.
 * @param[in] sub_id The part; NULL or empty reads swmm_gpkg_read_summary()'s value.
 * @param[in] variable_name Non-null variable name.
 * @param[out] value Non-null; unchanged unless found.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR when the value is not found or an argument is null.
 */
SWMM_ENGINE_API int swmm_gpkg_read_part_summary(SWMM_Gpkg gpkg, const char* simulation_id,
                                                const char* object_type, const char* object_id,
                                                const char* sub_id, const char* variable_name,
                                                double* value);

/** @brief Opaque list of the objects a run reports; free with swmm_gpkg_result_objects_free(). */
typedef void* SWMM_GpkgResultObjects;

/** @brief One object a run reports. Strings are owned by the list. */
typedef struct SWMM_GpkgResultObject {
    const char* object_id; /**< The object's ID as swmm_gpkg_read_result_ts() takes it. */
    const char* sub_id;    /**< The part of the object; NULL for the object itself. */
} SWMM_GpkgResultObject;

/**
 * @brief List the objects of one type a run reports.
 *
 * In the model's order; by ID for a run stored by an engine before GeoPackage schema 1.4.0.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID; an unknown one gives an empty list.
 * @param[in] object_type Non-null NODE, LINK, SUBCATCH or SYSTEM.
 * @param[out] out Non-null; the list on success, NULL otherwise.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for null arguments or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_result_objects(SWMM_Gpkg gpkg, const char* simulation_id,
                                             const char* object_type, SWMM_GpkgResultObjects* out);

/** @brief Number of objects; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_gpkg_result_object_count(SWMM_GpkgResultObjects objects);

/**
 * @brief Read one object of the list.
 * @param[in] objects List from swmm_gpkg_result_objects().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for a NULL argument or an index out of range.
 */
SWMM_ENGINE_API int swmm_gpkg_result_object_get(SWMM_GpkgResultObjects objects, int index,
                                                SWMM_GpkgResultObject* out);

/** @brief Free a list from swmm_gpkg_result_objects(); NULL is ignored. */
SWMM_ENGINE_API void swmm_gpkg_result_objects_free(SWMM_GpkgResultObjects objects);

/** @brief Opaque list of a run's variables; free with swmm_gpkg_result_variables_free(). */
typedef void* SWMM_GpkgResultVariables;

/** @brief One variable a run reports. Strings are owned by the list. */
typedef struct SWMM_GpkgResultVariable {
    const char* name;     /**< The name as swmm_gpkg_read_result_ts() takes it. */
    const char* category; /**< The catalog's category, e.g. STATE, FLUX or QUALITY. */
    const char* units;    /**< Units of the values of an SI run; NULL when the catalog has none. */
    const char* units_us; /**< Units of the values of a US run; NULL when the catalog has none. */
} SWMM_GpkgResultVariable;

/**
 * @brief List the variables a run reports for one object type.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID; an unknown one gives an empty list.
 * @param[in] object_type Non-null NODE, LINK, SUBCATCH or SYSTEM.
 * @param[out] out Non-null; the list on success, NULL otherwise.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for null arguments or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_result_variables(SWMM_Gpkg gpkg, const char* simulation_id,
                                               const char* object_type,
                                               SWMM_GpkgResultVariables* out);

/** @brief Number of variables; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_gpkg_result_variable_count(SWMM_GpkgResultVariables variables);

/**
 * @brief Read one variable of the list.
 * @param[in] variables List from swmm_gpkg_result_variables().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for a NULL argument or an index out of range.
 */
SWMM_ENGINE_API int swmm_gpkg_result_variable_get(SWMM_GpkgResultVariables variables, int index,
                                                  SWMM_GpkgResultVariable* out);

/** @brief Free a list from swmm_gpkg_result_variables(); NULL is ignored. */
SWMM_ENGINE_API void swmm_gpkg_result_variables_free(SWMM_GpkgResultVariables variables);

/**
 * @brief Read a run's report dates.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID; an unknown one has no dates.
 * @param[out] times Caller-owned max_count-double array for days since 12/30/1899, or NULL to
 *     count only.
 * @param[in] max_count Array capacity; ignored when times is NULL.
 * @return Dates copied, or the run's dates when times is NULL; SWMM_GPKG_ERR for null required
 *     arguments, a negative capacity or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_read_result_times(SWMM_Gpkg gpkg, const char* simulation_id,
                                                double* times, int max_count);

/**
 * @brief Read one variable of every reported object of a type at one report step.
 *
 * Values follow swmm_gpkg_result_objects() and are in the run's display units, as
 * swmm_gpkg_read_result_ts() gives them. One the run does not hold is NaN.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID.
 * @param[in] object_type Non-null NODE, LINK, SUBCATCH or SYSTEM.
 * @param[in] variable_name Non-null variable name.
 * @param[in] step Report step, from 0; its date is entry step of swmm_gpkg_read_result_times().
 * @param[out] values Non-null caller-owned max_count-double array.
 * @param[in] max_count Positive array capacity.
 * @return Values copied, 0 when the run has no such variable or step; SWMM_GPKG_ERR for null
 *     arguments, a nonpositive capacity or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_read_result_step(SWMM_Gpkg gpkg, const char* simulation_id,
                                               const char* object_type, const char* variable_name,
                                               int step, double* values, int max_count);

/** @brief What a run was and how it ended. A number the file does not hold is NaN. */
typedef struct SWMM_GpkgRunFacts {
    double start_date;               /**< Days since 12/30/1899. */
    double end_date;                 /**< Days since 12/30/1899. */
    double report_step;              /**< Seconds. */
    double continuity_error_runoff;  /**< Percent. */
    double continuity_error_flow;    /**< Percent. */
    double continuity_error_quality; /**< Percent. */
    int flow_units;                  /**< The model's flow units code; -1 when unknown. */
    int step_count;                  /**< Report steps stored. */
    char status[32];                 /**< running, completed, ... */
    char engine_version[64];         /**< The engine that ran it. */
} SWMM_GpkgRunFacts;

/**
 * @brief Read a run's dates, report step, flow units, continuity errors and engine.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID.
 * @param[out] out Non-null; filled on success.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for null arguments, an unknown run or a caught database
 *     error.
 */
SWMM_ENGINE_API int swmm_gpkg_run_facts(SWMM_Gpkg gpkg, const char* simulation_id,
                                        SWMM_GpkgRunFacts* out);

/**
 * @brief The 2D results a run kept beside its HDF5 results.
 *
 * Only a run with HDF5 results has such a file; the 2D results of any other are in the file the
 * model's [2D_OPTIONS] OUTPUT_FILE names, which each run replaces.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID.
 * @param[out] buf Receives the UTF-8 path, NUL-terminated; empty when the run has no such file.
 *     May be NULL with @p bufsz 0.
 * @param[in] bufsz Size of @p buf in bytes.
 * @return The path's length without the NUL, which may be @p bufsz or more (then @p buf is cut);
 *     -1 for null arguments or a caught error.
 */
SWMM_ENGINE_API int swmm_gpkg_run_surface_file(SWMM_Gpkg gpkg, const char* simulation_id, char* buf,
                                               int bufsz);

/* =========================================================================
 * Read: Summary statistics
 * ========================================================================= */

/**
 * @brief Read a stored summary value for one simulation/object/variable.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] simulation_id Non-null NUL-terminated simulation ID as stored in the database;
 *     borrowed for the call.
 * @param[in] object_type Non-null object category token as stored (for example NODE, LINK, SUBCATCH
 *     or SYSTEM); matched by the database query.
 * @param[in] object_id Non-null NUL-terminated object ID as stored.
 * @param[in] variable_name Non-null NUL-terminated variable name resolved with object_type in the
 *     variable catalogue.
 * @param[out] value Non-null stored-value destination; unchanged when no row is found. Internal
 *     units whatever the run's: ft, ft/s, cfs, ft3 and seconds (max_filling is a fraction); the
 *     catalog labels them. No conversion is applied.
 * @return SWMM_GPKG_OK for a row, SWMM_GPKG_ERR for null required arguments, unknown variable, no
 *     summary match or a caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_read_summary(SWMM_Gpkg gpkg, const char* simulation_id,
                                           const char* object_type, const char* object_id,
                                           const char* variable_name, double* value);

/* =========================================================================
 * Read: What controls did during a run
 * ========================================================================= */

/** @brief Opaque list of a run's control actions; free with swmm_gpkg_control_actions_free(). */
typedef void* SWMM_GpkgControlActions;

/**
 * @brief One control action, shaped as a result_control_actions row.
 *
 * Strings are owned by the list and stay valid until swmm_gpkg_control_actions_free(). A member
 * that does not apply is NULL.
 */
typedef struct SWMM_GpkgControlAction {
    long long seq;          /**< 1, 2, ... in the order the actions were taken. */
    double elapsed_seconds; /**< Seconds from the start date. */
    double date;            /**< Simulation date: days since 12/30/1899. */
    const char* link_id;    /**< The link set; NULL when unknown. */
    const char* source;     /**< "rule" or "api". */
    const char* rule_name;  /**< The rule that set it; NULL for the API. */
    const char* kind;       /**< numeric, curve, timeseries or pid for a rule; setting,
                                 target_setting or status for the API. */
    double before;          /**< The setting before; a status is 1 open, 0 closed. */
    double after;           /**< The setting after. */
} SWMM_GpkgControlAction;

/**
 * @brief Read what rules and API calls set during a run, in order.
 *
 * Rule actions with a numeric setting are always recorded; curve, time-series and PID actions only
 * when the model set RECORD_MODULATED_CONTROLS. API calls are recorded when they changed a value.
 * A file written before runs recorded them gives an empty list.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID; an unknown one gives an empty list.
 * @param[out] out Non-null; the list on success, NULL otherwise.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for null arguments or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_control_actions(SWMM_Gpkg gpkg, const char* simulation_id,
                                              SWMM_GpkgControlActions* out);

/** @brief Number of actions; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_gpkg_control_action_count(SWMM_GpkgControlActions actions);

/**
 * @brief Read one action.
 * @param[in] actions List from swmm_gpkg_control_actions().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for a NULL argument or an index out of range.
 */
SWMM_ENGINE_API int swmm_gpkg_control_action_get(SWMM_GpkgControlActions actions, int index,
                                                 SWMM_GpkgControlAction* out);

/** @brief Free a list from swmm_gpkg_control_actions(); NULL is ignored. */
SWMM_ENGINE_API void swmm_gpkg_control_actions_free(SWMM_GpkgControlActions actions);

/** @brief Opaque list of a run's run events; free with swmm_gpkg_run_events_free(). */
typedef void* SWMM_GpkgRunEvents;

/**
 * @brief One rule change made while a run was going, shaped as a result_run_events row.
 *
 * Strings are owned by the list and stay valid until swmm_gpkg_run_events_free(). A member that
 * does not apply is NULL.
 */
typedef struct SWMM_GpkgRunEvent {
    long long seq;                /**< 1, 2, ... in the order the calls were made. */
    double elapsed_seconds;       /**< Seconds from the start date. */
    double date;                  /**< Simulation date: days since 12/30/1899. */
    const char* call;             /**< The API call, e.g. swmm_control_add_rule. */
    const char* rule_name;        /**< The rule's name; NULL when it has none. */
    const char* rule_text_before; /**< The rule's text before; NULL for a new rule. */
    const char* rule_text_after;  /**< The rule's text after; NULL for a removed rule. */
} SWMM_GpkgRunEvent;

/**
 * @brief Read the rule changes made during a run, in order.
 *
 * A run with any has had its model changed at run time; a file written before runs recorded them
 * gives an empty list.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access.
 * @param[in] simulation_id Non-null run ID; an unknown one gives an empty list.
 * @param[out] out Non-null; the list on success, NULL otherwise.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for null arguments or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_run_events(SWMM_Gpkg gpkg, const char* simulation_id,
                                         SWMM_GpkgRunEvents* out);

/** @brief Number of events; -1 for a NULL list. */
SWMM_ENGINE_API int swmm_gpkg_run_event_count(SWMM_GpkgRunEvents events);

/**
 * @brief Read one event.
 * @param[in] events List from swmm_gpkg_run_events().
 * @param[in] index 0 to count - 1.
 * @param[out] out Filled on success.
 * @return SWMM_GPKG_OK, or SWMM_GPKG_ERR for a NULL argument or an index out of range.
 */
SWMM_ENGINE_API int swmm_gpkg_run_event_get(SWMM_GpkgRunEvents events, int index,
                                            SWMM_GpkgRunEvent* out);

/** @brief Free a list from swmm_gpkg_run_events(); NULL is ignored. */
SWMM_ENGINE_API void swmm_gpkg_run_events_free(SWMM_GpkgRunEvents events);

/* =========================================================================
 * Write: Observed / sensor timeseries
 * ========================================================================= */

/**
 * @brief Create a uniquely named observed series and resolve/create its variable row.
 *
 * Does not validate that the linked model object exists or convert values to the declared units.
 * Variable creation and series insertion are separate statements; use an explicit transaction when
 * they must roll back together.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] name Non-null copied series name; uniqueness is enforced by the database.
 * @param[in] variable_name Non-null copied measured variable name.
 * @param[in] object_type Optional copied category. NULL stores an unlinked series but uses NODE
 *     when resolving/creating its variable catalogue entry.
 * @param[in] object_id Optional copied model-object ID; NULL stores no linked ID.
 * @param[in] source Optional copied source description; NULL stores SQL NULL.
 * @param[in] units Optional copied units label; NULL stores SQL NULL for the series and an empty
 *     label for a newly created variable.
 * @return New nonnegative series ID, or SWMM_GPKG_ERR for null required arguments, a constraint
 *     failure or a caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_create_observed_series(SWMM_Gpkg gpkg, const char* name,
                                                     const char* variable_name,
                                                     const char* object_type, const char* object_id,
                                                     const char* source, const char* units);

/**
 * @brief Insert one observed timestamp/value into a series.
 *
 * Joins an active transaction when present; otherwise normal SQLite autocommit applies.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] series_id Stored observed-series ID; database constraints determine acceptance.
 * @param[in] timestamp Non-null NUL-terminated timestamp string, conventionally ISO 8601; copied
 *     without parsing or timezone conversion.
 * @param[in] value Measured numeric value in the series declared units; no finite/range/unit
 *     validation here.
 * @param[in] quality_flag Optional copied quality label such as A/P/E; NULL stores SQL NULL.
 * @return SWMM_GPKG_OK after SQLite accepts the insert, or SWMM_GPKG_ERR for null required
 *     arguments, constraint failure or caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_write_observed_value(SWMM_Gpkg gpkg, int series_id,
                                                   const char* timestamp, double value,
                                                   const char* quality_flag);

/**
 * @brief Insert a vector of observed values using one prepared statement.
 *
 * Does not create an implicit all-or-nothing transaction. Earlier accepted inserts remain
 * committed/pending if a later row fails; wrap begin/commit and roll back on refusal when batch
 * atomicity is required.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] series_id Stored observed-series ID for all records.
 * @param[in] timestamps Non-null count-entry borrowed timestamp-pointer array. Each supplied string
 *     is copied by SQLite; provide valid timestamps consistent with the series.
 * @param[in] values Non-null count-double borrowed measurement array, in series units; no
 *     conversion/finite validation.
 * @param[in] quality_flags Optional count-entry borrowed flag-pointer array; NULL array or NULL
 *     entries store SQL NULL.
 * @param[in] count Positive record count.
 * @return SWMM_GPKG_OK after all inserts, or SWMM_GPKG_ERR for invalid required pointers/count, a
 *     failed insert or caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_write_observed_values(SWMM_Gpkg gpkg, int series_id,
                                                    const char** timestamps, const double* values,
                                                    const char** quality_flags, int count);

/* =========================================================================
 * Read: Observed / sensor timeseries
 * ========================================================================= */

/**
 * @brief Count observed-series definitions.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @return Nonnegative series count, or SWMM_GPKG_ERR for null handle/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_observed_series_count(SWMM_Gpkg gpkg);

/**
 * @brief Count rows stored for an observed series ID.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] series_id Observed-series key; absent keys produce zero rows.
 * @return Nonnegative count, or SWMM_GPKG_ERR for null handle/caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_observed_value_count(SWMM_Gpkg gpkg, int series_id);

/**
 * @brief Copy a timestamp-ordered prefix of observed values.
 *
 * Orders by the stored timestamp TEXT, not a parsed calendar/timezone value. Use a consistently
 * sortable timestamp representation. No quality flags or needed-size output are returned; earlier
 * records may have been copied on failure.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] series_id Observed-series key to query.
 * @param[out] timestamps Optional flat caller-owned buffer of max_count*ts_buf_len bytes. Each
 *     timestamp uses one fixed-stride slot and is NUL-terminated/truncated when stride>0.
 * @param[in] ts_buf_len Per-timestamp byte stride including NUL. Nonpositive suppresses timestamp
 *     copying, even when timestamps is non-null.
 * @param[out] values Non-null caller-owned max_count-double array; raw stored measurement values
 *     without unit conversion.
 * @param[in] max_count Positive row limit and value-array capacity.
 * @return Number of rows copied (>=0), or SWMM_GPKG_ERR for null handle/values, nonpositive
 *     max_count or caught query error.
 */
SWMM_ENGINE_API int swmm_gpkg_read_observed_values(SWMM_Gpkg gpkg, int series_id, char* timestamps,
                                                   int ts_buf_len, double* values, int max_count);

/* =========================================================================
 * Read: Ad-hoc queries
 * ========================================================================= */

/**
 * @brief Execute supplied SQL and return the first column of its first result row as int.
 *
 * Executes one prepared statement and steps once. It is a direct database interface rather than a
 * constrained SELECT parser; no automatic protection of model/result tables is applied here.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] sql Non-null borrowed SQL text. Callers intending a read-only operation must supply a
 *     read-only query; this wrapper does not enforce SQL read-only status.
 * @return SQLite integer conversion of first row/column, or SWMM_GPKG_ERR (-1) for null arguments,
 *     no row or caught error. A legitimate -1 query result is indistinguishable from failure.
 */
SWMM_ENGINE_API int swmm_gpkg_query_int(SWMM_Gpkg gpkg, const char* sql);

/**
 * @brief Execute supplied SQL and copy the first row/column as double.
 *
 * Uses SQLite numeric conversion without validating the result schema or converting units;
 * prepares/steps one statement.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] sql Non-null borrowed SQL text; callers requiring read-only access must supply a
 *     read-only query because this wrapper does not enforce it.
 * @param[out] result Non-null double destination, written only when SQLite returns a row.
 * @return SWMM_GPKG_OK for a returned row, SWMM_GPKG_ERR for null required arguments, no row or
 *     caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_query_double(SWMM_Gpkg gpkg, const char* sql, double* result);

/**
 * @brief Execute supplied SQL and copy the first row/column as text.
 *
 * Uses SQLite text conversion; a NULL value reads as "". Prepares/steps one statement. Call with
 * a NULL buffer to learn the length, then again with a buffer one byte longer.
 *
 * @param[in] gpkg Non-null live GeoPackage handle; caller serializes access and retains ownership
 *     until swmm_gpkg_close().
 * @param[in] sql Non-null borrowed SQL text; callers requiring read-only access must supply a
 *     read-only query because this wrapper does not enforce it.
 * @param[out] buf Caller-owned destination, NUL-terminated and truncated to bufsz-1 bytes; may be
 *     NULL.
 * @param[in] bufsz Byte capacity of @p buf including NUL; positive when @p buf is given.
 * @return The length of the whole value without its terminator, or SWMM_GPKG_ERR (-1) for null
 *     required arguments, no row or caught database error.
 */
SWMM_ENGINE_API int swmm_gpkg_query_text(SWMM_Gpkg gpkg, const char* sql, char* buf, int bufsz);

#ifdef __cplusplus
}
#endif

#endif /* OPENSWMM_GEOPACKAGE_H */
