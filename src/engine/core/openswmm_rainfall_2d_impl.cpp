// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      openswmm_rainfall_2d_impl.cpp
 * @brief     C API for the [2D_RAINFALL] rows: built with or without the 2D module, readable
 *            with or without a mesh.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"
#include "Rainfall2D.hpp"
#include "../../../include/openswmm/engine/openswmm_2d.h"

#include <algorithm>
#include <cstring>

namespace r2d = openswmm::rainfall2d;

extern "C" {

SWMM_ENGINE_API int swmm_2d_rainfall_tags_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    const auto& c = to_engine(engine)->context();
    CHECK_READABLE(c);
    *count = static_cast<int>(c.rainfall_2d.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_rainfall_tags_get_tag(SWMM_Engine engine, int row, char* buf,
                                                  int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& c = to_engine(engine)->context();
    CHECK_READABLE(c);
    CHECK_INDEX(row >= 0 && row < static_cast<int>(c.rainfall_2d.size()));
    const std::string& tag = c.rainfall_2d[static_cast<std::size_t>(row)].tag;
    const auto n = std::min(tag.size(), static_cast<std::size_t>(buflen - 1));
    std::memcpy(buf, tag.data(), n);
    buf[n] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_rainfall_tags_get(SWMM_Engine engine, int row, int* gage_idx,
                                              double* factor) {
    CHECK_HANDLE(engine);
    if (!gage_idx || !factor)
        return SWMM_ERR_BADPARAM;
    const auto& c = to_engine(engine)->context();
    CHECK_READABLE(c);
    CHECK_INDEX(row >= 0 && row < static_cast<int>(c.rainfall_2d.size()));
    *gage_idx = c.rainfall_2d[static_cast<std::size_t>(row)].gage;
    *factor = c.rainfall_2d[static_cast<std::size_t>(row)].factor;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_rainfall_tags_set(SWMM_Engine engine, const char* tag, int gage_idx,
                                              double factor) {
    CHECK_HANDLE(engine);
    auto& c = to_engine(engine)->context();
    CHECK_EDITABLE(c);
    if (!tag || !r2d::validTag(tag) || !r2d::validFactor(factor))
        return SWMM_ERR_BADPARAM;
    CHECK_INDEX(gage_idx >= 0 && gage_idx < c.n_gages());
    if (const int r = r2d::rowOf(c, tag); r >= 0)
        c.rainfall_2d[static_cast<std::size_t>(r)] = {tag, gage_idx, factor};
    else
        c.rainfall_2d.push_back({tag, gage_idx, factor});
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_rainfall_tags_remove(SWMM_Engine engine, const char* tag) {
    CHECK_HANDLE(engine);
    auto& c = to_engine(engine)->context();
    CHECK_EDITABLE(c);
    if (!tag || !*tag)
        return SWMM_ERR_BADPARAM;
    if (const int r = r2d::rowOf(c, tag); r >= 0)
        c.rainfall_2d.erase(c.rainfall_2d.begin() + r);
    return SWMM_OK;
}

} // extern "C"
