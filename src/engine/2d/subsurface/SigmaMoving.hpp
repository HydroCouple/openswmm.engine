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
 * @file      SigmaMoving.hpp
 * @brief     SIGMA_LAYERS MOVING: capillary column whose layers follow the water.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 *
 * Three things differ from the graded column: the layers move to where the flux and the water
 * content change; a layer stores the mean content over its own suction range, not the content at
 * its centre; and the table is an unknown of the solve, placed where the flux just above it equals
 * what the saturated zone passes on, with saturated soil at the table itself (no specific yield).
 */

#ifndef OPENSWMM_ENGINE_2D_SIGMA_MOVING_HPP
#define OPENSWMM_ENGINE_2D_SIGMA_MOVING_HPP

#include "SigmaColumn.hpp"
#include "SoilCharacteristic.hpp"

namespace openswmm::twoD::sigma {

/// Thinnest column (m) the moving-layer routines take; thinner ones settle as graded columns do.
constexpr double kMovingMinLength = 0.01;

/// Starting layer edges and hydrostatic contents. All arrays packed, m entries: `edge[j]` is the
/// lower edge of layer j as a fraction of the column (`edge[m-1] = 1`), `slope[j]` the suction
/// change over the layer per metre of depth.
void seedMoving(const soil::Params& p, double* theta, double* edge, double* slope, int m, double L);

/// Move the layers, then advance column and table together. `st` as for advanceColumn with a pond (`L_new` is found, not
/// given); `external` is the water (m) the saturated zone gains over the step from everything but
/// this column and its deep loss, whose rate `deep` (m/s) at the starting table follows the
/// saturated thickness and is returned as its mean. On success sets theta, st's outputs and `table` (new saturated thickness, m) so
/// that `theta_s * (table - table0) = external + (f_bot - deep) * dt`. Returns false,
/// changing nothing, where it does not apply or converge (e.g. a table that would leave the soil):
/// the caller then settles the table by trial.
bool advanceMoving(const soil::Params& p, double* theta, double* edge, double* slope, int m,
                   double zs, double external, double& deep, ColumnStep& st, double& table);

} // namespace openswmm::twoD::sigma

#endif // OPENSWMM_ENGINE_2D_SIGMA_MOVING_HPP
