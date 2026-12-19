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
 * @file      ScenarioHash.hpp
 * @brief     Canonical object hashes and the Merkle model hash of a model partition.
 * @ingroup engine_geopackage
 *
 * @details The hash is the same for the same model, whatever order its rows were written in
 *          (hash version 1, gpkg::kHashVersion):
 *          - an object's attribute hash covers its rows in every table that describes it, with
 *            columns sorted by name and simulation_id and fid left out;
 *          - values are typed: REAL as %.17g, and a NULL an older engine wrote where a default
 *            is meant counts as that default;
 *          - geometry is hashed on its WKB payload, without the GeoPackage header;
 *          - an ordered child table hashes each object's ordered rows as one value;
 *          - text tables are split at [SECTION] headers and control rules by RULE name;
 *          - an embedded file hashes its bytes;
 *          - the model hash is the Merkle root over the sorted object leaves (the openswmm.mcp
 *            ledger construction, unsalted).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_HASH_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_HASH_HPP

#include <sqlite3.h>

#include <map>
#include <string>
#include <utility>

namespace openswmm::scn {

/// One object's hashes.
struct ObjectHash {
    std::string geom; ///< SHA-256 of the WKB payloads; empty when the object has no geometry.
    std::string attr; ///< SHA-256 over the object's rows in every table that describes it.
    bool operator==(const ObjectHash&) const = default;
};

/// (kind, id) to hashes, in leaf order.
using ObjectHashes = std::map<std::pair<std::string, std::string>, ObjectHash>;

/**
 * @brief Hash every object of one partition (a read-only scan).
 * @param[in] db Open database.
 * @param[in] simulation_id Partition: `default`, a snapshot or a run.
 * @param[in] mesh_geometry Also hash the geom copies of the 2D mesh tables, which are derived
 *     from the vertex and cell rows and are left out by default.
 * @return Hashes by (kind, id).
 * @throws gpkg::GpkgError when a query fails.
 */
ObjectHashes hashPartition(sqlite3* db, const std::string& simulation_id,
                           bool mesh_geometry = false);

/**
 * @brief Merkle root over the sorted object leaves.
 * @param[in] objects Object hashes.
 * @return 64 lowercase hexadecimal characters.
 */
std::string modelHash(const ObjectHashes& objects);

/**
 * @brief The object hashes stored for a snapshot.
 * @param[in] db Open database with the provenance tables.
 * @param[in] snapshot_id Snapshot partition.
 * @return Hashes by (kind, id); empty when the snapshot is unknown.
 */
ObjectHashes storedHashes(sqlite3* db, const std::string& snapshot_id);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_HASH_HPP
