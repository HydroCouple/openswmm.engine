// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTraceFile.hpp
 * @brief     The particle tracker's sidecar HDF5 file: header JSON forms, writer used by a
 *            run and reader used by viewers and reports.
 *
 * Layout (version 1), written next to the 2D results file as `<results stem>.ptrace-<n>.h5`:
 *   - root attributes: format_version, settings_json, schedule_json, sources_json,
 *     targets_json, results_path, results_size, results_modified, results_frames, cell_count,
 *     crs, metres_per_model_unit, time_origin_days, extent [minx,miny,maxx,maxy],
 *     range_<field> [min,max] (age, mass, speed, depth, concentration), released_json (per
 *     source: the particles and mass it placed), unplaced, held_warnings
 *   - /time [nOut] f64 days since 1899-12-30; /result_frame [nOut] i32;
 *     /frame_offset [nOut+1] i64 (frame f is particle rows [offset[f], offset[f+1]))
 *   - /particles/{id u32, source u16, state u8, cell i32, x f64, y f64, age f32, mass f32,
 *     speed f32, depth f32}: active and stranded particles of every output frame, flat,
 *     chunked and compressed
 *   - /concentration [nOut, nCell] f32 mass per m3 of water
 *   - /balance [nOut, 7] f64 with a `terms` attribute
 *   - /exits/boundary/{triangle i32, edge i32, mass f64}, /exits/coupling/{cell i32, mass f64}
 *   - /arrivals [nTargets, nParticles] f32 first-arrival seconds (NaN = never)
 *   - /arrival_mass [nTargets, nParticles] f32 mass on arriving (NaN = never; absent from
 *     traces written before it)
 *
 * The JSON forms compile in every build; the writer and reader need the 2D HDF5 output
 * (OPENSWMM_HAS_2D_HDF5_OUTPUT) and hold io::resultHdf5Mutex() in every call.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include "ParticleTraceJson.hpp"
#include "ParticleTracker.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace openswmm::ptrack {

// JSON forms, used by the sidecar header (and by the GUI's project file). Unknown keys are
// ignored and missing keys keep the defaults.
Json toJson(const DispersionModel& model);
DispersionModel dispersionFromJson(const Json& json);
Json toJson(const TracerSettings& settings);
TracerSettings settingsFromJson(const Json& json);
Json toJson(const ReleaseSchedule& schedule);
ReleaseSchedule scheduleFromJson(const Json& json);
Json toJson(const ReleaseSource& source);
ReleaseSource sourceFromJson(const Json& json);
Json toJson(const ArrivalTarget& target);
ArrivalTarget targetFromJson(const Json& json);

struct TraceFileHeader {
    int formatVersion = 1;
    std::string resultsPath;     ///< the 2D results file this trace was computed from
    int64_t resultsSize = -1;    ///< bytes, to detect a changed results file
    int64_t resultsModified = 0; ///< ms since the epoch
    int resultsFrames = 0;
    int cellCount = 0;
    std::string crs;
    double metresPerModelUnit = 1;
    double timeOriginDays = 0; ///< results frame 0, days since 1899-12-30
    bool hasExtent = false;
    std::array<double, 4> extent{}; ///< mesh bounds {minx, miny, maxx, maxy}
    Json settings = Json::object(), schedule = Json::object();
    Json sources = Json::array(), targets = Json::array();
    /** Per release source id: {source_id, particles, mass} placed over the run; written when
     *  the run finishes, empty for traces made before it was stored. */
    Json released = Json::array();
    int unplaced = -1;     ///< particles that started outside the mesh; -1 = not stored
    int heldWarnings = -1; ///< particle steps held at the step or reflection cap; -1 = not stored
};

/** @brief One stored output frame, as parallel arrays. */
struct ParticleFrameData {
    double timeDays = 0;
    int resultFrame = -1;
    std::vector<uint32_t> id;
    std::vector<uint16_t> source;
    std::vector<uint8_t> state;
    std::vector<int> cell;
    std::vector<double> x, y;
    std::vector<float> age, mass, speed, depth;
    int size() const { return int(id.size()); }
};

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
class ParticleTraceWriter {
public:
    ParticleTraceWriter();
    /** @brief A writer that was never finished abandons its file. */
    ~ParticleTraceWriter();
    ParticleTraceWriter(const ParticleTraceWriter&) = delete;
    ParticleTraceWriter& operator=(const ParticleTraceWriter&) = delete;

    bool create(const std::string& path, const TraceFileHeader& header, std::string* error);
    /** @brief Store the active and stranded particles, concentration and balance of @p frame. */
    bool appendFrame(const TracerOutputFrame& frame, const TracerMesh& mesh, double timeDays,
                     std::string* error);
    /** @brief Store exits, arrivals and attribute ranges, then close. */
    bool finish(const TracerRunResult& result, const std::vector<ArrivalTarget>& targets,
                std::string* error);
    /** @brief Close and delete the file (cancel or failure). */
    void abandon();
    const std::string& path() const;

private:
    struct Private;
    std::unique_ptr<Private> d;
};

class ParticleTraceReader {
public:
    ParticleTraceReader();
    ~ParticleTraceReader();
    ParticleTraceReader(const ParticleTraceReader&) = delete;
    ParticleTraceReader& operator=(const ParticleTraceReader&) = delete;

    bool open(const std::string& path, std::string* error);
    void close();
    bool isOpen() const;
    const std::string& path() const;
    const TraceFileHeader& header() const;
    int frameCount() const;
    const std::vector<double>& timesDays() const;
    const std::vector<int>& resultFrames() const;
    /** @brief Particle rows stored for frame @p index. */
    int frameSize(int index) const;
    /** @brief Whole-run [min, max] per particle field (age, mass, speed, depth) and of the
     *  cells' concentration; a trace written before the concentration range has none for it. */
    const std::map<std::string, std::pair<float, float>>& ranges() const;

    bool readFrame(int index, ParticleFrameData& out, std::string* error = nullptr) const;
    bool readConcentration(int index, std::vector<float>& out, std::string* error = nullptr) const;
    /** @param rows frameCount() x terms.size(), row-major. */
    bool readBalance(std::vector<double>& rows, std::vector<std::string>& terms,
                     std::string* error = nullptr) const;
    bool readBoundaryExits(std::vector<int>& triangle, std::vector<int>& edge,
                           std::vector<double>& mass, std::string* error = nullptr) const;
    bool readCouplingExits(std::vector<int>& cell, std::vector<double>& mass,
                           std::string* error = nullptr) const;
    std::vector<std::string> targetNames() const;
    bool readArrivals(int target, std::vector<float>& firstArrival,
                      std::string* error = nullptr) const;
    /** @brief The mass each particle held when it first reached @p target (NaN = never); false
     *  for a trace written before it was stored. */
    bool readArrivalMass(int target, std::vector<float>& mass, std::string* error = nullptr) const;

private:
    struct Private;
    std::unique_ptr<Private> d;
};
#endif

} // namespace openswmm::ptrack
