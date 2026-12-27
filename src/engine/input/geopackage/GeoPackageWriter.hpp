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
 * @file      GeoPackageWriter.hpp
 * @brief     Writes a SimulationContext to a GeoPackage file (model input tables).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_WRITER_HPP
#define OPENSWMM_GEOPACKAGE_WRITER_HPP

#include "GpkgUtils.hpp"

#include <string>
#include <vector>

namespace openswmm {
struct SimulationContext;
}

namespace openswmm::gpkg {

/**
 * @brief Write the full model definition from a SimulationContext into a GeoPackage.
 *
 * @details Creates the schema if needed, registers the CRS, and writes all
 *          SWMM input sections as feature/attribute tables. The simulation_id
 *          groups all written data for this model instance.
 *
 * @param db             Open SQLite database handle (schema must exist or will be created).
 * @param ctx            Simulation context containing the parsed model.
 * @param simulation_id  Unique ID for this model instance.
 * @param srs_id         SRS ID to use for geometry encoding (default: 0 = undefined).
 * @param warnings       Optional sink for what the save could not carry: input files that did
 *                       not exist, so are named rather than copied.
 */
void write_model(sqlite3* db, const SimulationContext& ctx, const std::string& simulation_id,
                 int srs_id = 0, std::vector<std::string>* warnings = nullptr);

/**
 * @brief Write the model into a scratch database, as write_model() would into a GeoPackage.
 *
 * @details The rows are those write_model() stores in @p container, so their hash says whether
 *          the container already holds the model, without a write to it.
 *
 * @param ctx            Simulation context containing the parsed model.
 * @param container      Path of the GeoPackage the model would be written to.
 * @param simulation_id  Partition of the scratch database to write.
 * @returns The scratch database; it is gone when the handle closes.
 * @throws GpkgError when the model cannot be written.
 */
DbPtr stage_model(const SimulationContext& ctx, const std::string& container,
                  const std::string& simulation_id);

/**
 * @brief Convenience: create a new GeoPackage file, write schema + model.
 *
 * @param path           Output file path (created or overwritten).
 * @param ctx            Simulation context.
 * @param simulation_id  Unique ID for this model instance.
 * @returns 0 on success, non-zero on error.
 */
int write_to_file(const std::string& path, const SimulationContext& ctx,
                  const std::string& simulation_id);

} // namespace openswmm::gpkg

#endif // OPENSWMM_GEOPACKAGE_WRITER_HPP
