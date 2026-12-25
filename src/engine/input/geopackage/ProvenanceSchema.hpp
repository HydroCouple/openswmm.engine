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
 * @file      ProvenanceSchema.hpp
 * @brief     DDL for the scenario provenance tables (prefix prov_) and the schema version.
 * @ingroup engine_geopackage
 *
 * @details The provenance tables hold the revision graph of a project GeoPackage: content-
 *          addressed model snapshots, revisions and their parents, scenario and milestone
 *          names, the working copy's base, materialized compares, the intent journal, applied
 *          patches, pointer moves and content attached to revisions. They are registered as the
 *          GeoPackage extension `openswmm_provenance`. The history module is their only
 *          writer.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_PROVENANCE_SCHEMA_HPP
#define OPENSWMM_GEOPACKAGE_PROVENANCE_SCHEMA_HPP

#include <sqlite3.h>
#include <string>

namespace openswmm::gpkg {

/// The schema version this engine writes, recorded in gpkg_extensions and with each snapshot.
inline constexpr const char* kSchemaVersion = "1.3.0";

/// The version of the canonical model hash rules, recorded with each snapshot.
inline constexpr int kHashVersion = 1;

/**
 * @brief Create the provenance tables and register them (idempotent).
 *
 * @details Creates gpkg_extensions and every prov_ table when absent, adds revision_id,
 *          model_snapshot, model_hash, author, agent_session and app to an older simulations
 *          table, registers the `openswmm_provenance` extension on each prov_ table and sets
 *          `openswmm_schema_version` to kSchemaVersion on prov_snapshots, all with scope
 *          write-only, in place of the whole-file rows earlier builds wrote. On a file with a
 *          revision it also creates the edit record's missing triggers (ScenarioDirty.hpp). A
 *          second call changes nothing. Called by create_schema(), after the model tables
 *          exist.
 *
 * @param[in,out] db Open writable database.
 * @throws GpkgError on failure.
 */
void create_provenance_schema(sqlite3* db);

/**
 * @brief The schema version a file records.
 * @param[in] db Open database.
 * @return The `openswmm_schema_version` definition; empty for a file written before versions
 *     were recorded.
 */
std::string schema_version(sqlite3* db);

} // namespace openswmm::gpkg

#endif // OPENSWMM_GEOPACKAGE_PROVENANCE_SCHEMA_HPP
