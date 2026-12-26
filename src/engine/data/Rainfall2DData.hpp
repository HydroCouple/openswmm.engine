// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      Rainfall2DData.hpp
 * @brief     Storage of the [2D_RAINFALL] rows (core/Rainfall2D.hpp).
 *
 * @ingroup engine_data
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_RAINFALL_2D_DATA_HPP
#define OPENSWMM_ENGINE_RAINFALL_2D_DATA_HPP

#include <string>

namespace openswmm {

/// One [2D_RAINFALL] row: the cells tagged @ref tag take gage @ref gage times @ref factor.
struct Rainfall2DRow {
    std::string tag;
    int gage = -1; ///< Gage index; delete_gage drops and renumbers.
    double factor = 1.0;

    bool operator==(const Rainfall2DRow&) const = default;
};

} // namespace openswmm

#endif // OPENSWMM_ENGINE_RAINFALL_2D_DATA_HPP
