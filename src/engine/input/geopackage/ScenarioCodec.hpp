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
 * @file      ScenarioCodec.hpp
 * @brief     Text codecs of the patch format: base64, exact REAL text, and GeoPackage geometry
 *            to WKT and back.
 * @ingroup engine_geopackage
 *
 * @details A geometry read from the store, written as WKT and encoded again gives the same
 *          bytes when the store wrote it the engine's way: little-endian WKB under a GeoPackage
 *          header with an XY envelope, or the empty flag and no envelope (GpkgGeometry.hpp).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_CODEC_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_CODEC_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace openswmm::scn::codec {

/**
 * @brief Base64 of bytes (RFC 4648, standard alphabet, with padding).
 * @param[in] bytes The bytes.
 * @return The text.
 */
std::string base64Encode(std::string_view bytes);

/**
 * @brief Bytes of base64 text.
 * @param[in] text Standard alphabet with padding; nothing else, white space included.
 * @return The bytes, or nothing when the text is not base64.
 */
std::optional<std::string> base64Decode(std::string_view text);

/**
 * @brief A double as the fewest digits that read back as the same number.
 * @param[in] value The number.
 * @return The text; it always holds ".", "e", "inf" or "nan", so it never reads as an integer.
 */
std::string formatReal(double value);

/**
 * @brief WKT of a GeoPackage geometry blob, or of bare WKB.
 * @param[in] blob The bytes as stored.
 * @return WKT at full precision, such as "POINT (1.5 2.0)" or "LINESTRING EMPTY"; nothing when
 *     the bytes are not a geometry.
 */
std::optional<std::string> gpkgToWkt(std::string_view blob);

/**
 * @brief A GeoPackage geometry blob of WKT, as the engine writes one.
 * @param[in] wkt Point, LineString, Polygon, the Multi kinds or GeometryCollection, with Z, M
 *     or ZM.
 * @param[in] srs_id Spatial reference ID for the header.
 * @return The bytes, or nothing when the text is not WKT of those kinds.
 */
std::optional<std::string> wktToGpkg(std::string_view wkt, std::int32_t srs_id);

} // namespace openswmm::scn::codec

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_CODEC_HPP
