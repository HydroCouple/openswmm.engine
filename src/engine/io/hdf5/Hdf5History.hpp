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
 * @file      Hdf5History.hpp
 * @brief     The scenario history an HDF5 model carries, as the bytes of its database.
 *
 * @details `/history/store` holds the SQLite database the scenario code works on, the same tables
 *          as in a GeoPackage project. The HDF5 layer does not look inside it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_HDF5_HISTORY_HPP
#define OPENSWMM_HDF5_HISTORY_HPP

#include <cstdint>
#include <string>

namespace openswmm::h5io {

/// Format of `/history`. A reader refuses a newer major version.
inline constexpr const char* kHistoryVersion = "1.0";

/// True when the file at @p path is an HDF5 model (it has the native configuration).
bool holds_model(const std::string& path);

/**
 * @brief SHA-256 of the model at @p path as it is stored: its text, configurations and input files.
 *
 * It says whether the model was written since, without reading the model. Two texts of one model
 * differ in it.
 *
 * @throws std::runtime_error When the file cannot be read.
 */
std::string model_fingerprint(const std::string& path);

struct History {
    std::string store;      ///< The database file's bytes; empty when the model has no history.
    std::string model_hash; ///< model_fingerprint() when the store was last in step.
};

/**
 * @brief Read the history of the HDF5 model at @p path.
 * @param[in] path UTF-8 path of an existing HDF5 model.
 * @return The history; empty when the file carries none.
 * @throws std::runtime_error When the file cannot be read, or holds a newer format.
 */
History read_history(const std::string& path);

/**
 * @brief Replace the history of the HDF5 model at @p path; its model stays as it is.
 *
 * The file is written beside itself and renamed over the old one, so a stopped process leaves the
 * old file whole.
 *
 * @param[in] path UTF-8 path of an existing HDF5 model.
 * @param[in] history What to store.
 * @throws std::runtime_error When the file cannot be written; the old file is unchanged.
 */
void write_history(const std::string& path, const History& history);

/**
 * @brief Copy `/history` of the model at @p from, if it has one, into the open file @p to.
 * @param[in] from UTF-8 path; a missing file has no history.
 * @param[in] to HDF5 file identifier (hid_t).
 * @return False when there is a history and it could not be copied.
 */
bool carry_history(const std::string& from, std::int64_t to);

} // namespace openswmm::h5io

#endif // OPENSWMM_HDF5_HISTORY_HPP
