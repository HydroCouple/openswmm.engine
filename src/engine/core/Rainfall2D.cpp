// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      Rainfall2D.cpp
 * @brief     [2D_RAINFALL] validation, section reader and row formatting.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Rainfall2D.hpp"

#include "SimulationContext.hpp"
#include "../input/InputParseUtils.hpp"
#include "../input/Tokenizer.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace openswmm::rainfall2d {

bool validTag(std::string_view tag) noexcept {
    return !tag.empty() && tag.front() != '[' &&
           tag.find_first_of(" \t\r\n;\"") == std::string_view::npos;
}

bool validFactor(double factor) noexcept {
    return std::isfinite(factor) && factor >= 0.0;
}

int rowOf(const SimulationContext& ctx, std::string_view tag) noexcept {
    for (std::size_t r = 0; r < ctx.rainfall_2d.size(); ++r)
        if (ctx.rainfall_2d[r].tag == tag)
            return static_cast<int>(r);
    return -1;
}

void readSection(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        const auto t = input::Tokenizer::tokenize(line);
        if (t.empty())
            continue;
        auto fail = [&](const std::string& why) {
            ctx.errors.push_back(input::section_error("2D_RAINFALL", why));
        };
        if (t.size() < 2 || t.size() > 3) {
            fail(input::token_error(ERR_ITEMS, "", "[2D_RAINFALL] expected TAG GAGE [FACTOR]"));
            continue;
        }
        double factor = 1.0;
        if (t.size() == 3 && (!input::parse_double_strict(t[2], factor) || !validFactor(factor))) {
            fail(input::token_error(ERR_NUMBER, t[2], "[2D_RAINFALL] FACTOR (expected >= 0)"));
            continue;
        }
        const int gage = ctx.gage_names.find(t[1]);
        if (gage < 0) {
            ctx.defer_row("2D_RAINFALL", line); // its replay errors keep this line
            continue;
        }
        if (rowOf(ctx, t[0]) >= 0) {
            fail("duplicate row for tag " + t[0]);
            continue;
        }
        ctx.rainfall_2d.push_back({t[0], gage, factor});
    }
}

std::string formatRow(const SimulationContext& ctx, int r) {
    const auto& row = ctx.rainfall_2d[static_cast<std::size_t>(r)];
    char factor[32];
    for (int digits : {6, 15, 17}) { // the shortest of these that reads back exactly
        std::snprintf(factor, sizeof factor, "%.*g", digits, row.factor);
        if (std::strtod(factor, nullptr) == row.factor)
            break;
    }
    auto pad = [](std::string s) {
        s.resize(s.size() < 16 ? 16 : s.size(), ' ');
        return s + ' ';
    };
    return pad(row.tag) + pad(ctx.gage_names.name_of(row.gage)) + factor;
}

} // namespace openswmm::rainfall2d
