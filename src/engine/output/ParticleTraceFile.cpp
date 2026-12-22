// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTraceFile.cpp
 * @brief     The particle tracker's sidecar HDF5 file: header JSON forms, writer and reader.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ParticleTraceFile.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numeric>

namespace openswmm::ptrack {

// ---------------------------------------------------------------------------
// JSON forms

namespace {
Json pointJson(Point p) {
    Json a = Json::array();
    a.push(p.x);
    a.push(p.y);
    return a;
}
Point pointFromJson(const Json& v, Point fallback = {}) {
    return v.size() == 2 ? Point{v.at(0).toNumber(), v.at(1).toNumber()} : fallback;
}
} // namespace

Json toJson(const DispersionModel& m) {
    static const char* const names[] = {"constant", "elder", "eddy_viscosity", "fischer"};
    Json j = Json::object();
    j["source"] = names[int(m.source)];
    j["longitudinal"] = m.longitudinal;
    j["transverse"] = m.transverse;
    j["elder_longitudinal"] = m.elderLongitudinal;
    j["elder_transverse"] = m.elderTransverse;
    j["schmidt"] = m.schmidt;
    j["fischer_width"] = m.fischerWidth;
    j["fischer_transverse"] = m.fischerTransverse;
    return j;
}
DispersionModel dispersionFromJson(const Json& j) {
    DispersionModel m;
    const std::string source = j.string("source", "");
    m.source = source == "elder"            ? DispersionSource::Elder
               : source == "eddy_viscosity" ? DispersionSource::EddyViscosity
               : source == "fischer"        ? DispersionSource::Fischer
                                            : DispersionSource::Constant;
    m.longitudinal = j.number("longitudinal", m.longitudinal);
    m.transverse = j.number("transverse", m.transverse);
    m.elderLongitudinal = j.number("elder_longitudinal", m.elderLongitudinal);
    m.elderTransverse = j.number("elder_transverse", m.elderTransverse);
    m.schmidt = j.number("schmidt", m.schmidt);
    m.fischerWidth = j.number("fischer_width", m.fischerWidth);
    m.fischerTransverse = j.number("fischer_transverse", m.fischerTransverse);
    return m;
}
Json toJson(const TracerSettings& s) {
    Json j = Json::object();
    j["dry_depth"] = s.dryDepth;
    j["dispersion"] = toJson(s.dispersion);
    j["courant"] = s.limits.courant;
    j["diffusion_number"] = s.limits.diffusionNumber;
    j["max_substeps"] = s.limits.maxSubsteps;
    j["decay_rate"] = s.decayRate;
    j["decay_while_stranded"] = s.decayWhileStranded;
    j["max_life"] = s.maxLife;
    j["max_step"] = s.maxStep;
    j["output_stride"] = s.outputStride;
    j["seed"] = std::to_string(s.seed);
    return j;
}
TracerSettings settingsFromJson(const Json& j) {
    TracerSettings s;
    s.dryDepth = j.number("dry_depth", s.dryDepth);
    if (const Json* d = j.find("dispersion"))
        s.dispersion = dispersionFromJson(*d);
    s.limits.courant = j.number("courant", s.limits.courant);
    s.limits.diffusionNumber = j.number("diffusion_number", s.limits.diffusionNumber);
    s.limits.maxSubsteps = j.integer("max_substeps", s.limits.maxSubsteps);
    s.decayRate = j.number("decay_rate", s.decayRate);
    s.decayWhileStranded = j.boolean("decay_while_stranded", s.decayWhileStranded);
    s.maxLife = j.number("max_life", s.maxLife);
    s.maxStep = j.number("max_step", s.maxStep);
    s.outputStride = j.integer("output_stride", s.outputStride);
    const Json& seed = j.value("seed");
    if (seed.type() == Json::Type::String)
        s.seed = std::strtoull(seed.toString().c_str(), nullptr, 10);
    else if (seed.type() == Json::Type::Number)
        s.seed = uint64_t(std::max(0., seed.toNumber()));
    return s;
}
Json toJson(const ReleaseSchedule& r) {
    Json j = Json::object();
    j["mode"] = r.mode == ReleaseMode::Pulse ? "pulse" : "constant";
    j["start"] = r.start;
    j["duration"] = r.duration;
    j["mass"] = r.mass;
    j["rate"] = r.rate;
    j["particle_count"] = r.particleCount;
    return j;
}
ReleaseSchedule scheduleFromJson(const Json& j) {
    ReleaseSchedule r;
    r.mode = j.string("mode", "") == "constant" ? ReleaseMode::Constant : ReleaseMode::Pulse;
    r.start = j.number("start", r.start);
    r.duration = j.number("duration", r.duration);
    r.mass = j.number("mass", r.mass);
    r.rate = j.number("rate", r.rate);
    r.particleCount = j.integer("particle_count", r.particleCount);
    return r;
}
Json toJson(const ReleaseSource& s) {
    static const char* const names[] = {"point", "segment", "triangle", "cell", "polygon"};
    Json points = Json::array();
    if (s.kind == ReleaseSource::Kind::Polygon) {
        for (const auto& p : s.ring)
            points.push(pointJson(p));
    } else if (s.kind != ReleaseSource::Kind::Cell) {
        for (int k = 0; k < ReleaseSource::pointCount(s.kind); ++k)
            points.push(pointJson(s.points[size_t(k)]));
    }
    Json j = Json::object();
    j["kind"] = names[int(s.kind)];
    j["points"] = points;
    j["source_id"] = s.sourceId;
    j["weight"] = s.weight;
    if (s.kind == ReleaseSource::Kind::Cell)
        j["cell"] = s.cell;
    return j;
}
ReleaseSource sourceFromJson(const Json& j) {
    ReleaseSource s;
    const std::string kind = j.string("kind", "");
    s.kind = kind == "segment"    ? ReleaseSource::Kind::Segment
             : kind == "triangle" ? ReleaseSource::Kind::Triangle
             : kind == "cell"     ? ReleaseSource::Kind::Cell
             : kind == "polygon"  ? ReleaseSource::Kind::Polygon
                                  : ReleaseSource::Kind::Point;
    const Json& points = j.value("points");
    if (s.kind == ReleaseSource::Kind::Polygon) {
        for (const auto& p : points.items())
            s.ring.push_back(pointFromJson(p));
    } else {
        for (size_t k = 0; k < 3 && k < points.size(); ++k)
            s.points[k] = pointFromJson(points.at(k));
    }
    s.cell = j.integer("cell", s.cell);
    s.sourceId = j.integer("source_id", s.sourceId);
    s.weight = j.number("weight", s.weight);
    return s;
}
Json toJson(const ArrivalTarget& t) {
    Json cells = Json::array();
    for (int c : t.cells)
        cells.push(c);
    Json j = Json::object();
    j["name"] = t.name;
    j["cells"] = cells;
    return j;
}
ArrivalTarget targetFromJson(const Json& j) {
    ArrivalTarget t;
    t.name = j.string("name", "");
    for (const auto& c : j.value("cells").items())
        t.cells.push_back(c.toInt());
    return t;
}

} // namespace openswmm::ptrack

// ---------------------------------------------------------------------------
// HDF5 writer and reader

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
#include "../io/Hdf5Mutex.hpp"
#include <hdf5.h>
#include <mutex>

namespace openswmm::ptrack {
namespace {
using Lock = std::lock_guard<std::recursive_mutex>;

constexpr hsize_t kParticleChunk = 16384;
constexpr hsize_t kFrameChunk = 64;
const char* const kParticleFields[] = {"id", "source", "state", "cell",  "x",
                                       "y",  "age",    "mass",  "speed", "depth"};
constexpr int kParticleFieldCount = 10;
const char* const kRangeFields[] = {"age", "mass", "speed", "depth", "concentration"};

hid_t fieldType(int field) {
    switch (field) {
    case 0:
        return H5T_NATIVE_UINT32;
    case 1:
        return H5T_NATIVE_UINT16;
    case 2:
        return H5T_NATIVE_UINT8;
    case 3:
        return H5T_NATIVE_INT32;
    case 4:
    case 5:
        return H5T_NATIVE_DOUBLE;
    default:
        return H5T_NATIVE_FLOAT;
    }
}

bool fail(std::string* error, const std::string& why) {
    if (error)
        *error = why;
    return false;
}

/** @brief Create a chunked, shuffled, deflated dataset extendable along its first axis. */
hid_t createExtendable(hid_t file, const char* name, hid_t type, hsize_t cols, hsize_t chunkRows) {
    const int rank = cols ? 2 : 1;
    hsize_t dims[2] = {0, cols}, maxdims[2] = {H5S_UNLIMITED, cols}, chunk[2] = {chunkRows, cols};
    hid_t space = H5Screate_simple(rank, dims, maxdims);
    hid_t plist = H5Pcreate(H5P_DATASET_CREATE);
    H5Pset_chunk(plist, rank, chunk);
    H5Pset_shuffle(plist);
    H5Pset_deflate(plist, 4);
    hid_t ds = H5Dcreate2(file, name, type, space, H5P_DEFAULT, plist, H5P_DEFAULT);
    H5Pclose(plist);
    H5Sclose(space);
    return ds;
}

/** @brief Append @p rows rows (each the dataset's full second extent) at the end. */
bool appendRows(hid_t ds, hid_t memType, hsize_t rows, const void* data) {
    if (!rows)
        return true;
    hid_t space = H5Dget_space(ds);
    const int rank = H5Sget_simple_extent_ndims(space);
    hsize_t dims[2] = {0, 0};
    H5Sget_simple_extent_dims(space, dims, nullptr);
    H5Sclose(space);
    hsize_t start[2] = {dims[0], 0}, count[2] = {rows, rank == 2 ? dims[1] : 1};
    dims[0] += rows;
    if (H5Dset_extent(ds, dims) < 0)
        return false;
    hid_t fileSpace = H5Dget_space(ds);
    H5Sselect_hyperslab(fileSpace, H5S_SELECT_SET, start, nullptr, count, nullptr);
    hid_t mem = H5Screate_simple(rank, count, nullptr);
    const herr_t status = H5Dwrite(ds, memType, mem, fileSpace, H5P_DEFAULT, data);
    H5Sclose(mem);
    H5Sclose(fileSpace);
    return status >= 0;
}

/** @brief Write a whole fixed dataset. */
bool writeDataset(hid_t loc, const char* name, hid_t type, const std::vector<hsize_t>& dims,
                  const void* data) {
    hid_t space = H5Screate_simple(int(dims.size()), dims.data(), nullptr);
    hid_t ds = H5Dcreate2(loc, name, type, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    herr_t status = ds < 0 ? -1 : 0;
    const hsize_t total =
        std::accumulate(dims.begin(), dims.end(), hsize_t(1), std::multiplies<>());
    if (status >= 0 && total > 0)
        status = H5Dwrite(ds, type, H5S_ALL, H5S_ALL, H5P_DEFAULT, data);
    if (ds >= 0)
        H5Dclose(ds);
    H5Sclose(space);
    return status >= 0;
}

bool writeStringAttr(hid_t obj, const char* name, const std::string& value) {
    hid_t type = H5Tcopy(H5T_C_S1);
    H5Tset_size(type, value.size() + 1);
    H5Tset_strpad(type, H5T_STR_NULLTERM);
    H5Tset_cset(type, H5T_CSET_UTF8);
    hid_t space = H5Screate(H5S_SCALAR);
    hid_t attr = H5Acreate2(obj, name, type, space, H5P_DEFAULT, H5P_DEFAULT);
    const herr_t status = attr < 0 ? -1 : H5Awrite(attr, type, value.c_str());
    if (attr >= 0)
        H5Aclose(attr);
    H5Sclose(space);
    H5Tclose(type);
    return status >= 0;
}
bool writeDoubleAttr(hid_t obj, const char* name, const std::vector<double>& values) {
    const hsize_t n = values.size();
    hid_t space = n == 1 ? H5Screate(H5S_SCALAR) : H5Screate_simple(1, &n, nullptr);
    hid_t attr = H5Acreate2(obj, name, H5T_NATIVE_DOUBLE, space, H5P_DEFAULT, H5P_DEFAULT);
    const herr_t status = attr < 0 ? -1 : H5Awrite(attr, H5T_NATIVE_DOUBLE, values.data());
    if (attr >= 0)
        H5Aclose(attr);
    H5Sclose(space);
    return status >= 0;
}
bool writeInt64Attr(hid_t obj, const char* name, int64_t value) {
    hid_t space = H5Screate(H5S_SCALAR);
    hid_t attr = H5Acreate2(obj, name, H5T_NATIVE_INT64, space, H5P_DEFAULT, H5P_DEFAULT);
    const herr_t status = attr < 0 ? -1 : H5Awrite(attr, H5T_NATIVE_INT64, &value);
    if (attr >= 0)
        H5Aclose(attr);
    H5Sclose(space);
    return status >= 0;
}

std::string readStringAttr(hid_t obj, const char* name) {
    if (H5Aexists(obj, name) <= 0)
        return {};
    hid_t attr = H5Aopen(obj, name, H5P_DEFAULT);
    hid_t type = H5Aget_type(attr);
    std::string out;
    if (H5Tget_class(type) == H5T_STRING) {
        if (H5Tis_variable_str(type) > 0) {
            char* text = nullptr;
            hid_t mem = H5Tcopy(H5T_C_S1);
            H5Tset_size(mem, H5T_VARIABLE);
            if (H5Aread(attr, mem, &text) >= 0 && text) {
                out = text;
                H5free_memory(text);
            }
            H5Tclose(mem);
        } else {
            std::vector<char> text(H5Tget_size(type) + 1, '\0');
            if (H5Aread(attr, type, text.data()) >= 0)
                out = text.data();
        }
    }
    H5Tclose(type);
    H5Aclose(attr);
    return out;
}
std::vector<double> readDoubleAttr(hid_t obj, const char* name) {
    if (H5Aexists(obj, name) <= 0)
        return {};
    hid_t attr = H5Aopen(obj, name, H5P_DEFAULT);
    hid_t space = H5Aget_space(attr);
    const hssize_t n = H5Sget_simple_extent_npoints(space);
    std::vector<double> out(size_t(std::max<hssize_t>(n, 0)));
    if (n > 0 && H5Aread(attr, H5T_NATIVE_DOUBLE, out.data()) < 0)
        out.clear();
    H5Sclose(space);
    H5Aclose(attr);
    return out;
}
int64_t readInt64Attr(hid_t obj, const char* name, int64_t fallback) {
    if (H5Aexists(obj, name) <= 0)
        return fallback;
    hid_t attr = H5Aopen(obj, name, H5P_DEFAULT);
    int64_t value = fallback;
    if (H5Aread(attr, H5T_NATIVE_INT64, &value) < 0)
        value = fallback;
    H5Aclose(attr);
    return value;
}

/** @brief Dataset extents, or empty when absent. */
std::vector<hsize_t> datasetDims(hid_t file, const char* name) {
    if (H5Lexists(file, name, H5P_DEFAULT) <= 0)
        return {};
    hid_t ds = H5Dopen2(file, name, H5P_DEFAULT);
    if (ds < 0)
        return {};
    hid_t space = H5Dget_space(ds);
    std::vector<hsize_t> dims(size_t(std::max(H5Sget_simple_extent_ndims(space), 0)));
    H5Sget_simple_extent_dims(space, dims.data(), nullptr);
    H5Sclose(space);
    H5Dclose(ds);
    return dims;
}

/** @brief Whether every link of a nested path exists (H5Lexists needs the parents first). */
bool linkExists(hid_t file, const std::string& path) {
    size_t from = 0;
    while (from < path.size()) {
        const size_t slash = path.find('/', from);
        const std::string prefix = path.substr(0, slash); // to the end when there is no slash
        if (H5Lexists(file, prefix.c_str(), H5P_DEFAULT) <= 0)
            return false;
        if (slash == std::string::npos)
            return true;
        from = slash + 1;
    }
    return true;
}

std::vector<hsize_t> nestedDims(hid_t file, const char* name) {
    return linkExists(file, name) ? datasetDims(file, name) : std::vector<hsize_t>{};
}

/** @brief Read rows [start, start + count) of a 1-D or 2-D dataset into @p data. */
bool readRows(hid_t file, const char* name, hid_t memType, hsize_t start, hsize_t count,
              void* data) {
    if (!count)
        return true;
    hid_t ds = H5Dopen2(file, name, H5P_DEFAULT);
    if (ds < 0)
        return false;
    hid_t fileSpace = H5Dget_space(ds);
    const int rank = H5Sget_simple_extent_ndims(fileSpace);
    hsize_t dims[2] = {0, 0};
    H5Sget_simple_extent_dims(fileSpace, dims, nullptr);
    bool ok = rank >= 1 && rank <= 2 && start + count <= dims[0];
    if (ok) {
        hsize_t offset[2] = {start, 0}, extent[2] = {count, rank == 2 ? dims[1] : 1};
        H5Sselect_hyperslab(fileSpace, H5S_SELECT_SET, offset, nullptr, extent, nullptr);
        hid_t mem = H5Screate_simple(rank, extent, nullptr);
        ok = H5Dread(ds, memType, mem, fileSpace, H5P_DEFAULT, data) >= 0;
        H5Sclose(mem);
    }
    H5Sclose(fileSpace);
    H5Dclose(ds);
    return ok;
}

template <typename T>
bool readAll(hid_t file, const char* name, hid_t memType, std::vector<T>& out) {
    const auto dims = nestedDims(file, name);
    if (dims.empty())
        return false;
    hsize_t total = 1;
    for (hsize_t d : dims)
        total *= d;
    out.resize(size_t(total));
    return readRows(file, name, memType, 0, dims[0], out.data());
}

std::vector<std::string> split(const std::string& text, char sep) {
    std::vector<std::string> out;
    size_t from = 0;
    while (from <= text.size()) {
        const size_t to = text.find(sep, from);
        const std::string part = text.substr(from, to == std::string::npos ? to : to - from);
        if (!part.empty())
            out.push_back(part);
        if (to == std::string::npos)
            break;
        from = to + 1;
    }
    return out;
}
} // namespace

// ---------------------------------------------------------------------------

struct ParticleTraceWriter::Private {
    std::string path;
    hid_t file = -1;
    hid_t fields[kParticleFieldCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    hid_t time = -1, resultFrame = -1, frameOffset = -1, concentration = -1, balance = -1;
    int64_t rows = 0;
    bool finished = false;
    std::map<std::string, std::pair<float, float>> ranges;

    void closeHandles() {
        for (hid_t& f : fields)
            if (f >= 0) {
                H5Dclose(f);
                f = -1;
            }
        for (hid_t* h : {&time, &resultFrame, &frameOffset, &concentration, &balance})
            if (*h >= 0) {
                H5Dclose(*h);
                *h = -1;
            }
        if (file >= 0) {
            H5Fclose(file);
            file = -1;
        }
    }
};

ParticleTraceWriter::ParticleTraceWriter() : d(std::make_unique<Private>()) {}

ParticleTraceWriter::~ParticleTraceWriter() {
    if (!d->finished)
        abandon();
}

const std::string& ParticleTraceWriter::path() const {
    return d->path;
}

bool ParticleTraceWriter::create(const std::string& path, const TraceFileHeader& header,
                                 std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    d->path = path;
    H5E_BEGIN_TRY {
        d->file = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY;
    if (d->file < 0)
        return fail(error, "Could not create " + path);
    bool ok = writeInt64Attr(d->file, "format_version", header.formatVersion) &&
              writeStringAttr(d->file, "settings_json", header.settings.dump()) &&
              writeStringAttr(d->file, "schedule_json", header.schedule.dump()) &&
              writeStringAttr(d->file, "sources_json", header.sources.dump()) &&
              writeStringAttr(d->file, "targets_json", header.targets.dump()) &&
              writeStringAttr(d->file, "results_path", header.resultsPath) &&
              writeInt64Attr(d->file, "results_size", header.resultsSize) &&
              writeInt64Attr(d->file, "results_modified", header.resultsModified) &&
              writeInt64Attr(d->file, "results_frames", header.resultsFrames) &&
              writeInt64Attr(d->file, "cell_count", header.cellCount) &&
              writeStringAttr(d->file, "crs", header.crs) &&
              writeDoubleAttr(d->file, "metres_per_model_unit", {header.metresPerModelUnit}) &&
              writeDoubleAttr(d->file, "time_origin_days", {header.timeOriginDays});
    if (ok && header.hasExtent)
        ok = writeDoubleAttr(
            d->file, "extent",
            {header.extent[0], header.extent[1], header.extent[2], header.extent[3]});
    if (ok) {
        hid_t group = H5Gcreate2(d->file, "particles", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        ok = group >= 0;
        for (int f = 0; ok && f < kParticleFieldCount; ++f)
            ok = (d->fields[f] = createExtendable(group, kParticleFields[f], fieldType(f), 0,
                                                  kParticleChunk)) >= 0;
        if (group >= 0)
            H5Gclose(group);
    }
    if (ok) {
        d->time = createExtendable(d->file, "time", H5T_NATIVE_DOUBLE, 0, kFrameChunk);
        d->resultFrame =
            createExtendable(d->file, "result_frame", H5T_NATIVE_INT32, 0, kFrameChunk);
        d->frameOffset =
            createExtendable(d->file, "frame_offset", H5T_NATIVE_INT64, 0, kFrameChunk);
        d->concentration = createExtendable(d->file, "concentration", H5T_NATIVE_FLOAT,
                                            hsize_t(std::max(header.cellCount, 1)), 1);
        d->balance =
            createExtendable(d->file, "balance", H5T_NATIVE_DOUBLE, BalanceTermCount, kFrameChunk);
        ok = d->time >= 0 && d->resultFrame >= 0 && d->frameOffset >= 0 && d->concentration >= 0 &&
             d->balance >= 0 && writeStringAttr(d->time, "units", "days since 1899-12-30 00:00:00");
        std::string terms;
        for (const char* name : kBalanceTermNames) {
            if (!terms.empty())
                terms += ',';
            terms += name;
        }
        ok = ok && writeStringAttr(d->balance, "terms", terms);
        const int64_t zero = 0;
        ok = ok && appendRows(d->frameOffset, H5T_NATIVE_INT64, 1, &zero);
    }
    for (const char* name : kRangeFields)
        d->ranges[name] = {std::numeric_limits<float>::infinity(),
                           -std::numeric_limits<float>::infinity()};
    if (!ok) {
        abandon();
        return fail(error, "Could not lay out " + path);
    }
    return true;
}

bool ParticleTraceWriter::appendFrame(const TracerOutputFrame& frame, const TracerMesh& mesh,
                                      double timeDays, std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    if (d->file < 0)
        return fail(error, "The trace file is not open");
    ParticleFrameData rows;
    for (const auto& p : *frame.particles) {
        if (p.state != ParticleState::Active && p.state != ParticleState::Stranded)
            continue;
        rows.id.push_back(p.id);
        rows.source.push_back(p.source);
        rows.state.push_back(uint8_t(p.state));
        rows.cell.push_back(mesh.triangleCell[size_t(p.triangle)]);
        rows.x.push_back(p.position.x);
        rows.y.push_back(p.position.y);
        rows.age.push_back(float(p.age));
        rows.mass.push_back(float(p.mass));
        rows.speed.push_back(p.speed);
        rows.depth.push_back(p.depth);
    }
    const auto widen = [&](const char* name, const std::vector<float>& values) {
        auto& range = d->ranges[name];
        for (float v : values)
            if (std::isfinite(v)) {
                range.first = std::min(range.first, v);
                range.second = std::max(range.second, v);
            }
    };
    widen("age", rows.age);
    widen("mass", rows.mass);
    widen("speed", rows.speed);
    widen("depth", rows.depth);
    const hsize_t n = hsize_t(rows.size());
    const void* data[kParticleFieldCount] = {
        rows.id.data(),    rows.source.data(), rows.state.data(), rows.cell.data(),
        rows.x.data(),     rows.y.data(),      rows.age.data(),   rows.mass.data(),
        rows.speed.data(), rows.depth.data()};
    bool ok = true;
    for (int f = 0; ok && f < kParticleFieldCount; ++f)
        ok = appendRows(d->fields[f], fieldType(f), n, data[f]);
    d->rows += int64_t(n);
    const int resultFrame = frame.resultFrame;
    std::vector<float> concentration = frame.concentration;
    if (concentration.empty())
        concentration.assign(size_t(std::max(mesh.cellCount, 1)), 0.f);
    widen("concentration", concentration);
    ok = ok && appendRows(d->time, H5T_NATIVE_DOUBLE, 1, &timeDays) &&
         appendRows(d->resultFrame, H5T_NATIVE_INT32, 1, &resultFrame) &&
         appendRows(d->frameOffset, H5T_NATIVE_INT64, 1, &d->rows) &&
         appendRows(d->concentration, H5T_NATIVE_FLOAT, 1, concentration.data()) &&
         appendRows(d->balance, H5T_NATIVE_DOUBLE, 1, frame.balance.data());
    if (!ok)
        return fail(error, "Could not write frame " + std::to_string(frame.resultFrame) + " to " +
                               d->path);
    return true;
}

bool ParticleTraceWriter::finish(const TracerRunResult& result,
                                 const std::vector<ArrivalTarget>& targets, std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    if (d->file < 0)
        return fail(error, "The trace file is not open");
    bool ok = true;
    hid_t exits = H5Gcreate2(d->file, "exits", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    hid_t boundary =
        exits < 0 ? -1 : H5Gcreate2(exits, "boundary", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    hid_t coupling =
        exits < 0 ? -1 : H5Gcreate2(exits, "coupling", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    ok = exits >= 0 && boundary >= 0 && coupling >= 0;
    if (ok) {
        std::vector<int> triangle, edge;
        std::vector<double> mass;
        for (const auto& [key, m] : result.boundaryExits) {
            triangle.push_back(key.first);
            edge.push_back(key.second);
            mass.push_back(m);
        }
        const hsize_t n = triangle.size();
        ok = writeDataset(boundary, "triangle", H5T_NATIVE_INT32, {n}, triangle.data()) &&
             writeDataset(boundary, "edge", H5T_NATIVE_INT32, {n}, edge.data()) &&
             writeDataset(boundary, "mass", H5T_NATIVE_DOUBLE, {n}, mass.data());
    }
    if (ok) {
        std::vector<int> cell;
        std::vector<double> mass;
        for (const auto& [c, m] : result.couplingExits) {
            cell.push_back(c);
            mass.push_back(m);
        }
        const hsize_t n = cell.size();
        ok = writeDataset(coupling, "cell", H5T_NATIVE_INT32, {n}, cell.data()) &&
             writeDataset(coupling, "mass", H5T_NATIVE_DOUBLE, {n}, mass.data());
    }
    if (coupling >= 0)
        H5Gclose(coupling);
    if (boundary >= 0)
        H5Gclose(boundary);
    if (exits >= 0)
        H5Gclose(exits);
    {
        Json released = Json::array();
        for (const auto& [source, totals] : result.released) {
            Json entry = Json::object();
            entry["source_id"] = source;
            entry["particles"] = totals.first;
            entry["mass"] = totals.second;
            released.push(entry);
        }
        ok = ok && writeStringAttr(d->file, "released_json", released.dump());
    }
    const auto writeTable = [&](const char* name, const std::vector<std::vector<float>>& rows) {
        std::vector<float> flat;
        for (const auto& row : rows)
            flat.insert(flat.end(), row.begin(), row.end());
        return writeDataset(d->file, name, H5T_NATIVE_FLOAT,
                            {hsize_t(rows.size()), hsize_t(rows.front().size())}, flat.data());
    };
    if (ok && !targets.empty() && !result.firstArrival.empty())
        ok = writeTable("arrivals", result.firstArrival) &&
             (result.arrivalMass.size() != result.firstArrival.size() ||
              writeTable("arrival_mass", result.arrivalMass));
    for (const char* name : kRangeFields) {
        auto range = d->ranges[name];
        if (!(range.first <= range.second))
            range = {0.f, 0.f};
        ok = ok && writeDoubleAttr(d->file, (std::string("range_") + name).c_str(),
                                   {double(range.first), double(range.second)});
    }
    ok = ok && writeInt64Attr(d->file, "unplaced", result.unplaced) &&
         writeInt64Attr(d->file, "held_warnings", result.heldWarnings);
    if (!ok) {
        abandon();
        return fail(error, "Could not finish " + d->path);
    }
    d->closeHandles();
    d->finished = true;
    return true;
}

void ParticleTraceWriter::abandon() {
    const Lock lock(io::resultHdf5Mutex());
    d->closeHandles();
    if (!d->path.empty())
        std::remove(d->path.c_str());
    d->finished = true;
}

// ---------------------------------------------------------------------------

struct ParticleTraceReader::Private {
    std::string path;
    hid_t file = -1;
    TraceFileHeader header;
    std::vector<double> times;
    std::vector<int> resultFrames;
    std::vector<int64_t> offsets;
    std::map<std::string, std::pair<float, float>> ranges;
};

ParticleTraceReader::ParticleTraceReader() : d(std::make_unique<Private>()) {}
ParticleTraceReader::~ParticleTraceReader() {
    close();
}

bool ParticleTraceReader::open(const std::string& path, std::string* error) {
    const Lock lock(io::resultHdf5Mutex());
    close();
    d->path = path;
    H5E_BEGIN_TRY {
        d->file = H5Fopen(path.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    }
    H5E_END_TRY;
    if (d->file < 0)
        return fail(error, "Could not open " + path);
    auto& h = d->header;
    h.formatVersion = int(readInt64Attr(d->file, "format_version", 0));
    if (h.formatVersion != 1) {
        close();
        return fail(error, path + " is not a particle trace file");
    }
    const auto object = [&](const char* name) {
        Json j = Json::parse(readStringAttr(d->file, name));
        return j.isObject() ? j : Json::object();
    };
    const auto array = [&](const char* name) {
        Json j = Json::parse(readStringAttr(d->file, name));
        return j.isArray() ? j : Json::array();
    };
    h.settings = object("settings_json");
    h.schedule = object("schedule_json");
    h.sources = array("sources_json");
    h.targets = array("targets_json");
    h.released = array("released_json");
    h.resultsPath = readStringAttr(d->file, "results_path");
    h.resultsSize = readInt64Attr(d->file, "results_size", -1);
    h.resultsModified = readInt64Attr(d->file, "results_modified", 0);
    h.resultsFrames = int(readInt64Attr(d->file, "results_frames", 0));
    h.cellCount = int(readInt64Attr(d->file, "cell_count", 0));
    h.unplaced = int(readInt64Attr(d->file, "unplaced", -1));
    h.heldWarnings = int(readInt64Attr(d->file, "held_warnings", -1));
    h.crs = readStringAttr(d->file, "crs");
    const auto scale = readDoubleAttr(d->file, "metres_per_model_unit");
    h.metresPerModelUnit = scale.empty() ? 1. : scale.front();
    const auto origin = readDoubleAttr(d->file, "time_origin_days");
    h.timeOriginDays = origin.empty() ? 0. : origin.front();
    const auto extent = readDoubleAttr(d->file, "extent");
    if (extent.size() == 4) {
        h.hasExtent = true;
        h.extent = {extent[0], extent[1], extent[2], extent[3]};
    }
    for (const char* name : kRangeFields) {
        const auto range = readDoubleAttr(d->file, (std::string("range_") + name).c_str());
        if (range.size() == 2)
            d->ranges[name] = {float(range[0]), float(range[1])};
    }
    if (!readAll(d->file, "time", H5T_NATIVE_DOUBLE, d->times) ||
        !readAll(d->file, "result_frame", H5T_NATIVE_INT32, d->resultFrames) ||
        !readAll(d->file, "frame_offset", H5T_NATIVE_INT64, d->offsets) ||
        d->offsets.size() != d->times.size() + 1 || d->resultFrames.size() != d->times.size()) {
        close();
        return fail(error, path + " has an inconsistent frame index");
    }
    return true;
}

void ParticleTraceReader::close() {
    const Lock lock(io::resultHdf5Mutex());
    if (d->file >= 0)
        H5Fclose(d->file);
    d->file = -1;
    d->times.clear();
    d->resultFrames.clear();
    d->offsets.clear();
    d->ranges.clear();
    d->header = {};
}

bool ParticleTraceReader::isOpen() const {
    return d->file >= 0;
}
const std::string& ParticleTraceReader::path() const {
    return d->path;
}
const TraceFileHeader& ParticleTraceReader::header() const {
    return d->header;
}
int ParticleTraceReader::frameCount() const {
    return int(d->times.size());
}
const std::vector<double>& ParticleTraceReader::timesDays() const {
    return d->times;
}
const std::vector<int>& ParticleTraceReader::resultFrames() const {
    return d->resultFrames;
}
int ParticleTraceReader::frameSize(int index) const {
    if (index < 0 || index >= frameCount())
        return 0;
    return int(d->offsets[size_t(index) + 1] - d->offsets[size_t(index)]);
}
const std::map<std::string, std::pair<float, float>>& ParticleTraceReader::ranges() const {
    return d->ranges;
}

bool ParticleTraceReader::readFrame(int index, ParticleFrameData& out, std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    out = {};
    if (d->file < 0 || index < 0 || index >= frameCount())
        return fail(error, "Frame " + std::to_string(index) + " is not in the trace file");
    out.timeDays = d->times[size_t(index)];
    out.resultFrame = d->resultFrames[size_t(index)];
    const hsize_t start = hsize_t(d->offsets[size_t(index)]),
                  count = hsize_t(d->offsets[size_t(index) + 1] - d->offsets[size_t(index)]);
    out.id.resize(count);
    out.source.resize(count);
    out.state.resize(count);
    out.cell.resize(count);
    out.x.resize(count);
    out.y.resize(count);
    out.age.resize(count);
    out.mass.resize(count);
    out.speed.resize(count);
    out.depth.resize(count);
    void* data[kParticleFieldCount] = {
        out.id.data(), out.source.data(), out.state.data(), out.cell.data(),  out.x.data(),
        out.y.data(),  out.age.data(),    out.mass.data(),  out.speed.data(), out.depth.data()};
    for (int f = 0; f < kParticleFieldCount; ++f)
        if (!readRows(d->file, (std::string("particles/") + kParticleFields[f]).c_str(),
                      fieldType(f), start, count, data[f]))
            return fail(error, std::string("Could not read ") + kParticleFields[f] + " of frame " +
                                   std::to_string(index));
    return true;
}

bool ParticleTraceReader::readConcentration(int index, std::vector<float>& out,
                                            std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    out.clear();
    if (d->file < 0 || index < 0 || index >= frameCount())
        return fail(error, "Frame " + std::to_string(index) + " is not in the trace file");
    const auto dims = datasetDims(d->file, "concentration");
    if (dims.size() != 2)
        return fail(error, "No concentration in the trace file");
    out.resize(size_t(dims[1]));
    if (!readRows(d->file, "concentration", H5T_NATIVE_FLOAT, hsize_t(index), 1, out.data()))
        return fail(error, "Could not read concentration of frame " + std::to_string(index));
    return true;
}

bool ParticleTraceReader::readBalance(std::vector<double>& rows, std::vector<std::string>& terms,
                                      std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    rows.clear();
    terms.clear();
    if (d->file < 0 || !readAll(d->file, "balance", H5T_NATIVE_DOUBLE, rows))
        return fail(error, "No balance in the trace file");
    hid_t ds = H5Dopen2(d->file, "balance", H5P_DEFAULT);
    terms = split(readStringAttr(ds, "terms"), ',');
    H5Dclose(ds);
    return !terms.empty();
}

bool ParticleTraceReader::readBoundaryExits(std::vector<int>& triangle, std::vector<int>& edge,
                                            std::vector<double>& mass, std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    triangle.clear();
    edge.clear();
    mass.clear();
    const auto dims =
        d->file < 0 ? std::vector<hsize_t>{} : nestedDims(d->file, "exits/boundary/mass");
    if (dims.empty())
        return fail(error, "No boundary exits in the trace file");
    if (dims.front() == 0)
        return true;
    return readAll(d->file, "exits/boundary/triangle", H5T_NATIVE_INT32, triangle) &&
           readAll(d->file, "exits/boundary/edge", H5T_NATIVE_INT32, edge) &&
           readAll(d->file, "exits/boundary/mass", H5T_NATIVE_DOUBLE, mass);
}

bool ParticleTraceReader::readCouplingExits(std::vector<int>& cell, std::vector<double>& mass,
                                            std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    cell.clear();
    mass.clear();
    const auto dims =
        d->file < 0 ? std::vector<hsize_t>{} : nestedDims(d->file, "exits/coupling/mass");
    if (dims.empty())
        return fail(error, "No coupling exits in the trace file");
    if (dims.front() == 0)
        return true;
    return readAll(d->file, "exits/coupling/cell", H5T_NATIVE_INT32, cell) &&
           readAll(d->file, "exits/coupling/mass", H5T_NATIVE_DOUBLE, mass);
}

std::vector<std::string> ParticleTraceReader::targetNames() const {
    std::vector<std::string> names;
    for (const auto& t : d->header.targets.items())
        names.push_back(t.string("name", ""));
    return names;
}

bool ParticleTraceReader::readArrivals(int target, std::vector<float>& firstArrival,
                                       std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    firstArrival.clear();
    const auto dims = d->file < 0 ? std::vector<hsize_t>{} : datasetDims(d->file, "arrivals");
    if (dims.size() != 2 || target < 0 || hsize_t(target) >= dims[0])
        return fail(error,
                    "Target " + std::to_string(target) + " has no arrivals in the trace file");
    firstArrival.resize(size_t(dims[1]));
    return readRows(d->file, "arrivals", H5T_NATIVE_FLOAT, hsize_t(target), 1, firstArrival.data());
}

bool ParticleTraceReader::readArrivalMass(int target, std::vector<float>& mass,
                                          std::string* error) const {
    const Lock lock(io::resultHdf5Mutex());
    mass.clear();
    const auto dims = d->file < 0 ? std::vector<hsize_t>{} : datasetDims(d->file, "arrival_mass");
    if (dims.size() != 2 || target < 0 || hsize_t(target) >= dims[0])
        return fail(error,
                    "Target " + std::to_string(target) + " has no arrival mass in the trace file");
    mass.resize(size_t(dims[1]));
    return readRows(d->file, "arrival_mass", H5T_NATIVE_FLOAT, hsize_t(target), 1, mass.data());
}

} // namespace openswmm::ptrack
#endif
