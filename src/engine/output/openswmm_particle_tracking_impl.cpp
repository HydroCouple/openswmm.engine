// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      openswmm_particle_tracking_impl.cpp
 * @brief     Public C API implementation for particle tracking on saved 2D results.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm/engine/openswmm_particle_tracking.h"
#include "openswmm/engine/openswmm_engine.h"
#include "ParticleTraceJob.hpp"
#include "../core/Constants.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
thread_local std::string error;

/** @brief Thrown by the shims for a short caller array; mapped to SWMM_ERR_BUFSIZE. */
struct ShortBuffer : std::length_error {
    ShortBuffer() : std::length_error("Output array is too small") {}
};
/** @brief Thrown by the shims before a run exists; mapped to SWMM_ERR_LIFECYCLE. */
struct NoRun : std::logic_error {
    NoRun() : std::logic_error("No successful run yet") {}
};

/**
 * @brief Translate a shim body's exceptions into C status codes.
 * @param[in] handle Non-null validity token (a live handle, or the output slot while opening).
 * @param[in] function Operation to invoke.
 * @return SWMM_OK on success; BADHANDLE for a null token; BUFSIZE for ShortBuffer; LIFECYCLE
 *         for NoRun; BADINDEX for out_of_range; BADPARAM for invalid_argument; NOMEM for
 *         bad_alloc; IO for other standard exceptions; INTERNAL for a non-standard exception.
 */
template <class F> int invoke(const void* handle, F function) noexcept {
    error.clear();
    if (!handle) {
        error = "Particle tracking handle is closed";
        return SWMM_ERR_BADHANDLE;
    }
    try {
        function();
        return SWMM_OK;
    } catch (const ShortBuffer& e) {
        error = e.what();
        return SWMM_ERR_BUFSIZE;
    } catch (const NoRun& e) {
        error = e.what();
        return SWMM_ERR_LIFECYCLE;
    } catch (const std::out_of_range& e) {
        error = e.what();
        return SWMM_ERR_BADINDEX;
    } catch (const std::invalid_argument& e) {
        error = e.what();
        return SWMM_ERR_BADPARAM;
    } catch (const std::bad_alloc&) {
        error = "Cannot allocate particle tracking buffer";
        return SWMM_ERR_NOMEM;
    } catch (const std::exception& e) {
        error = e.what();
        return SWMM_ERR_IO;
    } catch (...) {
        error = "Unexpected particle tracking failure";
        return SWMM_ERR_INTERNAL;
    }
}

void require(bool condition, const char* message) {
    if (!condition)
        throw std::invalid_argument(message);
}

/** @brief Size-query / full-copy text contract. */
void copyText(const std::string& value, char* buffer, size_t capacity, size_t* required) {
    require(required != nullptr, "Required-capacity pointer is null");
    *required = value.size() + 1;
    if (!buffer && capacity == 0)
        return;
    if (!buffer || capacity < *required)
        throw ShortBuffer();
    std::memcpy(buffer, value.c_str(), *required);
}

template <class T, class U> void copyArray(T* out, int capacity, const std::vector<U>& values) {
    if (!out)
        return;
    if (capacity < int(values.size()))
        throw ShortBuffer();
    for (size_t i = 0; i < values.size(); ++i)
        out[i] = static_cast<T>(values[i]);
}

using namespace openswmm::ptrack;

SWMM_ParticleSettings toC(const TracerSettings& s) {
    SWMM_ParticleSettings c{};
    c.dry_depth_m = s.dryDepth;
    c.dispersion = int(s.dispersion.source);
    c.longitudinal_m2s = s.dispersion.longitudinal;
    c.transverse_m2s = s.dispersion.transverse;
    c.elder_longitudinal = s.dispersion.elderLongitudinal;
    c.elder_transverse = s.dispersion.elderTransverse;
    c.schmidt = s.dispersion.schmidt;
    c.fischer_width_m = s.dispersion.fischerWidth;
    c.fischer_transverse = s.dispersion.fischerTransverse;
    c.courant = s.limits.courant;
    c.diffusion_number = s.limits.diffusionNumber;
    c.max_substeps = s.limits.maxSubsteps;
    c.decay_rate_per_s = s.decayRate;
    c.decay_while_stranded = s.decayWhileStranded ? 1 : 0;
    c.max_life_s = s.maxLife;
    c.max_step_s = s.maxStep;
    c.output_stride = s.outputStride;
    c.seed = s.seed;
    return c;
}

TracerSettings fromC(const SWMM_ParticleSettings& c) {
    const auto finite = [](double v) { return std::isfinite(v); };
    require(c.dispersion >= 0 && c.dispersion <= int(DispersionSource::Fischer),
            "Unknown dispersion model");
    require(finite(c.dry_depth_m) && c.dry_depth_m >= 0, "dry_depth_m must be finite and >= 0");
    for (double v : {c.longitudinal_m2s, c.transverse_m2s, c.elder_longitudinal,
                     c.elder_transverse, c.schmidt, c.fischer_width_m, c.fischer_transverse,
                     c.decay_rate_per_s, c.max_life_s, c.max_step_s})
        require(finite(v) && v >= 0, "Dispersion, decay and time settings must be finite and >= 0");
    require(finite(c.courant) && c.courant > 0, "courant must be positive");
    require(finite(c.diffusion_number) && c.diffusion_number > 0,
            "diffusion_number must be positive");
    require(c.max_substeps >= 1, "max_substeps must be at least 1");
    require(c.output_stride >= 1, "output_stride must be at least 1");
    TracerSettings s;
    s.dryDepth = c.dry_depth_m;
    s.dispersion.source = DispersionSource(c.dispersion);
    s.dispersion.longitudinal = c.longitudinal_m2s;
    s.dispersion.transverse = c.transverse_m2s;
    s.dispersion.elderLongitudinal = c.elder_longitudinal;
    s.dispersion.elderTransverse = c.elder_transverse;
    s.dispersion.schmidt = c.schmidt;
    s.dispersion.fischerWidth = c.fischer_width_m;
    s.dispersion.fischerTransverse = c.fischer_transverse;
    s.limits.courant = c.courant;
    s.limits.diffusionNumber = c.diffusion_number;
    s.limits.maxSubsteps = c.max_substeps;
    s.decayRate = c.decay_rate_per_s;
    s.decayWhileStranded = c.decay_while_stranded != 0;
    s.maxLife = c.max_life_s;
    s.maxStep = c.max_step_s;
    s.outputStride = c.output_stride;
    s.seed = c.seed;
    return s;
}

SWMM_ParticleSchedule toC(const ReleaseSchedule& r) {
    SWMM_ParticleSchedule c{};
    c.mode = int(r.mode);
    c.start_s = r.start;
    c.duration_s = r.duration;
    c.mass = r.mass;
    c.rate_per_s = r.rate;
    c.particle_count = r.particleCount;
    return c;
}

ReleaseSchedule fromC(const SWMM_ParticleSchedule& c) {
    require(c.mode == SWMM_PTRACK_RELEASE_PULSE || c.mode == SWMM_PTRACK_RELEASE_CONSTANT,
            "Unknown release mode");
    for (double v : {c.start_s, c.duration_s, c.mass, c.rate_per_s})
        require(std::isfinite(v) && v >= 0, "Schedule values must be finite and >= 0");
    require(c.particle_count >= 1, "particle_count must be at least 1");
    ReleaseSchedule r;
    r.mode = ReleaseMode(c.mode);
    r.start = c.start_s;
    r.duration = c.duration_s;
    r.mass = c.mass;
    r.rate = c.rate_per_s;
    r.particleCount = c.particle_count;
    return r;
}

SWMM_ParticleSource toC(const ReleaseSource& s) {
    SWMM_ParticleSource c{};
    c.kind = int(s.kind);
    c.source_id = s.sourceId;
    c.cell = s.cell;
    c.weight = s.weight;
    for (int k = 0; k < 3; ++k) {
        c.x[k] = s.points[size_t(k)].x;
        c.y[k] = s.points[size_t(k)].y;
    }
    return c;
}

ReleaseSource fromC(const SWMM_ParticleSource& c, const double* ring, int ringCount,
                    int cellCount) {
    require(c.kind >= 0 && c.kind <= int(ReleaseSource::Kind::Polygon), "Unknown source kind");
    require(std::isfinite(c.weight) && c.weight >= 0, "Source weight must be finite and >= 0");
    ReleaseSource s;
    s.kind = ReleaseSource::Kind(c.kind);
    s.sourceId = c.source_id;
    s.weight = c.weight;
    for (int k = 0; k < ReleaseSource::pointCount(s.kind); ++k) {
        require(std::isfinite(c.x[k]) && std::isfinite(c.y[k]), "Source coordinates must be finite");
        s.points[size_t(k)] = {c.x[k], c.y[k]};
    }
    if (s.kind == ReleaseSource::Kind::Cell) {
        if (c.cell < 0 || c.cell >= cellCount)
            throw std::out_of_range("Source cell is outside the mesh");
        s.cell = c.cell;
    }
    if (s.kind == ReleaseSource::Kind::Polygon) {
        require(ring != nullptr && ringCount >= 3, "A polygon source needs a ring of 3+ points");
        for (int k = 0; k < ringCount; ++k) {
            require(std::isfinite(ring[2 * k]) && std::isfinite(ring[2 * k + 1]),
                    "Ring coordinates must be finite");
            s.ring.push_back({ring[2 * k], ring[2 * k + 1]});
        }
    }
    return s;
}

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
struct Tracker {
    TraceResults results;
    TracerSettings settings;
    ReleaseSchedule schedule;
    std::vector<ReleaseSource> sources;
    std::vector<ArrivalTarget> targets;
    TraceReply reply;
    bool ran = false;
    const TraceReply& run() const {
        if (!ran)
            throw NoRun();
        return reply;
    }
};
struct Trace {
    ParticleTraceReader reader;
};
Tracker& tracker(SWMM_ParticleTracker h) { return *static_cast<Tracker*>(h); }
Trace& trace(SWMM_ParticleTrace h) { return *static_cast<Trace*>(h); }

void checkedRead(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why);
}
#else
int unavailable() {
    error = "Engine was built without 2D HDF5 result support";
    return SWMM_ERR_PLUGIN;
}
#endif
} // namespace

extern "C" {

int swmm_ptrack_available(void) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return 1;
#else
    return 0;
#endif
}

const char* swmm_ptrack_error(void) { return error.c_str(); }

void swmm_ptrack_default_settings(SWMM_ParticleSettings* settings) {
    if (settings)
        *settings = toC(TracerSettings{});
}

void swmm_ptrack_default_schedule(SWMM_ParticleSchedule* schedule) {
    if (schedule)
        *schedule = toC(ReleaseSchedule{});
}

int swmm_ptrack_default_path(const char* results_path, char* buffer, size_t capacity,
                             size_t* required) {
    return invoke(&error, [&] {
        require(results_path && *results_path, "A results file path is required");
        copyText(defaultTracePath(results_path), buffer, capacity, required);
    });
}

int swmm_ptrack_open(const char* results_path, SWMM_ParticleTracker* out) {
    if (!out) {
        error = "Tracker handle pointer is null";
        return SWMM_ERR_BADPARAM;
    }
    *out = nullptr;
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(out, [&] {
        require(results_path && *results_path, "A results file path is required");
        auto owned = std::make_unique<Tracker>();
        std::string why;
        if (!owned->results.open(results_path, &why))
            throw std::runtime_error(why);
        *out = owned.release();
    });
#else
    (void)results_path;
    return unavailable();
#endif
}

void swmm_ptrack_close(SWMM_ParticleTracker h) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    delete static_cast<Tracker*>(h);
#else
    (void)h;
#endif
}

int swmm_ptrack_get_info(SWMM_ParticleTracker h, SWMM_ParticleResultsInfo* info) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(info != nullptr, "Info pointer is null");
        auto& t = tracker(h);
        const auto& mesh = t.results.mesh();
        const auto& days = t.results.days();
        *info = SWMM_ParticleResultsInfo{};
        info->cell_count = mesh.cellCount;
        info->triangle_count = mesh.triangleCount();
        info->vertex_count = int(mesh.vertices.size());
        info->frame_count = int(days.size());
        info->has_edge_flux = t.results.hasEdgeFlux();
        info->has_mannings_n = t.results.hasManningN();
        info->has_eddy_viscosity = t.results.hasEddyViscosity();
        info->has_coupling_flux = t.results.hasCouplingFlux();
        info->time_origin_days = days.empty() ? 0. : days.front();
        info->duration_s =
            days.size() < 2 ? 0. : (days.back() - days.front()) * openswmm::constants::SEC_PER_DAY;
        info->metres_per_model_unit = t.results.metresPerModelUnit();
        const auto extent = mesh.extent();
        std::copy(extent.begin(), extent.end(), info->extent);
    });
#else
    (void)h, (void)info;
    return unavailable();
#endif
}

int swmm_ptrack_set_settings(SWMM_ParticleTracker h, const SWMM_ParticleSettings* settings) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(settings != nullptr, "Settings pointer is null");
        tracker(h).settings = fromC(*settings);
    });
#else
    (void)h, (void)settings;
    return unavailable();
#endif
}

int swmm_ptrack_get_settings(SWMM_ParticleTracker h, SWMM_ParticleSettings* settings) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(settings != nullptr, "Settings pointer is null");
        *settings = toC(tracker(h).settings);
    });
#else
    (void)h, (void)settings;
    return unavailable();
#endif
}

int swmm_ptrack_set_schedule(SWMM_ParticleTracker h, const SWMM_ParticleSchedule* schedule) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(schedule != nullptr, "Schedule pointer is null");
        tracker(h).schedule = fromC(*schedule);
    });
#else
    (void)h, (void)schedule;
    return unavailable();
#endif
}

int swmm_ptrack_get_schedule(SWMM_ParticleTracker h, SWMM_ParticleSchedule* schedule) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(schedule != nullptr, "Schedule pointer is null");
        *schedule = toC(tracker(h).schedule);
    });
#else
    (void)h, (void)schedule;
    return unavailable();
#endif
}

int swmm_ptrack_add_source(SWMM_ParticleTracker h, const SWMM_ParticleSource* source,
                           const double* ring_xy, int ring_count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(source != nullptr, "Source pointer is null");
        auto& t = tracker(h);
        t.sources.push_back(fromC(*source, ring_xy, ring_count, t.results.mesh().cellCount));
    });
#else
    (void)h, (void)source, (void)ring_xy, (void)ring_count;
    return unavailable();
#endif
}

int swmm_ptrack_clear_sources(SWMM_ParticleTracker h) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] { tracker(h).sources.clear(); });
#else
    (void)h;
    return unavailable();
#endif
}

int swmm_ptrack_add_target(SWMM_ParticleTracker h, const char* name, const int* cells,
                           int cell_count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(name != nullptr, "Target name is null");
        require(cells != nullptr && cell_count >= 1, "A target needs at least one cell");
        auto& t = tracker(h);
        ArrivalTarget target;
        target.name = name;
        for (int i = 0; i < cell_count; ++i) {
            if (cells[i] < 0 || cells[i] >= t.results.mesh().cellCount)
                throw std::out_of_range("Target cell is outside the mesh");
            target.cells.push_back(cells[i]);
        }
        t.targets.push_back(std::move(target));
    });
#else
    (void)h, (void)name, (void)cells, (void)cell_count;
    return unavailable();
#endif
}

int swmm_ptrack_clear_targets(SWMM_ParticleTracker h) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] { tracker(h).targets.clear(); });
#else
    (void)h;
    return unavailable();
#endif
}

int swmm_ptrack_locate(SWMM_ParticleTracker h, double x, double y, int* triangle, int* cell) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& mesh = tracker(h).results.mesh();
        const int tri = mesh.locate({x, y});
        if (triangle)
            *triangle = tri;
        if (cell)
            *cell = tri < 0 ? -1 : mesh.triangleCell[size_t(tri)];
    });
#else
    (void)h, (void)x, (void)y, (void)triangle, (void)cell;
    return unavailable();
#endif
}

int swmm_ptrack_run(SWMM_ParticleTracker h, const char* output_path,
                    SWMM_ParticleProgress progress, void* user) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    error.clear();
    if (!h) {
        error = "Particle tracking handle is closed";
        return SWMM_ERR_BADHANDLE;
    }
    auto& t = tracker(h);
    t.ran = false;
    t.reply = TraceReply{};
    TraceRequest request;
    request.outputPath = output_path ? output_path : "";
    request.settings = t.settings;
    request.schedule = t.schedule;
    request.sources = t.sources;
    request.targets = t.targets;
    if (request.sources.empty()) {
        error = "No release sources";
        return SWMM_ERR_BADPARAM;
    }
    TraceProgress callback;
    if (progress)
        callback = [&](double fraction, const char* stage) {
            return progress(fraction, stage, user) == 0;
        };
    try {
        t.reply = runTrace(t.results, request, callback);
    } catch (const std::bad_alloc&) {
        error = "Cannot allocate particle tracking buffer";
        return SWMM_ERR_NOMEM;
    } catch (const std::exception& e) {
        error = e.what();
        return SWMM_ERR_INTERNAL;
    }
    switch (t.reply.failure) {
    case TraceFailure::None:
        t.ran = true;
        return SWMM_OK;
    case TraceFailure::Request:
        error = t.reply.error;
        return SWMM_ERR_BADPARAM;
    case TraceFailure::Io:
        error = t.reply.error;
        return SWMM_ERR_IO;
    case TraceFailure::Cancelled:
        error = t.reply.error;
        return SWMM_ERR_CANCELLED;
    }
    return SWMM_ERR_INTERNAL;
#else
    (void)h, (void)output_path, (void)progress, (void)user;
    return unavailable();
#endif
}

int swmm_ptrack_get_run_info(SWMM_ParticleTracker h, SWMM_ParticleRunInfo* info) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(info != nullptr, "Info pointer is null");
        const auto& t = tracker(h);
        const auto& r = t.run().result;
        *info = SWMM_ParticleRunInfo{};
        info->output_frames = r.outputFrames;
        info->particle_count = t.schedule.particleCount;
        info->unplaced = r.unplaced;
        info->held_warnings = r.heldWarnings;
        info->released_count = int(r.released.size());
        info->boundary_exit_count = int(r.boundaryExits.size());
        info->coupling_exit_count = int(r.couplingExits.size());
        info->target_count = int(t.targets.size());
        std::copy(r.balance.begin(), r.balance.end(), info->balance);
    });
#else
    (void)h, (void)info;
    return unavailable();
#endif
}

int swmm_ptrack_output_path(SWMM_ParticleTracker h, char* buffer, size_t capacity,
                            size_t* required) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] { copyText(tracker(h).run().outputPath, buffer, capacity, required); });
#else
    (void)h, (void)buffer, (void)capacity, (void)required;
    return unavailable();
#endif
}

int swmm_ptrack_get_boundary_exits(SWMM_ParticleTracker h, int* triangle, int* edge,
                                   double* mass, int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& exits = tracker(h).run().result.boundaryExits;
        std::vector<int> tris, edges;
        std::vector<double> masses;
        for (const auto& [key, m] : exits) {
            tris.push_back(key.first);
            edges.push_back(key.second);
            masses.push_back(m);
        }
        copyArray(triangle, capacity, tris);
        copyArray(edge, capacity, edges);
        copyArray(mass, capacity, masses);
    });
#else
    (void)h, (void)triangle, (void)edge, (void)mass, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrack_get_coupling_exits(SWMM_ParticleTracker h, int* cell, double* mass,
                                   int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& exits = tracker(h).run().result.couplingExits;
        std::vector<int> cells;
        std::vector<double> masses;
        for (const auto& [c, m] : exits) {
            cells.push_back(c);
            masses.push_back(m);
        }
        copyArray(cell, capacity, cells);
        copyArray(mass, capacity, masses);
    });
#else
    (void)h, (void)cell, (void)mass, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrack_get_released(SWMM_ParticleTracker h, int* source_id, int* particles,
                             double* mass, int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& released = tracker(h).run().result.released;
        std::vector<int> ids, counts;
        std::vector<double> masses;
        for (const auto& [id, totals] : released) {
            ids.push_back(id);
            counts.push_back(totals.first);
            masses.push_back(totals.second);
        }
        copyArray(source_id, capacity, ids);
        copyArray(particles, capacity, counts);
        copyArray(mass, capacity, masses);
    });
#else
    (void)h, (void)source_id, (void)particles, (void)mass, (void)capacity;
    return unavailable();
#endif
}

/* ---- trace reader -------------------------------------------------------------------- */

int swmm_ptrace_open(const char* path, SWMM_ParticleTrace* out) {
    if (!out) {
        error = "Trace handle pointer is null";
        return SWMM_ERR_BADPARAM;
    }
    *out = nullptr;
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(out, [&] {
        require(path && *path, "A trace file path is required");
        auto owned = std::make_unique<Trace>();
        std::string why;
        if (!owned->reader.open(path, &why)) {
            if (why.find("is not a particle trace file") != std::string::npos)
                throw std::invalid_argument(why);
            throw std::runtime_error(why);
        }
        *out = owned.release();
    });
#else
    (void)path;
    return unavailable();
#endif
}

void swmm_ptrace_close(SWMM_ParticleTrace h) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    delete static_cast<Trace*>(h);
#else
    (void)h;
#endif
}

int swmm_ptrace_get_info(SWMM_ParticleTrace h, SWMM_ParticleTraceInfo* info) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(info != nullptr, "Info pointer is null");
        const auto& r = trace(h).reader;
        const auto& hd = r.header();
        *info = SWMM_ParticleTraceInfo{};
        info->format_version = hd.formatVersion;
        info->results_frames = hd.resultsFrames;
        info->cell_count = hd.cellCount;
        info->frame_count = r.frameCount();
        info->source_count = int(hd.sources.size());
        info->target_count = int(hd.targets.size());
        info->released_count = int(hd.released.size());
        info->particle_count = scheduleFromJson(hd.schedule).particleCount;
        info->unplaced = hd.unplaced;
        info->held_warnings = hd.heldWarnings;
        info->has_extent = hd.hasExtent ? 1 : 0;
        std::vector<float> probe;
        info->has_arrival_mass =
            !hd.targets.size() ? 0 : (r.readArrivalMass(0, probe) ? 1 : 0);
        info->metres_per_model_unit = hd.metresPerModelUnit;
        info->time_origin_days = hd.timeOriginDays;
        info->results_size = double(hd.resultsSize);
        info->results_modified_ms = double(hd.resultsModified);
        std::copy(hd.extent.begin(), hd.extent.end(), info->extent);
        const auto range = [&](const char* name, double* out) {
            const auto it = r.ranges().find(name);
            if (it != r.ranges().end()) {
                out[0] = it->second.first;
                out[1] = it->second.second;
            }
        };
        range("age", info->range_age);
        range("mass", info->range_mass);
        range("speed", info->range_speed);
        range("depth", info->range_depth);
        range("concentration", info->range_concentration);
    });
#else
    (void)h, (void)info;
    return unavailable();
#endif
}

int swmm_ptrace_results_path(SWMM_ParticleTrace h, char* buffer, size_t capacity,
                             size_t* required) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        copyText(trace(h).reader.header().resultsPath, buffer, capacity, required);
    });
#else
    (void)h, (void)buffer, (void)capacity, (void)required;
    return unavailable();
#endif
}

int swmm_ptrace_crs(SWMM_ParticleTrace h, char* buffer, size_t capacity, size_t* required) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] { copyText(trace(h).reader.header().crs, buffer, capacity, required); });
#else
    (void)h, (void)buffer, (void)capacity, (void)required;
    return unavailable();
#endif
}

int swmm_ptrace_get_settings(SWMM_ParticleTrace h, SWMM_ParticleSettings* settings) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(settings != nullptr, "Settings pointer is null");
        *settings = toC(settingsFromJson(trace(h).reader.header().settings));
    });
#else
    (void)h, (void)settings;
    return unavailable();
#endif
}

int swmm_ptrace_get_schedule(SWMM_ParticleTrace h, SWMM_ParticleSchedule* schedule) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(schedule != nullptr, "Schedule pointer is null");
        *schedule = toC(scheduleFromJson(trace(h).reader.header().schedule));
    });
#else
    (void)h, (void)schedule;
    return unavailable();
#endif
}

int swmm_ptrace_get_source(SWMM_ParticleTrace h, int index, SWMM_ParticleSource* source,
                           double* ring_xy, int ring_capacity, int* ring_count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& sources = trace(h).reader.header().sources;
        if (index < 0 || size_t(index) >= sources.size())
            throw std::out_of_range("Source index out of range");
        const ReleaseSource s = sourceFromJson(sources.at(size_t(index)));
        if (source)
            *source = toC(s);
        if (ring_count)
            *ring_count = int(s.ring.size());
        if (ring_xy) {
            if (ring_capacity < int(s.ring.size()))
                throw ShortBuffer();
            for (size_t k = 0; k < s.ring.size(); ++k) {
                ring_xy[2 * k] = s.ring[k].x;
                ring_xy[2 * k + 1] = s.ring[k].y;
            }
        }
    });
#else
    (void)h, (void)index, (void)source, (void)ring_xy, (void)ring_capacity, (void)ring_count;
    return unavailable();
#endif
}

int swmm_ptrace_get_target(SWMM_ParticleTrace h, int index, char* name, size_t name_capacity,
                           size_t* name_required, int* cells, int cell_capacity,
                           int* cell_count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(name_required != nullptr && cell_count != nullptr, "Count pointers are null");
        const auto& targets = trace(h).reader.header().targets;
        if (index < 0 || size_t(index) >= targets.size())
            throw std::out_of_range("Target index out of range");
        const ArrivalTarget t = targetFromJson(targets.at(size_t(index)));
        *cell_count = int(t.cells.size());
        *name_required = t.name.size() + 1;
        bool shortName = false, shortCells = false;
        if (name) {
            if (name_capacity < *name_required)
                shortName = true;
            else
                std::memcpy(name, t.name.c_str(), *name_required);
        }
        if (cells) {
            if (cell_capacity < *cell_count)
                shortCells = true;
            else
                std::copy(t.cells.begin(), t.cells.end(), cells);
        }
        if (shortName || shortCells)
            throw ShortBuffer();
    });
#else
    (void)h, (void)index, (void)name, (void)name_capacity, (void)name_required, (void)cells,
        (void)cell_capacity, (void)cell_count;
    return unavailable();
#endif
}

int swmm_ptrace_get_released(SWMM_ParticleTrace h, int* source_id, int* particles, double* mass,
                             int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& released = trace(h).reader.header().released;
        std::vector<int> ids, counts;
        std::vector<double> masses;
        for (const auto& row : released.items()) {
            ids.push_back(row.integer("source_id", 0));
            counts.push_back(row.integer("particles", 0));
            masses.push_back(row.number("mass", 0));
        }
        copyArray(source_id, capacity, ids);
        copyArray(particles, capacity, counts);
        copyArray(mass, capacity, masses);
    });
#else
    (void)h, (void)source_id, (void)particles, (void)mass, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrace_times(SWMM_ParticleTrace h, double* days, int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(days != nullptr, "Output array is null");
        copyArray(days, capacity, trace(h).reader.timesDays());
    });
#else
    (void)h, (void)days, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrace_result_frames(SWMM_ParticleTrace h, int* frames, int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(frames != nullptr, "Output array is null");
        copyArray(frames, capacity, trace(h).reader.resultFrames());
    });
#else
    (void)h, (void)frames, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrace_frame_size(SWMM_ParticleTrace h, int frame, int* count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(count != nullptr, "Count pointer is null");
        const auto& r = trace(h).reader;
        if (frame < 0 || frame >= r.frameCount())
            throw std::out_of_range("Frame index out of range");
        *count = r.frameSize(frame);
    });
#else
    (void)h, (void)frame, (void)count;
    return unavailable();
#endif
}

int swmm_ptrace_read_frame(SWMM_ParticleTrace h, int frame, SWMM_ParticleRecord* records,
                           int capacity, int* count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(count != nullptr, "Count pointer is null");
        const auto& r = trace(h).reader;
        if (frame < 0 || frame >= r.frameCount())
            throw std::out_of_range("Frame index out of range");
        *count = r.frameSize(frame);
        if (!records)
            return;
        if (capacity < *count)
            throw ShortBuffer();
        ParticleFrameData data;
        std::string why;
        checkedRead(r.readFrame(frame, data, &why), why);
        for (int i = 0; i < data.size(); ++i) {
            auto& rec = records[i];
            rec.id = int(data.id[size_t(i)]);
            rec.source = int(data.source[size_t(i)]);
            rec.state = int(data.state[size_t(i)]);
            rec.cell = data.cell[size_t(i)];
            rec.x = data.x[size_t(i)];
            rec.y = data.y[size_t(i)];
            rec.age_s = data.age[size_t(i)];
            rec.mass = data.mass[size_t(i)];
            rec.speed_mps = data.speed[size_t(i)];
            rec.depth_m = data.depth[size_t(i)];
        }
    });
#else
    (void)h, (void)frame, (void)records, (void)capacity, (void)count;
    return unavailable();
#endif
}

int swmm_ptrace_read_concentration(SWMM_ParticleTrace h, int frame, float* values,
                                   int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(values != nullptr, "Output array is null");
        const auto& r = trace(h).reader;
        if (frame < 0 || frame >= r.frameCount())
            throw std::out_of_range("Frame index out of range");
        std::vector<float> row;
        std::string why;
        checkedRead(r.readConcentration(frame, row, &why), why);
        copyArray(values, capacity, row);
    });
#else
    (void)h, (void)frame, (void)values, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrace_read_balance(SWMM_ParticleTrace h, double* rows, int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(rows != nullptr, "Output array is null");
        std::vector<double> values;
        std::vector<std::string> terms;
        std::string why;
        checkedRead(trace(h).reader.readBalance(values, terms, &why), why);
        copyArray(rows, capacity, values);
    });
#else
    (void)h, (void)rows, (void)capacity;
    return unavailable();
#endif
}

int swmm_ptrace_read_boundary_exits(SWMM_ParticleTrace h, int* triangle, int* edge, double* mass,
                                    int capacity, int* count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(count != nullptr, "Count pointer is null");
        std::vector<int> tris, edges;
        std::vector<double> masses;
        std::string why;
        checkedRead(trace(h).reader.readBoundaryExits(tris, edges, masses, &why), why);
        *count = int(masses.size());
        copyArray(triangle, capacity, tris);
        copyArray(edge, capacity, edges);
        copyArray(mass, capacity, masses);
    });
#else
    (void)h, (void)triangle, (void)edge, (void)mass, (void)capacity, (void)count;
    return unavailable();
#endif
}

int swmm_ptrace_read_coupling_exits(SWMM_ParticleTrace h, int* cell, double* mass, int capacity,
                                    int* count) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        require(count != nullptr, "Count pointer is null");
        std::vector<int> cells;
        std::vector<double> masses;
        std::string why;
        checkedRead(trace(h).reader.readCouplingExits(cells, masses, &why), why);
        *count = int(masses.size());
        copyArray(cell, capacity, cells);
        copyArray(mass, capacity, masses);
    });
#else
    (void)h, (void)cell, (void)mass, (void)capacity, (void)count;
    return unavailable();
#endif
}

int swmm_ptrace_read_arrivals(SWMM_ParticleTrace h, int target, float* first_arrival_s,
                              float* mass, int capacity) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    return invoke(h, [&] {
        const auto& r = trace(h).reader;
        if (target < 0 || size_t(target) >= r.header().targets.size())
            throw std::out_of_range("Target index out of range");
        std::vector<float> values;
        std::string why;
        if (first_arrival_s) {
            if (!r.readArrivals(target, values, &why))
                throw std::out_of_range(why);
            copyArray(first_arrival_s, capacity, values);
        }
        if (mass) {
            if (!r.readArrivalMass(target, values, &why))
                throw std::out_of_range(why);
            copyArray(mass, capacity, values);
        }
    });
#else
    (void)h, (void)target, (void)first_arrival_s, (void)mass, (void)capacity;
    return unavailable();
#endif
}

} // extern "C"
