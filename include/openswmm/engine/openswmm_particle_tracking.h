/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Caleb Buahin */
/**
 * @file      openswmm_particle_tracking.h
 * @brief     Particle tracking on saved 2D HDF5 results, and the trace files it writes.
 * @ingroup engine_api
 *
 * A post-processor: it reads a closed 2D results file (the `[2D_OPTIONS] OUTPUT_FILE`), releases
 * mass-carrying particles from point, segment, triangle, cell or polygon sources on a schedule,
 * moves them by the RT0 reconstruction of the saved edge fluxes plus a random-walk dispersion
 * (constant, Elder, eddy-viscosity or Fischer), strands them in dry cells, removes them through
 * outflow boundary edges and 1D coupling, decays and expires them, bins concentrations per cell
 * and records first arrivals at target cell sets. Each run writes one sidecar trace file
 * `<results stem>.ptrace-<n>.h5` (format version 1) that the `swmm_ptrace_*` reader opens.
 *
 * Positions are in the results file's own stored coordinates (SI metres); times in seconds since
 * the first result frame, or days since 1899-12-30 where named so. Every random draw is a pure
 * function of (seed, particle, counter), so a run gives the same result on any thread count.
 *
 * All calls return SWMM_OK or an SWMM_ERR_* code, except available/error/close/default_*.
 * Text queries return the required capacity INCLUDING the terminating NUL; pass NULL/0 first to
 * size a buffer. Array outputs take a capacity in elements and return SWMM_ERR_BUFSIZE when it
 * is short; a NULL array skips that output. Returned error text is thread-local and valid until
 * the next call on that thread. A handle is used by one thread at a time; callbacks run on it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_PARTICLE_TRACKING_H
#define OPENSWMM_PARTICLE_TRACKING_H
#include "openswmm_engine_export.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/** @brief A tracking job over one opened 2D results file. */
typedef void* SWMM_ParticleTracker;
/** @brief An opened particle trace file (the sidecar a run writes). */
typedef void* SWMM_ParticleTrace;

/**
 * @brief Receive synchronous progress while a run reads the mesh and tracks particles.
 *
 * Must not throw, reenter or close the tracker; copy the stage string if it must be retained.
 *
 * @param[in] fraction Run progress in [0,1].
 * @param[in] stage Borrowed NUL-terminated stage description, valid only for this invocation.
 * @param[in] user Borrowed context pointer supplied to swmm_ptrack_run(); may be NULL.
 * @return Zero to continue, any nonzero value to cancel (the run then leaves no file behind).
 */
typedef int (*SWMM_ParticleProgress)(double fraction, const char* stage, void* user);

/** @brief Dispersion model (SWMM_ParticleSettings.dispersion). */
enum {
    SWMM_PTRACK_DISPERSION_CONSTANT = 0,       /**< user longitudinal and transverse coefficients */
    SWMM_PTRACK_DISPERSION_ELDER = 1,          /**< D_L = a_L u* h, D_T = a_T u* h from Manning's n */
    SWMM_PTRACK_DISPERSION_EDDY_VISCOSITY = 2, /**< isotropic nu_t / Sc from the saved eddy viscosity */
    SWMM_PTRACK_DISPERSION_FISCHER = 3         /**< D_L = 0.011 U^2 W^2 / (h u*), D_T = a_T u* h */
};
/** @brief Release mode (SWMM_ParticleSchedule.mode). */
enum {
    SWMM_PTRACK_RELEASE_PULSE = 0,   /**< total mass over duration_s (0 = instantaneous) */
    SWMM_PTRACK_RELEASE_CONSTANT = 1 /**< rate_per_s over duration_s */
};
/** @brief Release geometry kind (SWMM_ParticleSource.kind). */
enum {
    SWMM_PTRACK_SOURCE_POINT = 0,
    SWMM_PTRACK_SOURCE_SEGMENT = 1,
    SWMM_PTRACK_SOURCE_TRIANGLE = 2,
    SWMM_PTRACK_SOURCE_CELL = 3,   /**< the cell's display triangles, weighted by area */
    SWMM_PTRACK_SOURCE_POLYGON = 4 /**< display triangles whose centroid lies inside the ring */
};
/** @brief Particle state (SWMM_ParticleRecord.state). */
enum {
    SWMM_PTRACK_STATE_PENDING = 0,
    SWMM_PTRACK_STATE_ACTIVE = 1,
    SWMM_PTRACK_STATE_STRANDED = 2,
    SWMM_PTRACK_STATE_EXITED_BOUNDARY = 3,
    SWMM_PTRACK_STATE_EXITED_1D = 4,
    SWMM_PTRACK_STATE_EXPIRED = 5,
    SWMM_PTRACK_STATE_UNPLACED = 6
};
/** @brief Mass balance terms, the columns of the balance table. */
enum {
    SWMM_PTRACK_BALANCE_RELEASED = 0,
    SWMM_PTRACK_BALANCE_ACTIVE = 1,
    SWMM_PTRACK_BALANCE_STRANDED = 2,
    SWMM_PTRACK_BALANCE_EXITED_BOUNDARY = 3,
    SWMM_PTRACK_BALANCE_EXITED_1D = 4,
    SWMM_PTRACK_BALANCE_DECAYED = 5,
    SWMM_PTRACK_BALANCE_EXPIRED = 6,
    SWMM_PTRACK_BALANCE_COUNT = 7
};

/** @brief Tracker numerics; swmm_ptrack_default_settings() fills the defaults. */
typedef struct SWMM_ParticleSettings {
    double dry_depth_m;         /**< a cell shallower than this is dry (default 0.001) */
    int dispersion;             /**< SWMM_PTRACK_DISPERSION_* */
    double longitudinal_m2s;    /**< CONSTANT: D_L */
    double transverse_m2s;      /**< CONSTANT: D_T */
    double elder_longitudinal;  /**< ELDER: a_L (5.93) */
    double elder_transverse;    /**< ELDER: a_T (0.15) */
    double schmidt;             /**< EDDY_VISCOSITY: Schmidt number divisor (1) */
    double fischer_width_m;     /**< FISCHER: channel width W (10) */
    double fischer_transverse;  /**< FISCHER: a_T (0.6) */
    double courant;             /**< sub-step <= courant * altitude / |u + drift| (0.25) */
    double diffusion_number;    /**< sub-step <= number * altitude^2 / (2 D_max) (0.1) */
    int max_substeps;           /**< per particle and step; hitting it holds the particle */
    double decay_rate_per_s;    /**< first-order decay; 0 = none */
    int decay_while_stranded;   /**< nonzero: stranded particles decay too (default 1) */
    double max_life_s;          /**< particle expiry; 0 = unlimited */
    double max_step_s;          /**< cap on the step between field rebuilds; 0 = frame interval */
    int output_stride;          /**< write an output frame every n result frames (1) */
    uint64_t seed;              /**< random stream seed (1) */
} SWMM_ParticleSettings;

/** @brief Release schedule; swmm_ptrack_default_schedule() fills the defaults. */
typedef struct SWMM_ParticleSchedule {
    int mode;           /**< SWMM_PTRACK_RELEASE_* */
    double start_s;     /**< seconds after the first result frame */
    double duration_s;  /**< PULSE: 0 = instantaneous; CONSTANT: release length */
    double mass;        /**< PULSE: total mass */
    double rate_per_s;  /**< CONSTANT: mass per second; total = rate * duration */
    int particle_count; /**< particles to release (1000) */
} SWMM_ParticleSchedule;

/** @brief One release geometry element. A POLYGON ring travels beside the struct. */
typedef struct SWMM_ParticleSource {
    int kind;      /**< SWMM_PTRACK_SOURCE_* */
    int source_id; /**< user-visible geometry id, stored on each particle */
    int cell;      /**< CELL: file cell index */
    double weight; /**< share of particles and mass; 0 = the geometric measure (1, length, area) */
    double x[3];   /**< POINT uses 1, SEGMENT 2, TRIANGLE 3; stored coordinates */
    double y[3];
} SWMM_ParticleSource;

/** @brief What swmm_ptrack_open() found in the results file. */
typedef struct SWMM_ParticleResultsInfo {
    int cell_count;              /**< file cells */
    int triangle_count;          /**< display triangles (one per triangle cell, two per quad) */
    int vertex_count;
    int frame_count;             /**< saved result frames */
    int has_edge_flux;           /**< Mesh2_edge_flux present (required to run) */
    int has_mannings_n;          /**< Mesh2_face_mannings_n present (Elder, Fischer) */
    int has_eddy_viscosity;      /**< Mesh2_face_eddy_viscosity present (EDDY_VISCOSITY) */
    int has_coupling_flux;       /**< Mesh2_face_coupling_flux present (1D removal) */
    double time_origin_days;     /**< first frame, days since 1899-12-30 */
    double duration_s;           /**< last frame minus first, seconds */
    double metres_per_model_unit;
    double extent[4];            /**< mesh bounds {minx, miny, maxx, maxy} */
} SWMM_ParticleResultsInfo;

/** @brief Summary of the last successful swmm_ptrack_run(). */
typedef struct SWMM_ParticleRunInfo {
    int output_frames;       /**< frames written to the trace file */
    int particle_count;
    int unplaced;            /**< particles whose release point was outside the mesh */
    int held_warnings;       /**< particle steps held at the step or reflection cap */
    int released_count;      /**< rows of swmm_ptrack_get_released() */
    int boundary_exit_count; /**< rows of swmm_ptrack_get_boundary_exits() */
    int coupling_exit_count; /**< rows of swmm_ptrack_get_coupling_exits() */
    int target_count;
    double balance[SWMM_PTRACK_BALANCE_COUNT]; /**< final mass balance, SWMM_PTRACK_BALANCE_* */
} SWMM_ParticleRunInfo;

/** @brief Header of an opened trace file. */
typedef struct SWMM_ParticleTraceInfo {
    int format_version;
    int results_frames;          /**< frames in the results file the trace was computed from */
    int cell_count;
    int frame_count;             /**< output frames stored */
    int source_count;
    int target_count;
    int released_count;          /**< rows of swmm_ptrace_get_released() */
    int particle_count;          /**< particles scheduled (columns of the arrival tables) */
    int unplaced;                /**< -1 when the trace predates the attribute */
    int held_warnings;           /**< -1 when the trace predates the attribute */
    int has_extent;
    int has_arrival_mass;        /**< arrival mass table present */
    double metres_per_model_unit;
    double time_origin_days;     /**< results frame 0, days since 1899-12-30 */
    double results_size;         /**< bytes of the results file when traced; -1 unknown */
    double results_modified_ms;  /**< its modification time, ms since the epoch; 0 unknown */
    double extent[4];            /**< mesh bounds {minx, miny, maxx, maxy} */
    double range_age[2];         /**< whole-run [min, max] of each particle field */
    double range_mass[2];
    double range_speed[2];
    double range_depth[2];
    double range_concentration[2];
} SWMM_ParticleTraceInfo;

/** @brief One stored particle of an output frame (active and stranded particles only). */
typedef struct SWMM_ParticleRecord {
    int id;
    int source;    /**< source_id of the release element */
    int state;     /**< SWMM_PTRACK_STATE_* */
    int cell;      /**< file cell holding the particle */
    double x, y;   /**< stored coordinates */
    double age_s;
    double mass;
    double speed_mps;
    double depth_m;
} SWMM_ParticleRecord;

/* ---- availability and defaults ------------------------------------------------------- */

/**
 * @brief Query whether particle tracking was compiled into this engine.
 * @return 1 when the 2D HDF5 result backend is present, else 0 (every file call then returns
 *         SWMM_ERR_PLUGIN).
 */
SWMM_ENGINE_API int swmm_ptrack_available(void);

/**
 * @brief Access the calling thread's last particle tracking diagnostic (both prefixes).
 * @return Borrowed NUL-terminated text, empty after a successful checked call. Copy it before
 *         another call replaces it; never free it.
 */
SWMM_ENGINE_API const char* swmm_ptrack_error(void);

/**
 * @brief Fill the default tracker settings (constant zero dispersion, Courant 0.25, diffusion
 *        number 0.1, 100000 sub-steps, no decay, no expiry, output stride 1, seed 1).
 * @param[out] settings Caller-owned destination, or NULL for a no-op.
 */
SWMM_ENGINE_API void swmm_ptrack_default_settings(SWMM_ParticleSettings* settings);

/**
 * @brief Fill the default schedule (instantaneous pulse of unit mass, 1000 particles).
 * @param[out] schedule Caller-owned destination, or NULL for a no-op.
 */
SWMM_ENGINE_API void swmm_ptrack_default_schedule(SWMM_ParticleSchedule* schedule);

/**
 * @brief Compose the first unused `<results stem>.ptrace-<n>.h5` beside a results file.
 * @param[in] results_path Non-null, non-empty results file path.
 * @param[out] buffer Destination, or NULL with capacity 0 to query the size.
 * @param[in] capacity Bytes available in buffer, including the NUL.
 * @param[out] required Non-null; receives the needed capacity including the NUL.
 * @retval SWMM_OK Copied, or sized when buffer is NULL.
 * @retval SWMM_ERR_BADPARAM A required argument is null or empty.
 * @retval SWMM_ERR_BUFSIZE The buffer is too small; nothing was copied.
 */
SWMM_ENGINE_API int swmm_ptrack_default_path(const char* results_path, char* buffer,
                                             size_t capacity, size_t* required);

/* ---- tracker ------------------------------------------------------------------------- */

/**
 * @brief Open a closed 2D results file for tracking and build its display fan.
 * @param[in] results_path Non-null, non-empty path to a 2D HDF5 result file.
 * @param[out] tracker Required slot receiving the new handle; set to NULL before opening and left
 *                     NULL on failure.
 * @retval SWMM_OK Opened; the tracker starts with the default settings and schedule, no sources
 *                 and no targets.
 * @retval SWMM_ERR_BADPARAM An argument is invalid, or the mesh datasets have an unsupported layout.
 * @retval SWMM_ERR_IO The file cannot be opened or read.
 * @retval SWMM_ERR_PLUGIN This build has no 2D HDF5 result reader.
 * @post Close the handle exactly once with swmm_ptrack_close().
 */
SWMM_ENGINE_API int swmm_ptrack_open(const char* results_path, SWMM_ParticleTracker* tracker);

/**
 * @brief Release a tracker, its results file and its run summary.
 * @param[in] tracker Handle from swmm_ptrack_open(), or NULL for a no-op. Not during a run.
 */
SWMM_ENGINE_API void swmm_ptrack_close(SWMM_ParticleTracker tracker);

/**
 * @brief Copy what the open results file offers.
 * @param[in] tracker Live tracker handle.
 * @param[out] info Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null info.
 */
SWMM_ENGINE_API int swmm_ptrack_get_info(SWMM_ParticleTracker tracker,
                                         SWMM_ParticleResultsInfo* info);

/**
 * @brief Replace the tracker settings.
 * @param[in] tracker Live tracker handle.
 * @param[in] settings Non-null settings. Finite non-negative depths, coefficients and rates;
 *                     positive Courant and diffusion numbers; max_substeps and output_stride at
 *                     least 1; a known dispersion model.
 * @retval SWMM_OK Stored.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null or invalid settings; the previous settings stay.
 */
SWMM_ENGINE_API int swmm_ptrack_set_settings(SWMM_ParticleTracker tracker,
                                             const SWMM_ParticleSettings* settings);

/**
 * @brief Copy the tracker settings.
 * @param[in] tracker Live tracker handle.
 * @param[out] settings Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null settings.
 */
SWMM_ENGINE_API int swmm_ptrack_get_settings(SWMM_ParticleTracker tracker,
                                             SWMM_ParticleSettings* settings);

/**
 * @brief Replace the release schedule.
 * @param[in] tracker Live tracker handle.
 * @param[in] schedule Non-null schedule with a known mode, finite non-negative start, duration,
 *                     mass and rate, and at least one particle.
 * @retval SWMM_OK Stored.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null or invalid schedule; the previous schedule stays.
 */
SWMM_ENGINE_API int swmm_ptrack_set_schedule(SWMM_ParticleTracker tracker,
                                             const SWMM_ParticleSchedule* schedule);

/**
 * @brief Copy the release schedule.
 * @param[in] tracker Live tracker handle.
 * @param[out] schedule Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null schedule.
 */
SWMM_ENGINE_API int swmm_ptrack_get_schedule(SWMM_ParticleTracker tracker,
                                             SWMM_ParticleSchedule* schedule);

/**
 * @brief Append a release source.
 * @param[in] tracker Live tracker handle.
 * @param[in] source Non-null element with a known kind, finite coordinates and weight >= 0. A
 *                   CELL source names a cell in range; a POLYGON source takes its ring from the
 *                   next two arguments and ignores x/y.
 * @param[in] ring_xy POLYGON: ring_count points as interleaved x,y (closed implicitly); ignored
 *                    for other kinds.
 * @param[in] ring_count POLYGON: at least 3 points.
 * @retval SWMM_OK Appended.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null or invalid source.
 * @retval SWMM_ERR_BADINDEX A CELL source outside the mesh.
 */
SWMM_ENGINE_API int swmm_ptrack_add_source(SWMM_ParticleTracker tracker,
                                           const SWMM_ParticleSource* source,
                                           const double* ring_xy, int ring_count);

/**
 * @brief Remove every release source.
 * @param[in] tracker Live tracker handle.
 * @retval SWMM_OK Cleared.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 */
SWMM_ENGINE_API int swmm_ptrack_clear_sources(SWMM_ParticleTracker tracker);

/**
 * @brief Append an arrival target: a named set of cells whose first reach each particle records.
 * @param[in] tracker Live tracker handle.
 * @param[in] name Non-null NUL-terminated name; copied.
 * @param[in] cells cell_count file cell indices in range; copied.
 * @param[in] cell_count At least 1. At most 64 targets take part in a run.
 * @retval SWMM_OK Appended.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null name or cells, or no cells.
 * @retval SWMM_ERR_BADINDEX A cell outside the mesh.
 */
SWMM_ENGINE_API int swmm_ptrack_add_target(SWMM_ParticleTracker tracker, const char* name,
                                           const int* cells, int cell_count);

/**
 * @brief Remove every arrival target.
 * @param[in] tracker Live tracker handle.
 * @retval SWMM_OK Cleared.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 */
SWMM_ENGINE_API int swmm_ptrack_clear_targets(SWMM_ParticleTracker tracker);

/**
 * @brief Find the display triangle and cell holding a point.
 * @param[in] tracker Live tracker handle.
 * @param[in] x,y Stored coordinates.
 * @param[out] triangle Optional; the display triangle, or -1 outside the mesh.
 * @param[out] cell Optional; the file cell, or -1 outside the mesh.
 * @retval SWMM_OK Answered (an outside point is not an error).
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 */
SWMM_ENGINE_API int swmm_ptrack_locate(SWMM_ParticleTracker tracker, double x, double y,
                                       int* triangle, int* cell);

/**
 * @brief Run the job and write the trace file.
 *
 * Refuses a results file without Mesh2_edge_flux, a dispersion model whose dataset the file
 * lacks (Elder and Fischer need Mesh2_face_mannings_n, EDDY_VISCOSITY needs
 * Mesh2_face_eddy_viscosity), fewer than two frames, no sources or no particles. On any failure
 * or cancellation no file is left behind and the previous run summary is cleared.
 *
 * @param[in] tracker Live tracker handle with at least one source.
 * @param[in] output_path Trace file to write; NULL or empty picks swmm_ptrack_default_path().
 * @param[in] progress Optional synchronous callback; nonzero return cancels.
 * @param[in] user Borrowed context passed to progress; may be NULL.
 * @retval SWMM_OK The trace file is complete; see swmm_ptrack_get_run_info().
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM The request or the results file is unsuitable (see the error text).
 * @retval SWMM_ERR_IO Reading the results or writing the trace failed.
 * @retval SWMM_ERR_CANCELLED The callback cancelled the run.
 */
SWMM_ENGINE_API int swmm_ptrack_run(SWMM_ParticleTracker tracker, const char* output_path,
                                    SWMM_ParticleProgress progress, void* user);

/**
 * @brief Copy the summary of the last successful run.
 * @param[in] tracker Live tracker handle.
 * @param[out] info Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null info.
 * @retval SWMM_ERR_LIFECYCLE No successful run yet.
 */
SWMM_ENGINE_API int swmm_ptrack_get_run_info(SWMM_ParticleTracker tracker,
                                             SWMM_ParticleRunInfo* info);

/**
 * @brief Copy the path of the trace file the last successful run wrote.
 * @param[in] tracker Live tracker handle.
 * @param[out] buffer Destination, or NULL with capacity 0 to query the size.
 * @param[in] capacity Bytes available, including the NUL.
 * @param[out] required Non-null; receives the needed capacity including the NUL.
 * @retval SWMM_OK Copied or sized.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_BADPARAM Null required.
 * @retval SWMM_ERR_BUFSIZE The buffer is too small.
 * @retval SWMM_ERR_LIFECYCLE No successful run yet.
 */
SWMM_ENGINE_API int swmm_ptrack_output_path(SWMM_ParticleTracker tracker, char* buffer,
                                            size_t capacity, size_t* required);

/**
 * @brief Copy the mass that left through each outflow boundary edge in the last run.
 * @param[in] tracker Live tracker handle after a successful run.
 * @param[out] triangle Optional; display triangle per row.
 * @param[out] edge Optional; local edge (0..2, opposite that corner) per row.
 * @param[out] mass Optional; mass per row.
 * @param[in] capacity Rows available in each non-null array; at least boundary_exit_count.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_LIFECYCLE No successful run yet.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short.
 */
SWMM_ENGINE_API int swmm_ptrack_get_boundary_exits(SWMM_ParticleTracker tracker, int* triangle,
                                                   int* edge, double* mass, int capacity);

/**
 * @brief Copy the mass removed into the 1D network per cell in the last run.
 * @param[in] tracker Live tracker handle after a successful run.
 * @param[out] cell Optional; file cell per row.
 * @param[out] mass Optional; mass per row.
 * @param[in] capacity Rows available in each non-null array; at least coupling_exit_count.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_LIFECYCLE No successful run yet.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short.
 */
SWMM_ENGINE_API int swmm_ptrack_get_coupling_exits(SWMM_ParticleTracker tracker, int* cell,
                                                   double* mass, int capacity);

/**
 * @brief Copy the particles and mass each source id placed in the last run.
 * @param[in] tracker Live tracker handle after a successful run.
 * @param[out] source_id Optional; source id per row, ascending.
 * @param[out] particles Optional; particles placed per row.
 * @param[out] mass Optional; mass placed per row.
 * @param[in] capacity Rows available in each non-null array; at least released_count.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null tracker.
 * @retval SWMM_ERR_LIFECYCLE No successful run yet.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short.
 */
SWMM_ENGINE_API int swmm_ptrack_get_released(SWMM_ParticleTracker tracker, int* source_id,
                                             int* particles, double* mass, int capacity);

/* ---- trace file reader --------------------------------------------------------------- */

/**
 * @brief Open a particle trace file (format version 1) for reading.
 * @param[in] path Non-null, non-empty path.
 * @param[out] trace Required slot receiving the new handle; NULL on failure.
 * @retval SWMM_OK Opened.
 * @retval SWMM_ERR_BADPARAM Null arguments, or the file is not a particle trace.
 * @retval SWMM_ERR_IO The file cannot be opened or its frame index is inconsistent.
 * @retval SWMM_ERR_PLUGIN This build has no 2D HDF5 result reader.
 * @post Close the handle exactly once with swmm_ptrace_close().
 */
SWMM_ENGINE_API int swmm_ptrace_open(const char* path, SWMM_ParticleTrace* trace);

/**
 * @brief Release a trace reader and its file.
 * @param[in] trace Handle from swmm_ptrace_open(), or NULL for a no-op.
 */
SWMM_ENGINE_API void swmm_ptrace_close(SWMM_ParticleTrace trace);

/**
 * @brief Copy the trace header.
 * @param[in] trace Live trace handle.
 * @param[out] info Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null info.
 */
SWMM_ENGINE_API int swmm_ptrace_get_info(SWMM_ParticleTrace trace, SWMM_ParticleTraceInfo* info);

/**
 * @brief Copy the path of the results file the trace was computed from.
 * @param[in] trace Live trace handle.
 * @param[out] buffer Destination, or NULL with capacity 0 to query the size.
 * @param[in] capacity Bytes available, including the NUL.
 * @param[out] required Non-null; receives the needed capacity including the NUL.
 * @retval SWMM_OK Copied or sized.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null required.
 * @retval SWMM_ERR_BUFSIZE The buffer is too small.
 */
SWMM_ENGINE_API int swmm_ptrace_results_path(SWMM_ParticleTrace trace, char* buffer,
                                             size_t capacity, size_t* required);

/**
 * @brief Copy the coordinate reference text stored with the trace (may be empty).
 * @param[in] trace Live trace handle.
 * @param[out] buffer Destination, or NULL with capacity 0 to query the size.
 * @param[in] capacity Bytes available, including the NUL.
 * @param[out] required Non-null; receives the needed capacity including the NUL.
 * @retval SWMM_OK Copied or sized.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null required.
 * @retval SWMM_ERR_BUFSIZE The buffer is too small.
 */
SWMM_ENGINE_API int swmm_ptrace_crs(SWMM_ParticleTrace trace, char* buffer, size_t capacity,
                                    size_t* required);

/**
 * @brief Copy the settings the trace was run with (missing keys keep the defaults).
 * @param[in] trace Live trace handle.
 * @param[out] settings Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null settings.
 */
SWMM_ENGINE_API int swmm_ptrace_get_settings(SWMM_ParticleTrace trace,
                                             SWMM_ParticleSettings* settings);

/**
 * @brief Copy the release schedule the trace was run with.
 * @param[in] trace Live trace handle.
 * @param[out] schedule Non-null caller-owned destination.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null schedule.
 */
SWMM_ENGINE_API int swmm_ptrace_get_schedule(SWMM_ParticleTrace trace,
                                             SWMM_ParticleSchedule* schedule);

/**
 * @brief Copy one release source as the user gave it (a POLYGON ring comes back separately).
 * @param[in] trace Live trace handle.
 * @param[in] index Zero-based source index, below source_count.
 * @param[out] source Optional destination for the element.
 * @param[out] ring_xy Optional destination for a POLYGON ring as interleaved x,y.
 * @param[in] ring_capacity Points available in ring_xy.
 * @param[out] ring_count Optional; receives the ring's point count (0 for other kinds).
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADINDEX Index out of range.
 * @retval SWMM_ERR_BUFSIZE ring_xy is non-null and too short; ring_count is still set.
 */
SWMM_ENGINE_API int swmm_ptrace_get_source(SWMM_ParticleTrace trace, int index,
                                           SWMM_ParticleSource* source, double* ring_xy,
                                           int ring_capacity, int* ring_count);

/**
 * @brief Copy one arrival target's name and cells.
 * @param[in] trace Live trace handle.
 * @param[in] index Zero-based target index, below target_count.
 * @param[out] name Destination for the NUL-terminated name, or NULL to query its size.
 * @param[in] name_capacity Bytes available in name, including the NUL.
 * @param[out] name_required Non-null; receives the needed capacity including the NUL.
 * @param[out] cells Optional destination for the target's cell indices.
 * @param[in] cell_capacity Elements available in cells.
 * @param[out] cell_count Non-null; receives the target's cell count.
 * @retval SWMM_OK Copied or sized.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null name_required or cell_count.
 * @retval SWMM_ERR_BADINDEX Index out of range.
 * @retval SWMM_ERR_BUFSIZE A non-null destination is too short; the counts are still set.
 */
SWMM_ENGINE_API int swmm_ptrace_get_target(SWMM_ParticleTrace trace, int index, char* name,
                                           size_t name_capacity, size_t* name_required,
                                           int* cells, int cell_capacity, int* cell_count);

/**
 * @brief Copy the particles and mass each source id placed over the run.
 * @param[in] trace Live trace handle.
 * @param[out] source_id Optional; source id per row.
 * @param[out] particles Optional; particles placed per row.
 * @param[out] mass Optional; mass placed per row.
 * @param[in] capacity Rows available in each non-null array; at least released_count.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short.
 */
SWMM_ENGINE_API int swmm_ptrace_get_released(SWMM_ParticleTrace trace, int* source_id,
                                             int* particles, double* mass, int capacity);

/**
 * @brief Copy the output frame times, days since 1899-12-30.
 * @param[in] trace Live trace handle.
 * @param[out] days Non-null destination of at least frame_count values.
 * @param[in] capacity Elements available.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null days.
 * @retval SWMM_ERR_BUFSIZE Too short.
 */
SWMM_ENGINE_API int swmm_ptrace_times(SWMM_ParticleTrace trace, double* days, int capacity);

/**
 * @brief Copy the results frame index each output frame was taken at.
 * @param[in] trace Live trace handle.
 * @param[out] frames Non-null destination of at least frame_count values.
 * @param[in] capacity Elements available.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null frames.
 * @retval SWMM_ERR_BUFSIZE Too short.
 */
SWMM_ENGINE_API int swmm_ptrace_result_frames(SWMM_ParticleTrace trace, int* frames,
                                              int capacity);

/**
 * @brief Count the particle records stored for one output frame.
 * @param[in] trace Live trace handle.
 * @param[in] frame Zero-based output frame, below frame_count.
 * @param[out] count Non-null; receives the record count.
 * @retval SWMM_OK Counted.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null count.
 * @retval SWMM_ERR_BADINDEX Frame out of range.
 */
SWMM_ENGINE_API int swmm_ptrace_frame_size(SWMM_ParticleTrace trace, int frame, int* count);

/**
 * @brief Copy the particle records of one output frame.
 * @param[in] trace Live trace handle.
 * @param[in] frame Zero-based output frame, below frame_count.
 * @param[out] records Destination, or NULL to count only.
 * @param[in] capacity Records available; at least swmm_ptrace_frame_size() when non-null.
 * @param[out] count Non-null; receives the record count.
 * @retval SWMM_OK Copied or counted.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null count.
 * @retval SWMM_ERR_BADINDEX Frame out of range.
 * @retval SWMM_ERR_BUFSIZE records is non-null and too short; count is still set.
 * @retval SWMM_ERR_IO The file could not be read.
 */
SWMM_ENGINE_API int swmm_ptrace_read_frame(SWMM_ParticleTrace trace, int frame,
                                           SWMM_ParticleRecord* records, int capacity,
                                           int* count);

/**
 * @brief Copy one output frame's concentration per cell (mass per m3 of water, 0 when dry).
 * @param[in] trace Live trace handle.
 * @param[in] frame Zero-based output frame, below frame_count.
 * @param[out] values Non-null destination of at least cell_count values.
 * @param[in] capacity Elements available.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null values.
 * @retval SWMM_ERR_BADINDEX Frame out of range.
 * @retval SWMM_ERR_BUFSIZE Too short.
 * @retval SWMM_ERR_IO The file could not be read.
 */
SWMM_ENGINE_API int swmm_ptrace_read_concentration(SWMM_ParticleTrace trace, int frame,
                                                   float* values, int capacity);

/**
 * @brief Copy the mass balance table, frame_count rows of SWMM_PTRACK_BALANCE_COUNT terms.
 * @param[in] trace Live trace handle.
 * @param[out] rows Non-null row-major destination of at least frame_count * 7 values.
 * @param[in] capacity Elements available.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null rows.
 * @retval SWMM_ERR_BUFSIZE Too short.
 * @retval SWMM_ERR_IO The file could not be read.
 */
SWMM_ENGINE_API int swmm_ptrace_read_balance(SWMM_ParticleTrace trace, double* rows,
                                             int capacity);

/**
 * @brief Copy the mass that left through each outflow boundary edge.
 * @param[in] trace Live trace handle.
 * @param[out] triangle Optional; display triangle per row.
 * @param[out] edge Optional; local edge per row.
 * @param[out] mass Optional; mass per row.
 * @param[in] capacity Rows available in each non-null array.
 * @param[out] count Non-null; receives the row count.
 * @retval SWMM_OK Copied or counted.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null count.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short; count is still set.
 * @retval SWMM_ERR_IO The file could not be read.
 */
SWMM_ENGINE_API int swmm_ptrace_read_boundary_exits(SWMM_ParticleTrace trace, int* triangle,
                                                    int* edge, double* mass, int capacity,
                                                    int* count);

/**
 * @brief Copy the mass removed into the 1D network per cell.
 * @param[in] trace Live trace handle.
 * @param[out] cell Optional; file cell per row.
 * @param[out] mass Optional; mass per row.
 * @param[in] capacity Rows available in each non-null array.
 * @param[out] count Non-null; receives the row count.
 * @retval SWMM_OK Copied or counted.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADPARAM Null count.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short; count is still set.
 * @retval SWMM_ERR_IO The file could not be read.
 */
SWMM_ENGINE_API int swmm_ptrace_read_coupling_exits(SWMM_ParticleTrace trace, int* cell,
                                                    double* mass, int capacity, int* count);

/**
 * @brief Copy one target's first-arrival time and mass per particle (NaN = never arrived).
 * @param[in] trace Live trace handle.
 * @param[in] target Zero-based target index, below target_count.
 * @param[out] first_arrival_s Optional; seconds since the first result frame, per particle.
 * @param[out] mass Optional; the particle's mass on arriving. SWMM_ERR_BADINDEX when the trace
 *                  predates the arrival mass table (see has_arrival_mass).
 * @param[in] capacity Elements available in each non-null array; at least particle_count.
 * @retval SWMM_OK Copied.
 * @retval SWMM_ERR_BADHANDLE Null trace.
 * @retval SWMM_ERR_BADINDEX Target out of range or table absent.
 * @retval SWMM_ERR_BUFSIZE A non-null array is too short.
 * @retval SWMM_ERR_IO The file could not be read.
 */
SWMM_ENGINE_API int swmm_ptrace_read_arrivals(SWMM_ParticleTrace trace, int target,
                                              float* first_arrival_s, float* mass, int capacity);

#ifdef __cplusplus
}
#endif
#endif /* OPENSWMM_PARTICLE_TRACKING_H */
