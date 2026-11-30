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
 * @details DWSolver holds one DwDeviceLink and one DwDeviceOutfalls; its device members
 *          (DwDeviceBinding.cpp) read and write them.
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
#include <memory>
#include <vector>

namespace openswmm::dynwave {

class IDwDeviceMarcher;

/**
 * @brief The device marcher, and which copy of the routing state is the latest.
 *
 * A copy of the solver gets no marcher, and runs on the CPU; copying a solver whose
 * solver-only arrays are current only on the device throws std::logic_error, so that no copy
 * holds old values (pull them first with DWSolver::pullDeviceState(kDwPullAll)).
 */
struct DwDeviceLink {
    std::shared_ptr<IDwDeviceMarcher> marcher; ///< null runs the CPU loop
    /// The device holds the latest state; false: the host does, and the next device call
    /// uploads all of it.
    bool current = false;
    /// With current: the kDwPull* groups of solver-only arrays the host holds as well. The
    /// public arrays are current on the host after every device call.
    unsigned host_groups = 0;

    DwDeviceLink() = default;
    DwDeviceLink(const DwDeviceLink& other);
    DwDeviceLink& operator=(const DwDeviceLink& other);
    DwDeviceLink(DwDeviceLink&&) noexcept = default;
    DwDeviceLink& operator=(DwDeviceLink&&) noexcept = default;
    ~DwDeviceLink() = default;
};

/// Outfall boundaries by node, for the device path's static arrays (step::Arrays).
struct DwDeviceOutfalls {
    std::vector<uint8_t> is_outfall; ///< 1 for an OUTFALL node
    std::vector<uint8_t> flap;       ///< 1 for an outfall with a flap gate
    std::vector<int> link;           ///< OutfallData::link_idx; -1 for none
    std::vector<int> type;           ///< step::kOutfallFree, kOutfallNormal or kOutfallFixed
    std::vector<double> offset;      ///< OutfallData::link_offset, ft
    std::vector<double> stage;       ///< FIXED stage (OutfallData::param), ft
    std::vector<int> nodes;          ///< the OUTFALL nodes, ascending
};

} // namespace openswmm::dynwave

#endif // OPENSWMM_ENGINE_DW_DEVICE_BINDING_HPP
