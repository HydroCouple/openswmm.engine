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
 * @file      PartitionSync.hpp
 * @brief     Bring one model partition in line with another, changing only the rows that differ,
 *            so every row that stays keeps its fid (GIS clients know features by it).
 * @ingroup   engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_PARTITION_SYNC_HPP
#define OPENSWMM_GEOPACKAGE_PARTITION_SYNC_HPP

#include <sqlite3.h>

#include <string>

namespace openswmm::scn {

/**
 * @brief Make partition @p to hold the model rows of partition @p from.
 *
 * @details A model table with a unique key that starts with simulation_id is matched on the rest
 *          of that key: a row whose key is gone is deleted, a row whose values differ is updated
 *          in place, and a new key is inserted, in @p from's stored order. A table without one is
 *          matched object by object (the registry's kind and ID): an object whose rows differ is
 *          updated row by row, in stored order, when it has as many rows in both partitions, and
 *          is otherwise replaced. Rows of @p from are left as they are.
 * @param[in] db Open database, inside the caller's transaction, with foreign keys deferred.
 * @param[in] from Partition that holds the model to keep.
 * @param[in] to Partition to bring in line.
 * @return Rows of @p to deleted, updated or inserted, cascades not counted.
 */
long long syncPartition(sqlite3* db, const std::string& from, const std::string& to);

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_PARTITION_SYNC_HPP
