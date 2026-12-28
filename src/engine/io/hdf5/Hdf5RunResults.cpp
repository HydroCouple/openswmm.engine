// SPDX-License-Identifier: Apache-2.0
/**
 * @file      Hdf5RunResults.cpp
 * @brief     One run's time series in an HDF5 file of its own.
 *
 * @ingroup   engine_hdf5
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Hdf5RunResults.hpp"

#include "../Hdf5Mutex.hpp"
#include "../Hdf5ObjectCreation.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <stdexcept>

namespace openswmm::h5io {

namespace {

using Lock = std::lock_guard<std::recursive_mutex>;

void require(bool ok, const std::string& path, const char* what) {
    if (!ok)
        throw std::runtime_error("HDF5 results file " + path + ": cannot " + what);
}

std::string groupName(const std::string& type) {
    static const std::map<std::string, std::string> names = {
        {"NODE", "nodes"},    {"LINK", "links"}, {"SUBCATCH", "subcatchments"},
        {"SYSTEM", "system"}, {"RDII", "rdii"},  {"COVERAGE", "coverages"}};
    if (const auto it = names.find(type); it != names.end())
        return it->second;
    std::string name = type;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name;
}

/// A variable's dataset. A slash separates groups in HDF5, and a species may have one in its
/// name; `names` and `parts` are the objects' columns. The `name` attribute has the real name.
std::string datasetName(const std::string& variable) {
    std::string out;
    for (const char c : variable)
        if (c == '/')
            out += "%2F";
        else if (c == '%')
            out += "%25";
        else
            out += c;
    if (out == "names" || out == "parts" || out == "." || out.empty())
        out = "%" + out;
    return out;
}

/// An empty dataset that grows by steps: [step] when @p objects is 0, else [step, object].
Handle growing(hid_t location, const std::string& name, hid_t type, std::size_t objects) {
    const int rank = objects ? 2 : 1;
    const hsize_t dims[2] = {0, objects};
    const hsize_t most[2] = {H5S_UNLIMITED, objects};
    const hsize_t chunk[2] = {static_cast<hsize_t>(kBlockSteps),
                              std::min<hsize_t>(kBlockObjects, objects)};
    Handle space(H5Screate_simple(rank, dims, most), Handle::Kind::Space);
    Handle properties(H5Pcreate(H5P_DATASET_CREATE), Handle::Kind::Plist);
    const double none = std::numeric_limits<double>::quiet_NaN();
    if (!space || !properties || H5Pset_chunk(properties.get(), rank, chunk) < 0 ||
        H5Pset_fill_value(properties.get(), H5T_NATIVE_DOUBLE, &none) < 0)
        return {};
    return Handle(io::createHdf5Dataset(location, name.c_str(), type, space.get(), H5P_DEFAULT,
                                        properties.get(), H5P_DEFAULT),
                  Handle::Kind::Dataset);
}

template <typename Real>
bool writeRows(hid_t dataset, hid_t type, const std::vector<double>& kept, std::size_t first,
               std::size_t steps, std::size_t objects) {
    // Steps that did not have the variable hold no value.
    std::vector<Real> data(steps * objects, std::numeric_limits<Real>::quiet_NaN());
    std::transform(kept.begin(), kept.end(), data.begin(),
                   [](double v) { return static_cast<Real>(v); });
    const hsize_t start[2] = {first, 0}, count[2] = {steps, objects};
    const hsize_t size[2] = {first + steps, objects};
    if (H5Dset_extent(dataset, size) < 0)
        return false;
    Handle file(H5Dget_space(dataset), Handle::Kind::Space);
    const int rank = H5Sget_simple_extent_ndims(file.get());
    Handle memory(H5Screate_simple(rank, count, nullptr), Handle::Kind::Space);
    return file && memory &&
           H5Sselect_hyperslab(file.get(), H5S_SELECT_SET, start, nullptr, count, nullptr) >= 0 &&
           H5Dwrite(dataset, type, memory.get(), file.get(), H5P_DEFAULT, data.data()) >= 0;
}

} // namespace

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

RunResultsWriter::RunResultsWriter(
    const std::string& path, const std::vector<std::pair<std::string, std::string>>& attributes,
    RunVariables variables, bool doubles)
    : path_(path), doubles_(doubles), described_(std::move(variables)) {
    const Lock lock(io::resultHdf5Mutex());
    file_ = Handle(io::createHdf5File(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, H5P_DEFAULT),
                   Handle::Kind::File);
    require(file_.ok(), path_, "create it");
    bool ok = write_attr(file_.get(), "format", std::string(kResultsFormat)) &&
              write_attr(file_.get(), "schema_version", std::string(kResultsVersion)) &&
              write_attr(file_.get(), "status", std::string("running"));
    for (const auto& [name, value] : attributes)
        ok = ok && write_attr(file_.get(), name, value);
    time_ = growing(file_.get(), "time", H5T_IEEE_F64LE, 0);
    require(ok && time_ &&
                write_attr(time_.get(), "units", std::string("days since 1899-12-30 00:00:00")) &&
                H5Fflush(file_.get(), H5F_SCOPE_GLOBAL) >= 0,
            path_, "write its header");
}

RunResultsWriter::~RunResultsWriter() {
    const Lock lock(io::resultHdf5Mutex());
    datasets_.clear();
    type_groups_.clear();
    time_.close();
    file_.close();
}

void RunResultsWriter::objects(const std::string& type, const std::vector<std::string>& ids,
                               std::vector<std::size_t> indexes,
                               const std::vector<std::string>& sub_ids) {
    if (ids.empty())
        return;
    const Lock lock(io::resultHdf5Mutex());
    Handle group = make_group(file_.get(), groupName(type));
    require(group && write_attr(group.get(), "object_type", type) &&
                write_column(group.get(), "names", ids, "", 0) &&
                (sub_ids.empty() || write_column(group.get(), "parts", sub_ids, "", 0)),
            path_, "write its objects");
    type_groups_[type] = std::move(group);
    groups_[type].indexes = std::move(indexes);
}

bool RunResultsWriter::due() const {
    return times_.size() >= kBlockSteps;
}

void RunResultsWriter::write() {
    if (due())
        writeSteps();
}

void RunResultsWriter::finish() {
    writeSteps();
    const Lock lock(io::resultHdf5Mutex());
    datasets_.clear();
    type_groups_.clear();
    time_.close();
    require(write_attr(file_.get(), "status", std::string("completed")) &&
                H5Fflush(file_.get(), H5F_SCOPE_GLOBAL) >= 0,
            path_, "complete it");
    file_.close();
}

void RunResultsWriter::append(hid_t dataset, const std::vector<double>& kept, std::size_t objects) {
    require(doubles_ ? writeRows<double>(dataset, H5T_NATIVE_DOUBLE, kept, first_step_,
                                         times_.size(), objects)
                     : writeRows<float>(dataset, H5T_NATIVE_FLOAT, kept, first_step_, times_.size(),
                                        objects),
            path_, "write its results");
}

void RunResultsWriter::writeSteps() {
    if (times_.empty())
        return;
    const Lock lock(io::resultHdf5Mutex());
    for (const auto& [type, group] : groups_)
        for (const auto& [variable, kept] : group.variables) {
            const auto described = described_.find({type, variable});
            if (described == described_.end())
                continue;
            Handle& dataset = datasets_[{type, variable}];
            if (!dataset) {
                const RunVariable& v = described->second;
                dataset = growing(type_groups_.at(type).get(), datasetName(v.name),
                                  doubles_ ? H5T_IEEE_F64LE : H5T_IEEE_F32LE, group.indexes.size());
                require(dataset && write_attr(dataset.get(), "name", v.name) &&
                            write_attr(dataset.get(), "category", v.category) &&
                            write_attr(dataset.get(), "units", v.units),
                        path_, "add a variable");
            }
            append(dataset.get(), kept, group.indexes.size());
        }
    // The dates last: a reader takes the steps they list.
    require(
        writeRows<double>(time_.get(), H5T_NATIVE_DOUBLE, times_, first_step_, times_.size(), 1) &&
            H5Fflush(file_.get(), H5F_SCOPE_GLOBAL) >= 0,
        path_, "write its results");
    first_step_ += times_.size();
    clearSteps();
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

RunResultsReader::RunResultsReader(const std::string& path) : path_(path) {
    const Lock lock(io::resultHdf5Mutex());
    // A missing file is ordinary, so HDF5 does not print its error stack.
    H5E_BEGIN_TRY {
        file_ = open_file_readonly(path);
    }
    H5E_END_TRY
    require(file_.ok(), path_, "open it: it is missing or damaged, or a run is writing it");
    if (attribute("format") != kResultsFormat)
        throw std::runtime_error(path + " does not hold the results of a run");
    const std::string version = attribute("schema_version");
    if (!same_major(version, kResultsVersion))
        throw std::runtime_error(path + " has results format " + version + "; this engine reads " +
                                 kResultsVersion);
    require(read_column(file_.get(), "time", times_), path_, "read its dates");
}

RunResultsReader::~RunResultsReader() {
    const Lock lock(io::resultHdf5Mutex());
    file_.close();
}

std::string RunResultsReader::attribute(const std::string& name) const {
    const Lock lock(io::resultHdf5Mutex());
    std::string value;
    return read_attr(file_.get(), name, value) ? value : std::string();
}

const std::vector<std::pair<std::string, std::string>>&
RunResultsReader::objects(const std::string& type) {
    const auto known = objects_.find(type);
    if (known != objects_.end())
        return known->second;
    auto& out = objects_[type];
    const Lock lock(io::resultHdf5Mutex());
    if (!has_link(file_.get(), groupName(type)))
        return out;
    Handle group = open_group(file_.get(), groupName(type));
    std::vector<std::string> names, parts;
    require(group && read_column(group.get(), "names", names), path_, "read its objects");
    if (has_link(group.get(), "parts"))
        require(read_column(group.get(), "parts", parts) && parts.size() == names.size(), path_,
                "read its objects");
    for (std::size_t i = 0; i < names.size(); ++i)
        out.emplace_back(names[i], parts.empty() ? std::string() : parts[i]);
    return out;
}

std::vector<RunVariable> RunResultsReader::variables(const std::string& type) const {
    std::vector<RunVariable> out;
    const Lock lock(io::resultHdf5Mutex());
    if (!has_link(file_.get(), groupName(type)))
        return out;
    Handle group = open_group(file_.get(), groupName(type));
    require(group.ok(), path_, "read its variables");
    H5Literate(
        group.get(), H5_INDEX_NAME, H5_ITER_INC, nullptr,
        [](hid_t location, const char* link, const H5L_info_t*, void* to) -> herr_t {
            Handle dataset(H5Dopen2(location, link, H5P_DEFAULT), Handle::Kind::Dataset);
            RunVariable v;
            // The objects' columns have no name attribute.
            if (dataset && H5Aexists(dataset.get(), "name") > 0 &&
                read_attr(dataset.get(), "name", v.name)) {
                read_attr(dataset.get(), "category", v.category);
                read_attr(dataset.get(), "units", v.units);
                static_cast<std::vector<RunVariable>*>(to)->push_back(std::move(v));
            }
            return 0;
        },
        &out);
    return out;
}

std::vector<double> RunResultsReader::read(const std::string& type, const std::string& variable,
                                           std::size_t step, std::size_t object, std::size_t steps,
                                           std::size_t objects) {
    const Lock lock(io::resultHdf5Mutex());
    const std::string name = groupName(type) + "/" + datasetName(variable);
    if (steps == 0 || objects == 0 || !has_link(file_.get(), name))
        return {};
    Handle dataset(H5Dopen2(file_.get(), name.c_str(), H5P_DEFAULT), Handle::Kind::Dataset);
    Handle space(H5Dget_space(dataset.get()), Handle::Kind::Space);
    const hsize_t start[2] = {step, object}, count[2] = {steps, objects};
    Handle memory(H5Screate_simple(2, count, nullptr), Handle::Kind::Space);
    std::vector<double> values(steps * objects);
    require(dataset && space && memory &&
                H5Sselect_hyperslab(space.get(), H5S_SELECT_SET, start, nullptr, count, nullptr) >=
                    0 &&
                H5Dread(dataset.get(), H5T_NATIVE_DOUBLE, memory.get(), space.get(), H5P_DEFAULT,
                        values.data()) >= 0,
            path_, "read its results");
    return values;
}

std::vector<double> RunResultsReader::series(const std::string& type, const std::string& object,
                                             const std::string& sub_id,
                                             const std::string& variable) {
    const auto& all = objects(type);
    const auto it = std::find(all.begin(), all.end(), std::make_pair(object, sub_id));
    if (it == all.end())
        return {};
    return read(type, variable, 0, static_cast<std::size_t>(it - all.begin()), times_.size(), 1);
}

std::vector<double> RunResultsReader::step(const std::string& type, const std::string& variable,
                                           int step) {
    if (step < 0 || static_cast<std::size_t>(step) >= times_.size())
        return {};
    return read(type, variable, static_cast<std::size_t>(step), 0, 1, objects(type).size());
}

} // namespace openswmm::h5io

namespace openswmm {

std::unique_ptr<RunResultsBuffer>
createRunResults(const std::string& path,
                 const std::vector<std::pair<std::string, std::string>>& attributes,
                 RunVariables variables, bool doubles) {
    return std::make_unique<h5io::RunResultsWriter>(path, attributes, std::move(variables),
                                                    doubles);
}

std::unique_ptr<RunResultsSource> openRunResults(const std::string& path) {
    return std::make_unique<h5io::RunResultsReader>(path);
}

} // namespace openswmm
