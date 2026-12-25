// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      Rainfall2D.hpp
 * @brief     [2D_RAINFALL]: the rain gage and factor of each region tag of the 2D mesh.
 *
 * @details `TAG GAGE [FACTOR]`. Every cell whose tag has a row takes that gage's rainfall times
 *          the factor; every other cell follows [2D_OPTIONS] RAINFALL_MODE. The rows are model
 *          data (SimulationContext::rainfall_2d), read, kept and written with or without a mesh
 *          and in every engine build. The tags are matched to the mesh at initialize.
 *
 * @ingroup engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_RAINFALL_2D_HPP
#define OPENSWMM_ENGINE_RAINFALL_2D_HPP

#include "../data/Rainfall2DData.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace openswmm {
struct SimulationContext;
}

namespace openswmm::rainfall2d {

/// @return True when @p tag can be written as one token of an input-file row.
bool validTag(std::string_view tag) noexcept;

/// @return True for a finite factor of zero or more.
bool validFactor(double factor) noexcept;

/// @return The row of @p tag (exact match), or -1.
int rowOf(const SimulationContext& ctx, std::string_view tag) noexcept;

/**
 * @brief Read the section's rows. A bad row is an error at its line; a row naming a gage not read
 *        yet is deferred and replayed after the whole file.
 */
void readSection(SimulationContext& ctx, const std::vector<std::string>& lines);

/// @return Row @p r as an input-file line, without a newline.
std::string formatRow(const SimulationContext& ctx, int r);

} // namespace openswmm::rainfall2d

#endif // OPENSWMM_ENGINE_RAINFALL_2D_HPP
