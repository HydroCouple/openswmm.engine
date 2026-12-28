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
 * @file      Hdf5Project.hpp
 * @brief     An HDF5 model as a project: its scenario history and runs.
 *
 * @details The scenario code works on a SQLite file. For `model.h5` that is the working file
 *          `model.h5-history` beside it, made from the store the .h5 carries (Hdf5History.hpp)
 *          while something has the project open, and removed after. Beside the project, paths
 *          relative to it mean the same: a run's HDF5 results are in `model.results/`.
 *
 *          The .h5 holds the model and the store. The two are kept in step both ways: a model
 *          saved into the .h5 becomes the working copy, and a history call that changes the
 *          working copy writes the model again.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_HDF5_PROJECT_HPP
#define OPENSWMM_GEOPACKAGE_HDF5_PROJECT_HPP

#include <memory>
#include <string>

namespace openswmm::gpkg {

/// What the working file's name adds to the project's.
inline constexpr const char* kWorkingSuffix = "-history";

/// The project a database file belongs to: the .h5 for a working file, else the file itself.
inline std::string projectOf(const std::string& database) {
    const std::string suffix = std::string(".h5") + kWorkingSuffix;
    return database.ends_with(suffix)
               ? database.substr(0, database.size() - std::string(kWorkingSuffix).size())
               : database;
}

/// One user of an open HDF5 project. Users in one process share the working file; it goes with
/// the last of them.
class Hdf5Project {
public:
    virtual ~Hdf5Project() = default;

    /// Path of the working file, a GeoPackage.
    virtual const std::string& workingFile() const = 0;

    /**
     * @brief Bring the .h5 up to date with the working file, if that changed.
     * @throws std::exception When the .h5 cannot be written; it is unchanged, and the next call
     *     tries again.
     */
    virtual void store() = 0;
};

/// True when @p path is an .h5 file that holds a model, not a run's results.
bool isHdf5Project(const std::string& path);

/**
 * @brief Open the HDF5 project at @p path.
 * @throws std::exception When the model or its history cannot be read, or another process has
 *     the project open.
 */
std::unique_ptr<Hdf5Project> openHdf5Project(const std::string& path);

/**
 * @brief Write the GeoPackage at @p working, the working file of @p path, as that HDF5 project.
 * @throws std::exception When it cannot be written.
 */
void writeHdf5Project(const std::string& working, const std::string& path);

} // namespace openswmm::gpkg

#endif // OPENSWMM_GEOPACKAGE_HDF5_PROJECT_HPP
