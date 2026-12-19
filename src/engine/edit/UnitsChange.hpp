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
 * @file      UnitsChange.hpp
 * @brief     Internal C++ API behind swmm_model_change_flow_units().
 *
 * @details One table classifies every input section and column by the quantity it carries, how
 *          the engine stores it (internal units, the authored number, or both) and the rule that
 *          restates it. The same table drives the conversion, the dry-run counts and the
 *          completeness guard (tests/unit/engine/test_units_change_table.cpp).
 *
 * @ingroup engine_edit
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_UNITS_CHANGE_HPP
#define OPENSWMM_ENGINE_UNITS_CHANGE_HPP

#include <cstdint>
#include <string>
#include <vector>

#include "../core/SimulationOptions.hpp"

namespace openswmm {
class SWMMEngine;
struct UnitsChangeDetail;
enum class XsectShape : int16_t;
} // namespace openswmm

namespace openswmm::edit::units {

/// Physical quantity of a column, in the engine's own factor families (UnitConversion.hpp).
enum class Quantity : int {
    None,             ///< Dimensionless, a count, a name, a date or a fixed-SI number
    Length,           ///< ft | m (Ucf LENGTH)
    Area,             ///< ft² | m² (LENGTH²)
    LandArea,         ///< ac | ha (Ucf LANDAREA)
    Volume,           ///< ft³ | m³ (Ucf VOLUME)
    Flow,             ///< FLOW_UNITS (Qcf)
    Velocity,         ///< ft/s | m/s (LENGTH)
    RainDepth,        ///< in | mm (Ucf RAINDEPTH)
    Rainfall,         ///< in/hr | mm/hr (Ucf RAINFALL)
    EvapRate,         ///< in/day | mm/day (Ucf EVAPRATE)
    Temperature,      ///< °F | °C, affine
    TemperatureDelta, ///< per °F | per °C, or a degree difference (scale only)
    WindSpeed,        ///< mph | km/h (Ucf WINDSPEED)
    Mass,             ///< lb | kg (Ucf MASS)
    MassPerLandArea,  ///< lb/ac | kg/ha (MASS / LANDAREA)
    FlowPerLength,    ///< 2D boundary flow per metre of edge: exact m³/s factors, flow ratio only
    MeltCoeff,        ///< snow melt coefficient: UCF(RAINFALL) / UCF(TEMPERATURE) (legacy snow.c)
    InverseRainDepth, ///< per in | per mm (RDII decay k_dep)
    InverseLength,    ///< per ft | per m
    GwFlow,           ///< cfs/ac | cms/ha (Ucf GWFLOW)
    StorageVolume     ///< a storage node's volume: ft³ | m³ exactly (0.3048³). Node getVolume
                      ///< integrates the authored geometry and divides by Ucf VOLUME, which the
                      ///< display multiplies back, so a storage volume reads in true m³ where a
                      ///< junction's reads in ft³ × 0.02832 (Volume)
};

/// How the engine stores the column.
enum class Store : int {
    Internal, ///< class A: internal ft / cfs, the C API converts at the boundary
    Raw,      ///< class B: the authored number, converted where it is used
    Dual,     ///< class C: derived internal geometry plus the raw Geom1-4 for a lossless save
    Text,     ///< an expression or free text
    None      ///< nothing to store for a units change
};

/// How a convert-values change treats the column.
enum class Rule : int {
    None,        ///< nothing to do (dimensionless, map units, fixed SI, class A)
    Linear,      ///< x' = x · ratio(quantity)
    Affine,      ///< temperature: x' = (x − 32) / 1.8 or x · 1.8 + 32
    ByCurveType, ///< curve points: axis quantities follow the curve type
    ByConsumer,  ///< time series / control curve points: quantity follows the consumers
    PowerLaw,    ///< empirical coefficient with a proven closed-form rule (note names it)
    Review       ///< left unchanged and listed for the user
};

struct Ratios;
struct Context;

/// Performs or counts one column's conversion; returns the number of values changed.
using Apply = int (*)(Context&);

/// One input column of the conversion table.
struct FieldRow {
    const char* section; ///< Section tag without brackets, upper case
    const char* column;  ///< Column name (the .inp header word, or OPTIONS key)
    Quantity quantity;
    Store store;
    Rule rule;
    const char* note; ///< Reason for None / Review, the power law's name, or the consumer
    Apply apply;      ///< nullptr when the rule changes nothing
};

/// The whole table, in section order.
const std::vector<FieldRow>& fieldTable();

/// Sections that carry no unit-bearing column at all, with the reason (map units, names, text).
struct SectionNote {
    const char* section;
    const char* reason;
};
const std::vector<SectionNote>& unitlessSections();

/// Summary of one call (mirrors SWMM_UnitsChangeSummary).
struct Summary {
    int blocked = 0;
    int values_changed = 0;
    int sections_changed = 0;
    int rules_changed = 0;
    int review_items = 0;
    int reloaded = 0;
};

enum class Mode : int { KeepValues = 0, ConvertValues = 1 };

/**
 * @brief Change the engine's flow units (see swmm_model_change_flow_units()).
 *
 * @param[in,out] engine Engine in the BUILDING or OPENED state.
 * @param[in] new_units Target flow units.
 * @param[in] mode Keep or convert the stored numbers.
 * @param[in] dry_run Count and report only; change nothing.
 * @param[out] summary Filled on every return.
 * @param[out] details Detail rows (sections, rules, review items), replaced on every call.
 * @return A SWMM_* status code.
 */
int changeFlowUnits(SWMMEngine& engine, FlowUnits new_units, Mode mode, bool dry_run,
                    Summary& summary, std::vector<UnitsChangeDetail>& details);

/**
 * @brief The quantity a time series' values are read as (see swmm_timeseries_get_quantity()):
 *        the consumer lookup changeFlowUnits() converts the series by.
 *
 * @param[in] engine Engine with a parsed model.
 * @param[in] table Table index of a time series.
 * @param[out] quantity SWMM_SeriesQuantity.
 * @return SWMM_OK; SWMM_ERR_BADINDEX for an index out of range; SWMM_ERR_BADPARAM for a curve.
 */
int seriesQuantity(SWMMEngine& engine, int table, int& quantity);

/**
 * @brief The quantity of a cross-section's raw Geom value: what a units change converts it as.
 *
 * @param[in] shape The cross-section shape.
 * @param[in] k 1 to 4 for Geom1 to Geom4.
 * @param[in] darcy_weisbach True when the force main equation is Darcy-Weisbach, whose Geom2 is
 *     a roughness height; a Hazen-Williams C is unitless.
 * @return Quantity::Length, Quantity::RainDepth, or Quantity::None for a ratio, a flag or a name.
 */
Quantity xsectGeomQuantity(XsectShape shape, int k, bool darcy_weisbach);

} // namespace openswmm::edit::units

#endif // OPENSWMM_ENGINE_UNITS_CHANGE_HPP
