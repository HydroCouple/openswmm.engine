// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTraceJob.cpp
 * @brief     One particle tracking job: saved 2D results in, sidecar trace file out.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ParticleTraceJob.hpp"
#include "../core/Constants.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <set>
#include <sstream>
#include <sys/stat.h>

namespace openswmm::ptrack {

std::string defaultTracePath(const std::string& resultsPath) {
    const std::filesystem::path results(resultsPath);
    const std::filesystem::path dir = results.parent_path();
    const std::string stem = results.stem().string();
    for (int n = 1;; ++n) {
        const std::filesystem::path candidate =
            dir / (stem + ".ptrace-" + std::to_string(n) + ".h5");
        std::error_code ec;
        if (!std::filesystem::exists(candidate, ec))
            return candidate.string();
    }
}

} // namespace openswmm::ptrack

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
#include "../io/Hdf5Mutex.hpp"
#include "Output2DReader.hpp"
#include <mutex>

namespace openswmm::ptrack {
namespace {
using Lock = std::lock_guard<std::recursive_mutex>;
constexpr double kSecondsPerDay = constants::SEC_PER_DAY;

int64_t fileModifiedMs(const std::string& path) {
#ifdef _WIN32
    struct _stat64 st{};
    if (_stat64(path.c_str(), &st) != 0)
        return 0;
#else
    struct stat st{};
    if (stat(path.c_str(), &st) != 0)
        return 0;
#endif
    return int64_t(st.st_mtime) * 1000;
}

/** @brief The elevation-ordered quad diagonal of QuadVfr.hpp::quadVfrPrecompute (and the
 * GUI's mesh::cellGeom): sub-triangles in the same order and corner order. */
void splitQuad(const std::array<int, 4>& v, const std::vector<double>& z, std::array<int, 3>& first,
               std::array<int, 3>& second) {
    int p[4] = {0, 1, 2, 3};
    for (int i = 1; i < 4; ++i) {
        const int key = p[i];
        int j = i - 1;
        while (j >= 0 && z[size_t(v[size_t(p[j])])] > z[size_t(v[size_t(key)])]) {
            p[j + 1] = p[j];
            --j;
        }
        p[j + 1] = key;
    }
    const int n1 = p[0], n2 = p[1], n3 = p[2], n4 = p[3];
    const auto adjacent = [](int a, int b) {
        const int d = (a - b + 4) % 4;
        return d == 1 || d == 3;
    };
    int t1[3], t2[3];
    if (!adjacent(n1, n4)) {
        t1[0] = n1, t1[1] = n2, t1[2] = n4;
        t2[0] = n1, t2[1] = n3, t2[2] = n4;
    } else if (adjacent(n2, n1)) {
        t1[0] = n1, t1[1] = n2, t1[2] = n4;
        t2[0] = n2, t2[1] = n3, t2[2] = n4;
    } else {
        t1[0] = n1, t1[1] = n3, t1[2] = n4;
        t2[0] = n2, t2[1] = n3, t2[2] = n4;
    }
    first = {v[size_t(t1[0])], v[size_t(t1[1])], v[size_t(t1[2])]};
    second = {v[size_t(t2[0])], v[size_t(t2[1])], v[size_t(t2[2])]};
}
} // namespace

struct TraceResults::Private {
    Output2DReader reader;
    std::string path, crs;
    std::set<std::string> datasets;
    TracerMesh mesh;
    std::vector<double> days;
    int edgeStride = 0;
    double metresPerModelUnit = 1;
    int64_t size = -1, modified = 0;
    std::vector<double> depthScratch, fluxScratch;

    bool has(const char* name) const { return datasets.count(name) > 0; }
    void shape(const char* name, int& rank, uint64_t* dims) const {
        int integer;
        uint64_t unlimited;
        reader.shape(name, rank, dims, integer, unlimited);
    }
    std::vector<double> readDoubles(const char* name, const std::vector<uint64_t>& start,
                                    const std::vector<uint64_t>& count) const {
        size_t total = 1;
        for (uint64_t c : count)
            total *= size_t(c);
        std::vector<double> out(total);
        std::vector<uint64_t> stride(count.size(), 1);
        reader.read(name, start.data(), count.data(), stride.data(), out.data(), total, false);
        return out;
    }
    std::vector<int64_t> readInts(const char* name, const std::vector<uint64_t>& start,
                                  const std::vector<uint64_t>& count) const {
        size_t total = 1;
        for (uint64_t c : count)
            total *= size_t(c);
        std::vector<int64_t> out(total);
        std::vector<uint64_t> stride(count.size(), 1);
        reader.read(name, start.data(), count.data(), stride.data(), out.data(), total, true);
        return out;
    }
    std::string attributeOr(const char* object, const char* name,
                            const std::string& fallback) const {
        try {
            return reader.attribute(object, name);
        } catch (const std::out_of_range&) {
            return fallback;
        }
    }
};

TraceResults::TraceResults() : d(std::make_unique<Private>()) {}
TraceResults::~TraceResults() {
    const Lock lock(io::resultHdf5Mutex());
    d.reset();
}

bool TraceResults::open(const std::string& path, std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    const auto fail = [&](const std::string& why) {
        if (error)
            *error = why;
        return false;
    };
    try {
        d->path = path;
        d->reader.open(path.c_str());
        {
            std::istringstream names(d->reader.datasets());
            std::string name;
            while (std::getline(names, name))
                d->datasets.insert(name);
        }
        int rank;
        uint64_t dims[8]{};
        d->shape("/Mesh2_face_nodes", rank, dims);
        const int nFace = int(dims[0]), width = int(dims[1]);
        d->edgeStride = width;
        d->shape("/Mesh2_node_x", rank, dims);
        const int nVert = int(dims[0]);
        const auto vx = d->readDoubles("/Mesh2_node_x", {0}, {uint64_t(nVert)});
        const auto vy = d->readDoubles("/Mesh2_node_y", {0}, {uint64_t(nVert)});
        std::vector<double> vz(size_t(nVert), 0.);
        if (d->has("/Mesh2_node_z"))
            vz = d->readDoubles("/Mesh2_node_z", {0}, {uint64_t(nVert)});
        const auto raw =
            d->readInts("/Mesh2_face_nodes", {0, 0}, {uint64_t(nFace), uint64_t(width)});
        // Padding: UGRID `_FillValue` (the engine writes -1) or any negative entry;
        // /Mesh2_face_nv (int8, 3|4), when present, is authoritative.
        const int64_t fill = std::strtoll(
            d->attributeOr("/Mesh2_face_nodes", "_FillValue", "-1").c_str(), nullptr, 10);
        std::vector<int64_t> nvs;
        if (width == 4 && d->has("/Mesh2_face_nv"))
            nvs = d->readInts("/Mesh2_face_nv", {0}, {uint64_t(nFace)});
        std::vector<std::array<int, 4>> cells(size_t(nFace), {-1, -1, -1, -1});
        for (int c = 0; c < nFace; ++c) {
            int nv = width;
            if (!nvs.empty() && (nvs[size_t(c)] == 3 || nvs[size_t(c)] == 4))
                nv = int(nvs[size_t(c)]);
            for (int k = 0; k < nv; ++k) {
                const int64_t v = raw[size_t(c) * width + k];
                if (v == fill || v < 0)
                    break;
                cells[size_t(c)][size_t(k)] = int(v);
            }
            if (cells[size_t(c)][2] < 0)
                return fail("Mesh2_face_nodes row " + std::to_string(c) +
                            " has fewer than 3 vertices");
        }
        // start_index "1" shifts to zero-based; without it, be liberal for third-party UGRID
        // files that clearly use the 1-based convention.
        int startIndex = 0;
        const std::string startText = d->attributeOr("/Mesh2_face_nodes", "start_index", "");
        int minIdx = std::numeric_limits<int>::max(), maxIdx = std::numeric_limits<int>::lowest();
        for (const auto& cell : cells)
            for (int k = 0; k < 4; ++k)
                if (cell[size_t(k)] >= 0 || k < 3) {
                    minIdx = std::min(minIdx, cell[size_t(k)]);
                    maxIdx = std::max(maxIdx, cell[size_t(k)]);
                }
        if (!startText.empty())
            startIndex = std::atoi(startText.c_str());
        else if (minIdx == 1 && maxIdx == nVert)
            startIndex = 1;
        if (startIndex != 0)
            for (auto& cell : cells)
                for (auto& v : cell)
                    if (v >= 0)
                        v -= startIndex;
        for (const auto& cell : cells)
            for (int k = 0; k < 4; ++k)
                if ((k < 3 || cell[size_t(k)] >= 0) &&
                    (cell[size_t(k)] < 0 || cell[size_t(k)] >= nVert))
                    return fail("Mesh2_face_nodes vertex index out of range");
        // Display fan.
        std::vector<std::array<int, 3>> triangles;
        std::vector<int> faceMap;
        triangles.reserve(size_t(nFace) * 2);
        faceMap.reserve(size_t(nFace) * 2);
        for (int c = 0; c < nFace; ++c) {
            const auto& cell = cells[size_t(c)];
            if (cell[3] < 0) {
                triangles.push_back({cell[0], cell[1], cell[2]});
                faceMap.push_back(c);
                continue;
            }
            std::array<int, 3> first, second;
            splitQuad(cell, vz, first, second);
            triangles.push_back(first);
            faceMap.push_back(c);
            triangles.push_back(second);
            faceMap.push_back(c);
        }
        std::string meshError;
        if (!TracerMesh::build(vx, vy, cells, triangles, faceMap, d->mesh, &meshError))
            return fail(meshError);
        d->shape("/time", rank, dims);
        d->days = d->readDoubles("/time", {0}, {dims[0]});
        if (d->has("/crs")) {
            d->crs = d->attributeOr("/crs", "model_crs", "");
            const std::string scale = d->attributeOr("/crs", "metres_per_model_unit", "");
            if (!scale.empty()) {
                const double value = std::strtod(scale.c_str(), nullptr);
                if (value > 0 && std::isfinite(value))
                    d->metresPerModelUnit = value;
            }
        }
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        d->size = ec ? -1 : int64_t(size);
        d->modified = fileModifiedMs(path);
        return true;
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

const std::string& TraceResults::path() const {
    return d->path;
}
const TracerMesh& TraceResults::mesh() const {
    return d->mesh;
}
const std::vector<double>& TraceResults::days() const {
    return d->days;
}
bool TraceResults::hasEdgeFlux() const {
    return d->has("/Mesh2_edge_flux");
}
bool TraceResults::hasManningN() const {
    return d->has("/Mesh2_face_mannings_n");
}
bool TraceResults::hasEddyViscosity() const {
    return d->has("/Mesh2_face_eddy_viscosity");
}
bool TraceResults::hasCouplingFlux() const {
    return d->has("/Mesh2_face_coupling_flux");
}
const std::string& TraceResults::crs() const {
    return d->crs;
}
double TraceResults::metresPerModelUnit() const {
    return d->metresPerModelUnit;
}
int64_t TraceResults::fileSize() const {
    return d->size;
}
int64_t TraceResults::modifiedMs() const {
    return d->modified;
}

bool TraceResults::loadManningN(std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    try {
        if (!hasManningN()) {
            if (error)
                *error = "The results file has no Mesh2_face_mannings_n";
            return false;
        }
        const auto values =
            d->readDoubles("/Mesh2_face_mannings_n", {0}, {uint64_t(d->mesh.cellCount)});
        d->mesh.manningN.assign(values.begin(), values.end());
        return true;
    } catch (const std::exception& e) {
        if (error)
            *error = e.what();
        return false;
    }
}

bool TraceResults::readFrame(int index, bool eddyViscosity, bool couplingFlux, TracerFrame& frame,
                             std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    try {
        const uint64_t nc = uint64_t(d->mesh.cellCount), k = uint64_t(index);
        const auto face = [&](const char* name, std::vector<float>& out) {
            const auto values = d->readDoubles(name, {k, 0}, {1, nc});
            out.assign(values.begin(), values.end());
        };
        face("/Mesh2_face_depth", frame.depth);
        const uint64_t w = uint64_t(d->edgeStride);
        const auto flux = d->readDoubles("/Mesh2_edge_flux", {k, 0, 0}, {1, nc, w});
        frame.edgeFlux.assign(size_t(nc) * TracerMesh::kEdgeStride, 0.f);
        for (uint64_t c = 0; c < nc; ++c)
            for (uint64_t e = 0; e < w && e < uint64_t(TracerMesh::kEdgeStride); ++e)
                frame.edgeFlux[size_t(c) * TracerMesh::kEdgeStride + size_t(e)] =
                    float(flux[size_t(c * w + e)]);
        if (eddyViscosity)
            face("/Mesh2_face_eddy_viscosity", frame.eddyViscosity);
        else
            frame.eddyViscosity.clear();
        if (couplingFlux)
            face("/Mesh2_face_coupling_flux", frame.couplingFlux);
        else
            frame.couplingFlux.clear();
        return true;
    } catch (const std::exception& e) {
        if (error)
            *error = e.what();
        return false;
    }
}

TraceReply runTrace(TraceResults& results, const TraceRequest& request,
                    const TraceProgress& progress) {
    TraceReply reply;
    reply.outputPath =
        request.outputPath.empty() ? defaultTracePath(results.path()) : request.outputPath;
    const auto refuse = [&](TraceFailure failure, const std::string& why) {
        reply.failure = failure;
        reply.error = why;
        return reply;
    };
    const auto report = [&](double fraction, const char* stage) {
        return !progress || progress(fraction, stage);
    };
    if (!report(0, "Reading the mesh"))
        return refuse(TraceFailure::Cancelled, "Cancelled");
    const std::filesystem::path resultsFile(results.path());
    if (!results.hasEdgeFlux())
        return refuse(TraceFailure::Request,
                      resultsFile.filename().string() +
                          " has no edge fluxes (Mesh2_edge_flux). The tracker needs them to keep "
                          "particles out of walls; re-run the model with the default 2D report "
                          "variables.");
    const TracerMesh& mesh = results.mesh();
    std::vector<ReleaseSource> sources;
    std::string error;
    if (!expandReleaseSources(request.sources, mesh, sources, &error))
        return refuse(TraceFailure::Request, error);
    const auto& dispersion = request.settings.dispersion;
    const bool manning = dispersion.source == DispersionSource::Elder ||
                         dispersion.source == DispersionSource::Fischer;
    if (manning && !results.loadManningN(&error))
        return refuse(TraceFailure::Request,
                      std::string("The ") +
                          (dispersion.source == DispersionSource::Elder ? "Elder" : "Fischer") +
                          " formula needs Manning's n per cell, and the results file has no "
                          "Mesh2_face_mannings_n.");
    if (dispersion.source == DispersionSource::EddyViscosity && !results.hasEddyViscosity())
        return refuse(TraceFailure::Request,
                      "The results file has no eddy viscosity (Mesh2_face_eddy_viscosity); the "
                      "run had no turbulence closure.");
    const bool coupling = results.hasCouplingFlux();
    const std::vector<double>& days = results.days();
    if (days.size() < 2)
        return refuse(TraceFailure::Request, "The results file has fewer than two time steps.");
    std::vector<double> seconds(days.size());
    for (size_t i = 0; i < days.size(); ++i)
        seconds[i] = (days[i] - days[0]) * kSecondsPerDay;

    TraceFileHeader header;
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(resultsFile, ec);
    header.resultsPath = ec ? results.path() : absolute.string();
    header.resultsSize = results.fileSize();
    header.resultsModified = results.modifiedMs();
    header.resultsFrames = int(days.size());
    header.cellCount = mesh.cellCount;
    header.crs = results.crs();
    header.metresPerModelUnit = results.metresPerModelUnit();
    header.timeOriginDays = days[0];
    if (!mesh.vertices.empty()) {
        header.hasExtent = true;
        header.extent = mesh.extent();
    }
    header.settings = toJson(request.settings);
    header.schedule = toJson(request.schedule);
    for (const auto& s : request.sources)
        header.sources.push(toJson(s));
    for (const auto& t : request.targets)
        header.targets.push(toJson(t));

    ParticleTraceWriter writer;
    if (!writer.create(reply.outputPath, header, &error))
        return refuse(TraceFailure::Io, error);
    std::string frameError, sinkError;
    const bool eddy = dispersion.source == DispersionSource::EddyViscosity;
    const auto provider = [&](int index, TracerFrame& frame) {
        return results.readFrame(index, eddy, coupling, frame, &frameError);
    };
    const auto sink = [&](const TracerOutputFrame& frame) {
        if (sinkError.empty())
            writer.appendFrame(frame, mesh, days[0] + frame.time / kSecondsPerDay, &sinkError);
    };
    if (!report(0, "Tracking particles")) {
        writer.abandon();
        return refuse(TraceFailure::Cancelled, "Cancelled");
    }
    TracerRun run(mesh, seconds, request.settings, request.schedule, sources, request.targets);
    reply.result = run.run(provider, sink, [&](double fraction) {
        return sinkError.empty() && report(fraction, "Tracking particles");
    });
    if (reply.result.cancelled) {
        writer.abandon();
        if (!sinkError.empty())
            return refuse(TraceFailure::Io, sinkError);
        return refuse(TraceFailure::Cancelled, "Cancelled");
    }
    if (!reply.result.error.empty() || !sinkError.empty()) {
        writer.abandon();
        std::string why = reply.result.error.empty() ? sinkError : reply.result.error;
        if (!frameError.empty() && reply.result.error.find("result frame") != std::string::npos)
            why += " (" + frameError + ")";
        return refuse(sinkError.empty() && frameError.empty() ? TraceFailure::Request
                                                              : TraceFailure::Io,
                      why);
    }
    if (!writer.finish(reply.result, request.targets, &error))
        return refuse(TraceFailure::Io, error);
    Json released = Json::array();
    for (const auto& [source, totals] : reply.result.released) {
        Json entry = Json::object();
        entry["source_id"] = source;
        entry["particles"] = totals.first;
        entry["mass"] = totals.second;
        released.push(entry);
    }
    header.released = released;
    header.unplaced = reply.result.unplaced;
    header.heldWarnings = reply.result.heldWarnings;
    reply.header = header;
    report(1, "Done");
    return reply;
}

} // namespace openswmm::ptrack
#endif
