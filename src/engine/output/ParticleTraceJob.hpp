// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTraceJob.hpp
 * @brief     One particle tracking job: saved 2D results in, sidecar trace file out.
 *
 * TraceResults opens a 2D HDF5 results file through Output2DReader, builds the tracker's
 * display fan (a triangle cell is its own triangle; a quad splits on the elevation-ordered
 * diagonal of QuadVfr.hpp, the split the GUI draws) and serves frames with the edge fluxes
 * repacked to stride 4. runTrace() drives a TracerRun over it and writes the sidecar.
 *
 * Everything here needs the 2D HDF5 output (OPENSWMM_HAS_2D_HDF5_OUTPUT).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include "ParticleTraceFile.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace openswmm::ptrack {

/** @brief First unused `<results stem>.ptrace-<n>.h5` beside the results file. */
std::string defaultTracePath(const std::string& resultsPath);

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
/** @brief A saved 2D results file opened for particle tracking. */
class TraceResults {
public:
    TraceResults();
    ~TraceResults();
    TraceResults(const TraceResults&) = delete;
    TraceResults& operator=(const TraceResults&) = delete;

    /** @brief Open @p path, validate the mesh datasets and build the display fan. False with
     * @p error on any failure; the object is then unusable. */
    bool open(const std::string& path, std::string* error);
    const std::string& path() const;
    const TracerMesh& mesh() const;
    /** @brief Frame times, days since 1899-12-30. */
    const std::vector<double>& days() const;
    bool hasEdgeFlux() const;
    bool hasManningN() const;
    bool hasEddyViscosity() const;
    bool hasCouplingFlux() const;
    const std::string& crs() const;
    double metresPerModelUnit() const;
    int64_t fileSize() const;
    int64_t modifiedMs() const;
    /** @brief Per-cell Manning's n into the mesh (needed by Elder and Fischer). */
    bool loadManningN(std::string* error);
    /** @brief Depth, edge flux (stride 4) and the optional eddy viscosity and coupling flux of
     * frame @p index. */
    bool readFrame(int index, bool eddyViscosity, bool couplingFlux, TracerFrame& frame,
                   std::string* error);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

struct TraceRequest {
    std::string outputPath; ///< sidecar path; empty = defaultTracePath(results path)
    TracerSettings settings;
    ReleaseSchedule schedule;
    std::vector<ReleaseSource> sources;
    std::vector<ArrivalTarget> targets;
};

enum class TraceFailure { None, Request, Io, Cancelled };

struct TraceReply {
    std::string outputPath, error;
    TraceFailure failure = TraceFailure::None;
    TracerRunResult result;
    TraceFileHeader header;
};

/** @brief Progress in [0,1] with a stage name; return false to cancel. */
using TraceProgress = std::function<bool(double fraction, const char* stage)>;

/** @brief Run the job. Refuses results without `Mesh2_edge_flux`, a dispersion model whose
 * dataset the file lacks, or fewer than two frames (TraceFailure::Request); leaves no file
 * behind on error or cancellation. */
TraceReply runTrace(TraceResults& results, const TraceRequest& request,
                    const TraceProgress& progress = {});
#endif

} // namespace openswmm::ptrack
