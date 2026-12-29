// SPDX-License-Identifier: Apache-2.0
/**
 * @file      RunResultsFile.hpp
 * @brief     A run's time series in a file of its own, for callers that do not use HDF5.
 *
 * createRunResults() and openRunResults() are built only with OPENSWMM_WITH_HDF5
 * (io/hdf5/Hdf5RunResults.cpp).
 *
 * @ingroup   engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_RUN_RESULTS_FILE_HPP
#define OPENSWMM_ENGINE_RUN_RESULTS_FILE_HPP

#include "FileIO.hpp"
#include "RunResultsBuffer.hpp"

#include <cctype>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace openswmm {

/// Where a run's HDF5 results go: `<project>.results/<run>.h5`, relative to the folder of the
/// project file @p project (UTF-8).
inline std::string resultsPathFor(const std::string& project, const std::string& run_id) {
    std::string name;
    for (const unsigned char c : run_id) {
        constexpr const char* kHex = "0123456789ABCDEF";
        if (std::isalnum(c) || c == '-' || c == '_')
            name += static_cast<char>(c);
        else
            (((name += '%') += kHex[c >> 4]) += kHex[c & 15]);
    }
    return io::path_utf8(io::utf8_path(project).stem()) + ".results/" + name + ".h5";
}

/// The 2D results that go with a run's results file: `<run>.2d.h5` beside it.
inline std::string surfaceFileFor(const std::string& results) {
    return results.substr(0, results.size() - 3) + ".2d.h5";
}

/// One variable of an object type.
struct RunVariable {
    std::string name;
    std::string category;
    std::string units; ///< Of the values as stored.
};

/// The variables put() is given, by object type and number.
using RunVariables = std::map<std::pair<std::string, int>, RunVariable>;

/// Reads a run's results. Every call throws std::runtime_error when the file cannot be read.
class RunResultsSource {
public:
    virtual ~RunResultsSource() = default;

    /// A root attribute; empty when the file has none of that name.
    virtual std::string attribute(const std::string& name) const = 0;

    /// The objects of a type and the part of each, in the run's order.
    virtual const std::vector<std::pair<std::string, std::string>>&
    objects(const std::string& type) = 0;

    virtual std::vector<RunVariable> variables(const std::string& type) const = 0;

    /// Report dates, in days since 12/30/1899.
    virtual const std::vector<double>& times() const = 0;

    /// One object's values at every step; empty when the run does not hold the series.
    virtual std::vector<double> series(const std::string& type, const std::string& object,
                                       const std::string& sub_id, const std::string& variable) = 0;

    /// One variable of every object at a step, in objects() order; empty when not held.
    virtual std::vector<double> step(const std::string& type, const std::string& variable,
                                     int step) = 0;
};

/// Create a run's file, replacing one of that name, with @p attributes on its root.
/// @throws std::runtime_error when it cannot be written, as every later call does.
std::unique_ptr<RunResultsBuffer>
createRunResults(const std::string& path,
                 const std::vector<std::pair<std::string, std::string>>& attributes,
                 RunVariables variables, bool doubles);

/// @throws std::runtime_error for a missing or damaged file, one a run is writing, one without
/// run results, and one whose major version this engine does not know.
std::unique_ptr<RunResultsSource> openRunResults(const std::string& path);

} // namespace openswmm

#endif // OPENSWMM_ENGINE_RUN_RESULTS_FILE_HPP
