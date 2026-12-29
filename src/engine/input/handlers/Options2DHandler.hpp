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
 * @file      Options2DHandler.hpp
 * @brief     The [2D_OPTIONS] key table and line parser.
 *
 * @details Built with or without the 2D module (#318), so every engine build reads, keeps and
 *          re-saves a [2D_OPTIONS] block, and the GeoPackage reader parses its 2D_* option rows
 *          with the same code.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_INPUT_OPTIONS_2D_HANDLER_HPP
#define OPENSWMM_ENGINE_INPUT_OPTIONS_2D_HANDLER_HPP

#include "../../2d/data/SolverOptions2D.hpp"

#include <span>
#include <string>
#include <vector>

namespace openswmm::twoD {

/**
 * @brief Parse a single line from the [2D_OPTIONS] section.
 *
 * @param tokens   Whitespace-split tokens from the line.
 * @param opts     Output solver options to populate.
 * @param warnings When non-null (the .inp file-load path), keys retired with the CVODE/ARKODE
 * stack — and retired INTEGRATOR values — are IGNORED with a WARNING 104 pushed here, so legacy
 * models still open. When null (the programmatic swmm_options_set_ext path), they remain hard
 * errors.
 * @return Empty string on success, or error description.
 *
 * @details Recognizes authoring
 * process/backend/momentum/closure/coupling/report/heat/infiltration policy; options carry their
 * documented SI solver units (s, m, m2/s, dimensionless coefficients).
 * REPORT_2D_VARIABLES/SPECIES consume all value tokens; most other keys use first value and
 * ignore surplus. Enum values/ranges are checked per key, but numeric parsing is not uniformly
 * finite: DISPERSION and report/infil duration explicitly enforce finiteness, while several
 * legacy scalars can retain NaN/Inf or unbounded values for later validation. A refused value
 * leaves its option as it was. A diagnostic names the refused token with legacy's code (205 key or
 * word, 211 number, 213 duration, 203 short row; benchmarks #10 P9b). Retired
 * keys/INTEGRATOR values append warning and return success only with a nonnull warning sink;
 * otherwise diagnostic failure. No physical owner rebuild or clock advance; allocations can
 * throw after partial options/warnings changes.
 */
std::string parse2DOptionsLine(const std::vector<std::string>& tokens, SolverOptions2D& opts,
                               std::vector<std::string>* warnings = nullptr);

/**
 * @brief True when @p key (case-insensitive) is a [2D_OPTIONS] parameter accepted by
 * parse2DOptionsLine.
 *
 * Used by the swmm_options_get_ext / swmm_options_set_ext C API to route these keys to the live
 * SolverOptions2D (via SimulationContext::twod_io) instead of the generic ext_options map — that
 * routing is what makes GUI/API edits of 2D options reach the solver and persist through the
 * InpWriter [2D_OPTIONS] emission and the GeoPackage 2D_* option keys.
 *
 * - Argument key (in): Whole current option key, byte case-insensitive.
 * @return True for recognized current 2D option key, excluding retired-key list.
 * @note Does not validate an option value or its runtime availability; no allocation/mutation.
 */
bool is2DOptionKey(const std::string& key);

/**
 * @brief Every current [2D_OPTIONS] key accepted by is2DOptionKey, in documentation order.
 *
 * Enumerated by swmm_options_ext_key_count / swmm_options_ext_key_at.
 *
 * @return Process-owned key list; retired keys excluded. No allocation or mutation.
 */
std::span<const char* const> current2DOptionKeys();

/**
 * @brief True when @p key (case-insensitive) is a [2D_OPTIONS] parameter retired with the
 * CVODE/ARKODE stack (D2, 2026-07-29).
 *
 * parse2DOptionsLine hard-errors on these unless given a warnings sink (the file-load path warns
 * and ignores them); swmm_options_set_ext uses this predicate to reject them up front so they
 * can never land in the generic ext_options map (where they would silently persist to the next
 * save).
 *
 * - Argument key (in): Whole option key, byte case-insensitive.
 * @return True only for recognized retired CVODE/ARKODE keys; no warning or parse side effect.
 * @note Allocation-free lookup, no runtime validation or clock change.
 */
bool is2DRetiredOptionKey(const std::string& key);

/**
 * @brief Token ↔ bitmask helpers for [2D_OPTIONS] REPORT_2D_VARIABLES.
 *
 * report2DVarTokens() lists the group tokens in bit order (DEPTH, VELOCITY, EDGE_FLUX,
 * NODE_HEAD, SPECIES, RAINFALL, INFILTRATION, COUPLING, GRADIENTS, CONTINUITY, ENVELOPES,
 * BUILDUP (S7), GROUNDWATER, GW_DETAILED, HEAT (G-O)). parseReport2DVars() accepts a
 * whitespace/comma-separated list of those tokens or one of the presets DEFAULT | MINIMAL | ALL
 * (case-insensitive); it returns an empty error string on success. formatReport2DVars() writes a
 * preset name when the mask equals one, else the token list.
 *
 * @details Borrow canonical report-group keyword tokens in defined bit order.
 * @return Process-owned const vector from report2d::tokens; caller must not mutate. No model
 * effect; first construction may allocate, later reads require no owner synchronization.
 */
const std::vector<std::string>& report2DVarTokens();
/**
 * @brief Parse report-group keyword list/preset through the shared mask grammar.
 * - Argument text (in): Whole whitespace/comma-separated group list or DEFAULT|MINIMAL|ALL
 * preset.
 * - Argument mask (out): Parsed bitmask on success; delegated parseMask failure contract
 * applies.
 * @return Empty on success, otherwise unknown-token diagnostic; no model/options mutation.
 * @note Delegates canonical parser, may allocate; caller explicitly adopts successful mask.
 */
std::string parseReport2DVars(const std::string& text, unsigned& mask);
/**
 * @brief Format a report bitmask using canonical presets or ordered keyword list.
 * - Argument mask (in): Requested report-group bits.
 * @return Owned canonical preset/list string from formatMask. No model mutation, may allocate.
 */
std::string formatReport2DVars(unsigned mask);

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_INPUT_OPTIONS_2D_HANDLER_HPP
