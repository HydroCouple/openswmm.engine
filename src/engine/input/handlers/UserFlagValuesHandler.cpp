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
 * @file      UserFlagValuesHandler.cpp
 * @brief     [USER_FLAG_VALUES] section handler — implements R28 per-object values.
 *
 * @see UserFlagValuesHandler.hpp
 * @see UserFlags.hpp
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "UserFlagValuesHandler.hpp"

#include "../InputParseUtils.hpp"
#include "../Tokenizer.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../core/UserFlags.hpp"

namespace openswmm::input {

/**
 * @brief Parse and assign per-object flag values using the currently registered schema.
 *
 * Rows under four tokens are ERROR 203. Object/flag categories are uppercased, object name spelling
 * retained. Undefined schema defaults STRING and sets warning_code=103 if clear. A value that does
 * not fit its flag's type refuses the row (benchmarks #10; it read 0 or false): a BOOLEAN takes
 * YES, TRUE, ON, 1, NO, FALSE, OFF or 0 (else ERROR 205), an INTEGER a whole number read as
 * legacy getInt reads one and a REAL a whole number (else ERROR 211). No object-existence check,
 * deferred schema retyping or clearing of prior assignments.
 *
 * @param[in,out] ctx Model context receiving authored section state and any documented diagnostics;
 *     not automatically reset before parsing.
 * @param[in] lines Borrowed section data lines without the section heading, tokenized/copied
 *     synchronously; may be empty. Caller serializes context mutation.
 */
void handle_user_flag_values(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        if (tok.size() < 4) { // ObjectType ObjectName FlagName Value
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const std::string obj_type = Tokenizer::to_upper(tok[0]);
        const std::string& obj_name = tok[1]; // preserve case
        const std::string flag_name = Tokenizer::to_upper(tok[2]);
        const std::string& raw_val = tok[3];

        // Determine the type from the schema definition (if registered).
        // If not defined yet, default to STRING and warn.
        UserFlagType type = UserFlagType::STRING;
        bool defined = ctx.user_flags.is_defined(flag_name);
        if (defined) {
            type = ctx.user_flags.get_def(flag_name).type;
        } else {
            if (ctx.warning_code == 0)
                ctx.warning_code = 103;
        }

        UserFlagValue value;
        switch (type) {
        case UserFlagType::BOOLEAN: {
            const std::string b = Tokenizer::to_upper(raw_val);
            if (b == "YES" || b == "TRUE" || b == "ON" || b == "1")
                value = true;
            else if (b == "NO" || b == "FALSE" || b == "OFF" || b == "0")
                value = false;
            else {
                ctx.errors.push_back(format_error(ERR_KEYWORD, raw_val));
                continue;
            }
            break;
        }

        case UserFlagType::INTEGER: {
            int v = 0;
            if (!parse_int_legacy(raw_val, v)) {
                ctx.errors.push_back(format_error(ERR_NUMBER, raw_val));
                continue;
            }
            value = v;
            break;
        }

        case UserFlagType::REAL: {
            double v = 0.0;
            if (!parse_double_strict(raw_val, v)) {
                ctx.errors.push_back(format_error(ERR_NUMBER, raw_val));
                continue;
            }
            value = v;
            break;
        }

        case UserFlagType::STRING:
        default:
            value = raw_val;
            break;
        }

        ctx.user_flags.set(obj_type, obj_name, flag_name, std::move(value));
    }
}

} /* namespace openswmm::input */
