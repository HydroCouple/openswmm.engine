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
 * @file      ScenarioRegistry.hpp
 * @brief     The natural-key registry: how each model table maps to model objects.
 * @ingroup engine_geopackage
 *
 * @details Scenario provenance compares models object by object, not row by row, because a
 *          save deletes and re-inserts every row and so changes every fid. The registry names,
 *          for each table that holds model input, the kind and ID of the object a row belongs
 *          to, the order of an object's rows, and how the rows compare. Every table with a
 *          simulation_id column is in the registry, is one of the two text tables, or is run
 *          output; test_scenario_hash fails when a new table is none of these.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_REGISTRY_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_REGISTRY_HPP

#include <sqlite3.h>

#include <string>
#include <vector>

namespace openswmm::scn {

/// How one model table maps to model objects.
struct TableSpec {
    const char* table;     ///< Physical table name.
    const char* source;    ///< Table name or "(subquery) AS x" the rows are read from.
    const char* kind_expr; ///< SQL expression giving the object kind of a row.
    const char* id_expr;   ///< SQL expression giving the object ID of a row.
    const char* order_by;  ///< Row order within one object: the sub-key, or the authored order.
    const char* exclude; ///< Comma-separated columns left out of the row text (the ID, positions).
    const char* compare; ///< "columns", "rows" (keyed rows), "ordered" (ordered child), "text".
    bool feature;        ///< True when the geom column is the object's geometry.
};

/// The natural-key registry: every table that holds model input, except the text tables.
const std::vector<TableSpec>& registry();

/// A column that holds the ID of an object of another kind, or of another object.
struct Reference {
    const char* kind;   ///< Kind of the object it names.
    const char* table;  ///< Table that holds the column.
    const char* column; ///< The column.
    const char* where;  ///< SQL condition on the row; "" for every row.
};

/**
 * @brief Every column that names an object outside its own row's object, for renaming an object
 *        and for mapping IDs between models. Text that merely mentions an ID (control rules,
 *        treatment expressions, [SECTION] text) is not a reference.
 */
const std::vector<Reference>& references();

/// The tables whose `sections` column is [SECTION] text, compared section by section.
const std::vector<std::string>& textTables();

/// Tables keyed by simulation_id that hold run output, not model input.
const std::vector<std::string>& runOutputTables();

/// Every physical model table, each once: the registry's tables, then the text tables.
std::vector<std::string> modelTables();

/**
 * @brief Tables with a simulation_id column that are neither model input nor run output.
 * @param[in] db Open database.
 * @return Their names; empty when every such table is classified.
 */
std::vector<std::string> unclassifiedTables(sqlite3* db);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_REGISTRY_HPP
