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
 * @file      GpkgHandle.hpp
 * @brief     The private representation of a SWMM_Gpkg handle, shared by the C API files.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_HANDLE_HPP
#define OPENSWMM_GEOPACKAGE_HANDLE_HPP

#include <openswmm/engine/openswmm_geopackage.h>

#include "GpkgUtils.hpp"
#include "Hdf5Project.hpp"

#include <memory>
#include <string>

namespace openswmm::scn {
struct UpdateReport;
}

/// What a SWMM_Gpkg points at.
struct GpkgHandle {
    /// The HDF5 project db is the working file of; NULL for a GeoPackage. Outlives db.
    std::unique_ptr<openswmm::gpkg::Hdf5Project> project;
    openswmm::gpkg::DbPtr db;
    std::string error_msg;
    bool in_transaction = false;
    /// What the follow of the last commit, revert, patch apply or update did (Follow
    /// Baseline); NULL when that call started none.
    std::shared_ptr<openswmm::scn::UpdateReport> follow;
};

/**
 * @brief Recover the private GeoPackage handle representation.
 *
 * @param[in] h Opaque handle returned by this module, or NULL; no lifetime validation.
 * @return Same borrowed pointer with internal type; ownership unchanged.
 */
inline GpkgHandle* as_handle(SWMM_Gpkg h) {
    return static_cast<GpkgHandle*>(h);
}

#endif // OPENSWMM_GEOPACKAGE_HANDLE_HPP
