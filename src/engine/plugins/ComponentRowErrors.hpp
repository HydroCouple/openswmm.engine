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
 * @file      ComponentRowErrors.hpp
 * @brief     The row errors of one component config apply (benchmarks #10 P9b slice d).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 * @ingroup engine_plugins
 */

#ifndef OPENSWMM_ENGINE_PLUGINS_COMPONENT_ROW_ERRORS_HPP
#define OPENSWMM_ENGINE_PLUGINS_COMPONENT_ROW_ERRORS_HPP

#include <algorithm>
#include <climits>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "../input/InputParseUtils.hpp"
#include "ProcessComponentRegistry.hpp"

namespace openswmm::components {

/**
 * @brief The row errors of one component config apply. Each parser names the row it reads; an
 *     error is placed at that row, and a row keeps its first, as legacy reports one error per
 *     row. flush() gives them in file order: a component file's with its name and the row's line
 *     in the text (owner D-1, 2026-12-15), an embedded row's with its .inp row for the report, and
 *     text from the API with neither.
 */
class RowErrors {
public:
    /**
     * @param config The sections read: its name (a component file) and row lines.
     * @param at Set for embedded .inp rows: receives (section, line) for each error flush()
     *     appends, index-parallel to the errors it appends.
     */
    RowErrors(const ComponentConfigSections& config, std::vector<std::pair<std::string, int>>* at)
        : config_(config), at_(at), placed_(!config.name.empty() || at != nullptr) {}

    /// The rows of [@p tag] that follow are at the file lines @p lines (null: none).
    void section(std::string tag, const std::vector<int>* lines) {
        tag_ = std::move(tag);
        lines_ = lines;
        line_ = 0;
    }
    /// The rows of the config's first [@p tag] follow (the rows config.find gives).
    void section(const std::string& tag) { section(tag, config_.find_lines(tag)); }

    /// Row @p i of the section is the one read now.
    void row(std::size_t i) {
        line_ = placed_ && lines_ != nullptr && i < lines_->size() ? (*lines_)[i] : 0;
        erred_ = false;
    }
    /// row() for `for (const auto& line : rows)`: the index is the row's offset.
    void row(const std::vector<std::string>& rows, const std::string& r) {
        row(static_cast<std::size_t>(&r - rows.data()));
    }

    /// The current row's file line, 0 when it has none to report.
    int line() const { return line_; }

    /// The current row's error @p msg; the row's later errors are dropped.
    void push(std::string msg) {
        if (erred_)
            return;
        erred_ = true;
        errors_.push_back({line_, tag_, std::move(msg)});
    }
    /// An error of the row at @p line of [@p tag] (0: an error of no row, as written).
    void push_at(std::string tag, int line, std::string msg) {
        errors_.push_back({line, std::move(tag), std::move(msg)});
    }

    /// The number of errors pushed and not yet flushed.
    std::size_t size() const { return errors_.size(); }

    /// Append the errors to @p errors in file order (errors of no row last, as pushed).
    void flush(std::vector<std::string>& errors) {
        std::stable_sort(errors_.begin(), errors_.end(), [](const Entry& a, const Entry& b) {
            return (a.line > 0 ? a.line : INT_MAX) < (b.line > 0 ? b.line : INT_MAX);
        });
        for (auto& e : errors_) {
            if (at_ != nullptr) {
                at_->resize(errors.size());
                at_->emplace_back(e.line > 0 ? e.tag : std::string{}, e.line);
                errors.push_back(std::move(e.msg));
            } else if (e.line > 0 && !config_.name.empty()) {
                errors.push_back(
                    input::file_row_error(std::move(e.msg), e.tag, config_.name, e.line));
            } else {
                errors.push_back(std::move(e.msg));
            }
        }
        errors_.clear();
    }

private:
    struct Entry {
        int line = 0;
        std::string tag;
        std::string msg;
    };
    const ComponentConfigSections& config_;
    std::vector<std::pair<std::string, int>>* at_ = nullptr;
    bool placed_ = false;
    std::string tag_;
    const std::vector<int>* lines_ = nullptr;
    int line_ = 0;
    bool erred_ = false;
    std::vector<Entry> errors_;
};

} // namespace openswmm::components

#endif // OPENSWMM_ENGINE_PLUGINS_COMPONENT_ROW_ERRORS_HPP
