// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Farzan Zeinali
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
 * @file      DwDeviceBinding.hpp
 * @brief     The state DWSolver keeps for its device Picard loop.
 *
 * @details DWSolver holds one DwDeviceOutfalls; its device members (DwDeviceBinding.cpp)
 *          read and write it.
 *
 * @see DwDeviceBinding.cpp, DwDeviceMarcher.hpp, ../DynamicWave.hpp
 * @ingroup engine_hydraulics
 *
 * @author    Farzan Zeinali
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_DW_DEVICE_BINDING_HPP
#define OPENSWMM_ENGINE_DW_DEVICE_BINDING_HPP

#include <cstdint>
#include <vector>

namespace openswmm::dynwave {

/// Outfall boundaries by node, for the device path's static arrays (step::Arrays).
struct DwDeviceOutfalls {
    std::vector<uint8_t> is_outfall; ///< 1 for an OUTFALL node
    std::vector<uint8_t> flap;       ///< 1 for an outfall with a flap gate
    std::vector<int> link;           ///< OutfallData::link_idx; -1 for none
    std::vector<int> type;           ///< step::kOutfallFree, kOutfallNormal or kOutfallFixed
    std::vector<double> offset;      ///< OutfallData::link_offset, ft
    std::vector<double> stage;       ///< FIXED stage (OutfallData::param), ft
};

} // namespace openswmm::dynwave

#endif // OPENSWMM_ENGINE_DW_DEVICE_BINDING_HPP
