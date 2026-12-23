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
 * @file      InputPluginPreload.hpp
 * @brief     Hand an engine's model reader its arguments before the engine opens.
 * @ingroup engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_INPUT_PLUGIN_PRELOAD_HPP
#define OPENSWMM_INPUT_PLUGIN_PRELOAD_HPP

#include <openswmm/engine/openswmm_engine.h>

#include <string>
#include <vector>

namespace openswmm {

/**
 * @brief Give a created engine the model reader its next open uses, with arguments.
 *
 * @details swmm_engine_open starts the reader it names with no arguments. A reader given here
 *          is the one the open keeps: the GeoPackage reader takes a partition this way, so a
 *          revision's stored model opens without moving the working copy.
 *
 * @param[in] engine A created engine with no model reader yet.
 * @param[in] plugin_id Plugin ID or path, as swmm_engine_open takes it.
 * @param[in] args The reader's initialize arguments.
 * @return SWMM_OK; SWMM_ERR_BADHANDLE for a NULL engine; SWMM_ERR_LIFECYCLE when the engine has
 *     a reader already; SWMM_ERR_BADPARAM for an unknown plugin; SWMM_ERR_PLUGIN when the
 *     plugin reads no model or will not start.
 */
int preloadInputPlugin(SWMM_Engine engine, const char* plugin_id,
                       const std::vector<std::string>& args);

} // namespace openswmm

#endif // OPENSWMM_INPUT_PLUGIN_PRELOAD_HPP
