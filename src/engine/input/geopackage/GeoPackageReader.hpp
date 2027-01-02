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
 * @file      GeoPackageReader.hpp
 * @brief     Reads a GeoPackage file into a SimulationContext (model input tables).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

/**
 * @defgroup engine_geopackage GeoPackage model persistence
 * @brief Reading, writing and external-content resolution for GeoPackage-backed model input. Each operation states dataset ownership, error handling and publication behavior.
 */

#ifndef OPENSWMM_GEOPACKAGE_READER_HPP
#define OPENSWMM_GEOPACKAGE_READER_HPP

#include <cstdint>
#include <string>

struct sqlite3;

namespace openswmm {
struct SimulationContext;
enum class XsectShape : int16_t;
}

namespace openswmm::gpkg {

/**
 * @brief Translate an exact-case GeoPackage cross-section shape token ("CIRCULAR", "STREET", ...).
 * @param[in] s The stored token; no case folding or trimming.
 * @return The shape; CIRCULAR for an unknown token, DUMMY included.
 */
XsectShape parse_xsect_shape(const std::string& s);

/**
 * @brief Read a model definition from a GeoPackage into a SimulationContext.
 *
 * @details When `scratch_dir` is non-empty (Slice IO-8), the reader also
 *          walks the Part D content tables (raingage_data, climate_data,
 *          routing_interface_*, hotstart_*) and materialises one scratch
 *          file per role under `scratch_dir`. Each ctx external-file
 *          slot's `FilePathPair.absolute` is then bound to the matching
 *          scratch path so legacy `fopen` sites keep working. See
 *          `ExternalContentReader.hpp` for details.
 *
 * @param db             Open SQLite database handle.
 * @param ctx            Simulation context to populate.
 * @param simulation_id  Which model instance to load.
 * @param scratch_dir    Directory for materialised scratch files
 *                       (sibling of the source `.gpkg`). Pass empty to
 *                       skip Part D hydration.
 * @param resources_dir  Folder the model's stored input files are restored
 *                       into; empty for `<gpkg>.resources`, the working
 *                       copy's.
 * @returns 0 on success, non-zero on error.
 */
int read_model(sqlite3* db, SimulationContext& ctx, const std::string& simulation_id,
               const std::string& scratch_dir = "", const std::string& resources_dir = "");

/**
 * @brief Convenience: open a GeoPackage file and read a model.
 *
 * @param path           Path to the .gpkg file.
 * @param ctx            Simulation context to populate.
 * @param simulation_id  Which model instance to load.
 * @returns 0 on success, non-zero on error.
 */
int read_from_file(const std::string& path, SimulationContext& ctx,
                   const std::string& simulation_id);

} // namespace openswmm::gpkg

#endif // OPENSWMM_GEOPACKAGE_READER_HPP
