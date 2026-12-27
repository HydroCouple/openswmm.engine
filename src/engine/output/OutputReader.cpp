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
 * @file      OutputReader.cpp
 * @brief     OutputReader — reads SWMM 5.x binary .out files.
 *
 * @details Implements random-access reads into the binary output format
 *          produced by DefaultOutputPlugin. The footer is read first to
 *          obtain section offsets, then the header and ID sections are parsed
 *          to populate metadata. Period data is read on demand via seeks.
 *
 * @see OutputReader.hpp
 * @see DefaultOutputPlugin.cpp — the writer
 * @ingroup engine_output
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "OutputReader.hpp"
#include "core/FileIO.hpp" // issue #7: UTF-8 paths on Windows
#include "core/Constants.hpp"
#include "../../../include/openswmm/engine/openswmm_output.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace openswmm {

// ============================================================================
// Lifecycle
// ============================================================================

OutputReader::~OutputReader() {
    close();
}

bool OutputReader::open(const char* path) {
    if (!path)
        return false;

    close(); // ensure clean state

    file_ = openswmm::io::fopen_utf8(path, "rb");
    if (!file_)
        return false;

    // Read footer first (last 6 × int32)
    if (!readFooter()) {
        close();
        return false;
    }

    // Read header from beginning
    if (!readHeader()) {
        close();
        return false;
    }

    // Read object IDs
    if (!readIDs()) {
        close();
        return false;
    }

    // Read variable codes and report metadata
    if (!readVariableCodes()) {
        close();
        return false;
    }

    // Compute bytes per period:
    //   8 (date) + n_subcatch * n_subcatch_vars * 4
    //            + n_nodes    * n_node_vars     * 4
    //            + n_links    * n_link_vars     * 4
    //            + n_system_vars * 4
    bytes_per_period_ =
        static_cast<long>(sizeof(double)) +
        static_cast<long>(n_subcatch_) * n_subcatch_vars_ * static_cast<long>(sizeof(float)) +
        static_cast<long>(n_nodes_) * n_node_vars_ * static_cast<long>(sizeof(float)) +
        static_cast<long>(n_links_) * n_link_vars_ * static_cast<long>(sizeof(float)) +
        static_cast<long>(n_system_vars_) * static_cast<long>(sizeof(float));

    if (std::fseek(file_, 0, SEEK_END) != 0 ||
        !readDirectory(std::ftell(file_) - 6 * static_cast<long>(sizeof(int32_t)))) {
        close();
        return false;
    }
    return true;
}

long OutputReader::directoryBytes(long offset) const {
    char tag[sizeof DIRECTORY_TAG];
    int32_t body = 0;
    if (n_system_vars_ <= SYSTEM_RESULTS || std::fseek(file_, offset, SEEK_SET) != 0 ||
        std::fread(tag, 1, sizeof tag, file_) != sizeof tag ||
        std::memcmp(tag, DIRECTORY_TAG, sizeof tag) != 0 || !readInt4(body) || body < 0)
        return 0;
    return static_cast<long>(sizeof tag + 2 * sizeof(int32_t)) + body;
}

bool OutputReader::readDirectory(long end) {
    columns_.clear();
    const long offset = periodOffset(n_periods_), bytes = directoryBytes(offset);
    if (bytes == 0)
        return true;
    int32_t count = 0;
    if (offset + bytes != end || !readInt4(count) || count != n_system_vars_ - SYSTEM_RESULTS)
        return false;
    std::string body(static_cast<std::size_t>(end - std::ftell(file_)), '\0');
    if (std::fread(body.data(), 1, body.size(), file_) != body.size())
        return false;
    std::size_t at = 0;
    auto text = [&](std::string& out) {
        int32_t length = 0;
        if (body.size() - at < sizeof length)
            return false;
        std::memcpy(&length, body.data() + at, sizeof length);
        at += sizeof length;
        if (length < 0 || static_cast<std::size_t>(length) > body.size() - at)
            return false;
        out.assign(body, at, static_cast<std::size_t>(length));
        at += static_cast<std::size_t>(length);
        return true;
    };
    for (int32_t k = 0; k < count; ++k) {
        Column c;
        if (!text(c.object_type) || !text(c.object_id) || !text(c.sub_id) || !text(c.variable) ||
            !text(c.units))
            return false;
        columns_.push_back(std::move(c));
    }
    return at == body.size();
}

bool OutputReader::openLive(const char* path) {
    if (!path)
        return false;

    close();

    file_ = openswmm::io::fopen_utf8(path, "rb");
    if (!file_)
        return false;

    // No footer yet (or maybe ever): derive every offset the footer would
    // have supplied by parsing the header forward. The writer lays the
    // sections down in exactly this order (DefaultOutputPlugin::writeHeader,
    // legacy output_open): 7-int header, ID lists, pollutant unit codes,
    // input properties, variable codes, report start date + step, records.
    if (!readHeader()) {
        close();
        return false;
    }
    id_start_pos_ = std::ftell(file_);
    if (!readIDs()) {
        close();
        return false;
    }
    input_start_pos_ = std::ftell(file_);
    if (!readVariableCodes()) {
        close();
        return false;
    }
    output_start_pos_ = std::ftell(file_);

    bytes_per_period_ =
        static_cast<long>(sizeof(double)) +
        static_cast<long>(n_subcatch_) * n_subcatch_vars_ * static_cast<long>(sizeof(float)) +
        static_cast<long>(n_nodes_) * n_node_vars_ * static_cast<long>(sizeof(float)) +
        static_cast<long>(n_links_) * n_link_vars_ * static_cast<long>(sizeof(float)) +
        static_cast<long>(n_system_vars_) * static_cast<long>(sizeof(float));

    live_ = true;
    error_code_ = 0;
    n_periods_ = 0;
    refresh();
    return true;
}

int OutputReader::refresh() {
    if (!file_)
        return -1;
    if (!live_)
        return n_periods_; // finalised: the footer is authoritative

    // Current size. fseek discards stdio's read buffer, so bytes the writer
    // appended since the last call are visible on the next read.
    if (std::fseek(file_, 0, SEEK_END) != 0)
        return n_periods_;
    const long size = std::ftell(file_);
    if (size < 0)
        return n_periods_;

    // Footer arrived? It is exactly 24 bytes after the last whole record and
    // repeats output_start_pos_, so a chance magic inside a record can't
    // masquerade as one.
    constexpr long kFooterBytes = 6 * static_cast<long>(sizeof(int32_t));
    if (size >= output_start_pos_ + kFooterBytes &&
        std::fseek(file_, size - kFooterBytes, SEEK_SET) == 0) {
        int32_t id_pos = 0, input_pos = 0, output_pos = 0;
        int32_t periods = 0, err = 0, magic = 0;
        if (readInt4(id_pos) && readInt4(input_pos) && readInt4(output_pos) && readInt4(periods) &&
            readInt4(err) && readInt4(magic) && magic == MAGIC_NUMBER &&
            static_cast<long>(output_pos) == output_start_pos_ && periods >= 0 &&
            periodOffset(periods) + directoryBytes(periodOffset(periods)) + kFooterBytes == size) {
            n_periods_ = static_cast<int>(periods);
            readDirectory(size - kFooterBytes);
            error_code_ = static_cast<int>(err);
            live_ = false;
            return n_periods_;
        }
    }

    // Still being written: count whole records. A partially flushed last
    // record is simply not counted yet. A long directory is not periods: it
    // starts with its tag, so the count stops there.
    const long avail = size - output_start_pos_;
    const int known = n_periods_;
    n_periods_ =
        (bytes_per_period_ > 0 && avail > 0) ? static_cast<int>(avail / bytes_per_period_) : 0;
    for (int p = known; n_system_vars_ > SYSTEM_RESULTS && p < n_periods_; ++p)
        if (directoryBytes(periodOffset(p)) > 0)
            n_periods_ = p;
    return n_periods_;
}

void OutputReader::close() {
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    subcatch_ids_.clear();
    node_ids_.clear();
    link_ids_.clear();
    pollut_ids_.clear();
    pollut_units_.clear();
    columns_.clear();
    n_periods_ = 0;
    live_ = false;
}

// ============================================================================
// Object ID access
// ============================================================================

const char* OutputReader::subcatch_id(int index) const {
    if (index < 0 || index >= n_subcatch_)
        return nullptr;
    return subcatch_ids_[static_cast<std::size_t>(index)].c_str();
}

const char* OutputReader::node_id(int index) const {
    if (index < 0 || index >= n_nodes_)
        return nullptr;
    return node_ids_[static_cast<std::size_t>(index)].c_str();
}

const char* OutputReader::link_id(int index) const {
    if (index < 0 || index >= n_links_)
        return nullptr;
    return link_ids_[static_cast<std::size_t>(index)].c_str();
}

const char* OutputReader::pollut_id(int index) const {
    if (index < 0 || static_cast<std::size_t>(index) >= pollut_ids_.size())
        return nullptr;
    return pollut_ids_[static_cast<std::size_t>(index)].c_str();
}

int OutputReader::pollut_units(int index) const {
    return index >= 0 && static_cast<size_t>(index) < pollut_units_.size()
               ? pollut_units_[static_cast<size_t>(index)]
               : -1;
}

// ============================================================================
// Per-period results (all objects, one variable, one period)
// ============================================================================

int OutputReader::subcatchColumn(int code) const {
    if (code < 0)
        return -1;
    for (std::size_t i = 0; i < subcatch_codes_.size(); ++i)
        if (subcatch_codes_[i] == code)
            return int(i);
    return -1;
}
int OutputReader::nodeColumn(int code) const {
    // The columns every file has are at their codes; an optional one is found by its code.
    if (code < SWMM_OUT_NODE_RDII_INFLOW)
        return code < std::min(n_node_vars_, 6 + n_polluts_) ? code : -1;
    const auto at = std::find(node_codes_.begin(), node_codes_.end(), code);
    return at == node_codes_.end() ? -1 : static_cast<int>(at - node_codes_.begin());
}

bool OutputReader::get_subcatch_result(int period, int var, float* values) const {
    var = subcatchColumn(var);
    if (!file_ || !values)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;
    if (var < 0 || var >= n_subcatch_vars_)
        return false;

    for (int j = 0; j < n_subcatch_; ++j) {
        if (!seekToVar(period, 0, j, var))
            return false;
        if (!readReal4(values[j]))
            return false;
    }
    return true;
}

bool OutputReader::get_node_result(int period, int var, float* values) const {
    var = nodeColumn(var);
    if (!file_ || !values)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;
    if (var < 0 || var >= n_node_vars_)
        return false;

    for (int j = 0; j < n_nodes_; ++j) {
        if (!seekToVar(period, 1, j, var))
            return false;
        if (!readReal4(values[j]))
            return false;
    }
    return true;
}

bool OutputReader::get_link_result(int period, int var, float* values) const {
    if (!file_ || !values)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;
    if (var < 0 || var >= n_link_vars_)
        return false;

    for (int j = 0; j < n_links_; ++j) {
        if (!seekToVar(period, 2, j, var))
            return false;
        if (!readReal4(values[j]))
            return false;
    }
    return true;
}

bool OutputReader::get_system_result(int period, int var, float* value) const {
    if (!file_ || !value)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;
    if (var < 0 || var >= n_system_vars_)
        return false;

    if (!seekToVar(period, 3, 0, var))
        return false;
    return readReal4(*value);
}

bool OutputReader::get_column_result(int period, float* values) const {
    if (!file_ || !values || period < 0 || period >= n_periods_ || columns_.empty())
        return false;
    return seekToVar(period, 3, 0, SYSTEM_RESULTS) &&
           std::fread(values, sizeof(float), columns_.size(), file_) == columns_.size();
}

bool OutputReader::readResultBlock(int period, int objectType, int count, int variables,
                                   std::vector<float>& values) const {
    if (!file_ || period < 0 || period >= n_periods_ || count < 0 || variables <= 0)
        return false;
    const auto objects = static_cast<std::size_t>(count);
    const auto stride = static_cast<std::size_t>(variables);
    if (objects > values.max_size() / stride)
        return false;
    values.resize(objects * stride);
    if (values.empty())
        return true;
    return seekToVar(period, objectType, 0, 0) &&
           std::fread(values.data(), sizeof(float), values.size(), file_) == values.size();
}

bool OutputReader::get_node_block(int period, std::vector<float>& values) const {
    return readResultBlock(period, 1, n_nodes_, n_node_vars_, values);
}

bool OutputReader::get_link_block(int period, std::vector<float>& values) const {
    return readResultBlock(period, 2, n_links_, n_link_vars_, values);
}

// ============================================================================
// Time series (one object, one variable, period range)
// ============================================================================

bool OutputReader::get_subcatch_series(int obj_idx, int var, int start_period, int end_period,
                                       float* values) const {
    var = subcatchColumn(var);
    if (!file_ || !values)
        return false;
    if (obj_idx < 0 || obj_idx >= n_subcatch_)
        return false;
    if (var < 0 || var >= n_subcatch_vars_)
        return false;
    if (start_period < 0 || end_period >= n_periods_ || start_period > end_period)
        return false;

    for (int p = start_period; p <= end_period; ++p) {
        if (!seekToVar(p, 0, obj_idx, var))
            return false;
        if (!readReal4(values[p - start_period]))
            return false;
    }
    return true;
}

bool OutputReader::get_node_series(int obj_idx, int var, int start_period, int end_period,
                                   float* values) const {
    var = nodeColumn(var);
    if (!file_ || !values)
        return false;
    if (obj_idx < 0 || obj_idx >= n_nodes_)
        return false;
    if (var < 0 || var >= n_node_vars_)
        return false;
    if (start_period < 0 || end_period >= n_periods_ || start_period > end_period)
        return false;

    for (int p = start_period; p <= end_period; ++p) {
        if (!seekToVar(p, 1, obj_idx, var))
            return false;
        if (!readReal4(values[p - start_period]))
            return false;
    }
    return true;
}

bool OutputReader::get_link_series(int obj_idx, int var, int start_period, int end_period,
                                   float* values) const {
    if (!file_ || !values)
        return false;
    if (obj_idx < 0 || obj_idx >= n_links_)
        return false;
    if (var < 0 || var >= n_link_vars_)
        return false;
    if (start_period < 0 || end_period >= n_periods_ || start_period > end_period)
        return false;

    for (int p = start_period; p <= end_period; ++p) {
        if (!seekToVar(p, 2, obj_idx, var))
            return false;
        if (!readReal4(values[p - start_period]))
            return false;
    }
    return true;
}

bool OutputReader::get_system_series(int var, int start_period, int end_period,
                                     float* values) const {
    if (!file_ || !values)
        return false;
    if (var < 0 || var >= n_system_vars_)
        return false;
    if (start_period < 0 || end_period >= n_periods_ || start_period > end_period)
        return false;

    for (int p = start_period; p <= end_period; ++p) {
        if (!seekToVar(p, 3, 0, var))
            return false;
        if (!readReal4(values[p - start_period]))
            return false;
    }
    return true;
}

// ============================================================================
// Per-object all-variables at one period
// ============================================================================

bool OutputReader::get_subcatch_attribute(int obj_idx, int period, float* values,
                                          int* count) const {
    if (!file_ || !values)
        return false;
    if (obj_idx < 0 || obj_idx >= n_subcatch_)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;

    if (!seekToVar(period, 0, obj_idx, 0))
        return false;
    // Preserve the legacy caller allocation (8 + pollutant count). Optional
    // process fields are accessed by code through the series/result APIs.
    const int legacy = std::min(n_subcatch_vars_, 8 + n_polluts_);
    for (int v = 0; v < legacy; ++v) {
        if (!readReal4(values[v]))
            return false;
    }
    if (count)
        *count = legacy;
    return true;
}

bool OutputReader::get_node_attribute(int obj_idx, int period, float* values, int* count) const {
    if (!file_ || !values)
        return false;
    if (obj_idx < 0 || obj_idx >= n_nodes_)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;

    if (!seekToVar(period, 1, obj_idx, 0))
        return false;
    // As for subcatchments: an optional column is read by its code.
    const int legacy = std::min(n_node_vars_, 6 + n_polluts_);
    for (int v = 0; v < legacy; ++v) {
        if (!readReal4(values[v]))
            return false;
    }
    if (count)
        *count = legacy;
    return true;
}

bool OutputReader::get_link_attribute(int obj_idx, int period, float* values, int* count) const {
    if (!file_ || !values)
        return false;
    if (obj_idx < 0 || obj_idx >= n_links_)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;

    if (!seekToVar(period, 2, obj_idx, 0))
        return false;
    for (int v = 0; v < n_link_vars_; ++v) {
        if (!readReal4(values[v]))
            return false;
    }
    if (count)
        *count = n_link_vars_;
    return true;
}

// ============================================================================
// Period time
// ============================================================================

bool OutputReader::get_period_time(int period, double* time) const {
    if (!file_ || !time)
        return false;
    if (period < 0 || period >= n_periods_)
        return false;

    long offset = periodOffset(period);
    if (std::fseek(file_, offset, SEEK_SET) != 0)
        return false;
    return readReal8(*time);
}

double OutputReader::reportStepSeconds() const {
    // The header stores the step as whole seconds, so a 0.5 s step reads 0
    // there. The saved period dates carry the true spacing.
    double t0 = 0.0, t1 = 0.0;
    if (n_periods_ < 2 || !get_period_time(0, &t0) || !get_period_time(1, &t1))
        return static_cast<double>(report_step_);
    // A date resolves to about a microsecond: a spacing within 2 us of a
    // whole millisecond is that millisecond.
    long long us = std::llround((t1 - t0) * (constants::SEC_PER_DAY * 1.0e6)); // days -> us
    const long long ms = std::llround(static_cast<double>(us) / 1000.0);
    if (std::llabs(us - ms * 1000) <= 2)
        us = ms * 1000;
    return static_cast<double>(us) / 1.0e6;
}

// ============================================================================
// Internal: Footer, Header, IDs, Variable Codes
// ============================================================================

bool OutputReader::readFooter() {
    // Footer is the last 6 × sizeof(int32_t) bytes of the file
    if (std::fseek(file_, -6 * static_cast<long>(sizeof(int32_t)), SEEK_END) != 0)
        return false;

    int32_t id_pos = 0, input_pos = 0, output_pos = 0;
    int32_t periods = 0, err = 0, magic = 0;

    if (!readInt4(id_pos))
        return false;
    if (!readInt4(input_pos))
        return false;
    if (!readInt4(output_pos))
        return false;
    if (!readInt4(periods))
        return false;
    if (!readInt4(err))
        return false;
    if (!readInt4(magic))
        return false;

    if (magic != MAGIC_NUMBER)
        return false;

    id_start_pos_ = static_cast<long>(id_pos);
    input_start_pos_ = static_cast<long>(input_pos);
    output_start_pos_ = static_cast<long>(output_pos);
    n_periods_ = static_cast<int>(periods);
    error_code_ = static_cast<int>(err);

    return true;
}

bool OutputReader::readHeader() {
    if (std::fseek(file_, 0, SEEK_SET) != 0)
        return false;

    int32_t magic = 0, ver = 0, fu = 0;
    int32_t ns = 0, nn = 0, nl = 0, np = 0;

    if (!readInt4(magic))
        return false;
    if (magic != MAGIC_NUMBER)
        return false;

    if (!readInt4(ver))
        return false;
    if (!readInt4(fu))
        return false;
    if (!readInt4(ns))
        return false;
    if (!readInt4(nn))
        return false;
    if (!readInt4(nl))
        return false;
    if (!readInt4(np))
        return false;

    version_ = static_cast<int>(ver);
    flow_units_ = static_cast<int>(fu);
    n_subcatch_ = static_cast<int>(ns);
    n_nodes_ = static_cast<int>(nn);
    n_links_ = static_cast<int>(nl);
    n_polluts_ = static_cast<int>(np);

    return true;
}

bool OutputReader::readIDs() {
    // ID section starts at id_start_pos_ (which is right after the 7-int header)
    if (std::fseek(file_, id_start_pos_, SEEK_SET) != 0)
        return false;

    auto readIDList = [this](int count, std::vector<std::string>& ids) -> bool {
        ids.resize(static_cast<std::size_t>(count));
        for (int j = 0; j < count; ++j) {
            int32_t len = 0;
            if (!readInt4(len))
                return false;
            if (len < 0 || len > 1024)
                return false; // sanity check
            std::string id(static_cast<std::size_t>(len), '\0');
            if (len > 0) {
                if (std::fread(&id[0], 1, static_cast<std::size_t>(len), file_) !=
                    static_cast<std::size_t>(len))
                    return false;
            }
            ids[static_cast<std::size_t>(j)] = std::move(id);
        }
        return true;
    };

    if (!readIDList(n_subcatch_, subcatch_ids_))
        return false;
    if (!readIDList(n_nodes_, node_ids_))
        return false;
    if (!readIDList(n_links_, link_ids_))
        return false;
    // The species (pollutant) ID list — emitted by the writer immediately
    // after the link IDs since the format's inception, but never read.
    if (!readIDList(n_polluts_, pollut_ids_))
        return false;
    pollut_units_.resize(static_cast<size_t>(n_polluts_));
    for (int& units : pollut_units_) {
        int32_t code;
        if (!readInt4(code))
            return false;
        units = code;
    }

    return true;
}

bool OutputReader::readVariableCodes() {
    // We need to skip from the current position (after IDs) past the input
    // section to read variable codes. The input section starts at input_start_pos_.
    // After input data comes variable codes, then report metadata.

    // Seek to input_start_pos_ to skip over it
    if (std::fseek(file_, input_start_pos_, SEEK_SET) != 0)
        return false;

    // Skip subcatchment input properties: count(4) + codes(count*4) + data(n_subcatch*count*4)
    {
        int32_t n_props = 0;
        if (!readInt4(n_props))
            return false;
        // Skip property codes + per-subcatch data
        // Each subcatch has: 1 float for area (per prop)
        long skip = static_cast<long>(n_props) * static_cast<long>(sizeof(int32_t)) // codes
                    + static_cast<long>(n_subcatch_) * (static_cast<long>(sizeof(float)) *
                                                        1); // area per subcatch × 1 prop listed
        // The following seek uses the fixed writer layout: one subcatch area,
        // node type/invert/depth and link type/four geometry values per object.
        // General property-list layouts are not interpreted by this reader.
        (void)skip; // discard the incremental computation
    }

    // Better approach: compute total input section size and seek past it
    long input_size =
        // Subcatch input: count(4) + codes(1×4) + data(n_subcatch × 1 × 4)
        4 + 1 * 4 +
        static_cast<long>(n_subcatch_) * 4
        // Node input: count(4) + codes(3×4) + data(n_nodes × (4+4+4))
        + 4 + 3 * 4 +
        static_cast<long>(n_nodes_) * 12
        // Link input: count(4) + codes(5×4) + data(n_links × (4+4+4+4+4))
        + 4 + 5 * 4 + static_cast<long>(n_links_) * 20;

    if (std::fseek(file_, input_start_pos_ + input_size, SEEK_SET) != 0)
        return false;

    // Now read variable code counts (skip the actual codes themselves)
    {
        int32_t nv = 0;
        // Subcatch vars
        if (!readInt4(nv))
            return false;
        if (nv < 0 || nv > 1000000)
            return false;
        n_subcatch_vars_ = static_cast<int>(nv);
        subcatch_codes_.resize(nv);
        for (auto& code : subcatch_codes_) {
            int32_t v;
            if (!readInt4(v))
                return false;
            code = v;
        }

        // Node vars
        if (!readInt4(nv))
            return false;
        if (nv < 0 || nv > 1000000)
            return false;
        n_node_vars_ = static_cast<int>(nv);
        node_codes_.resize(static_cast<std::size_t>(nv));
        for (auto& code : node_codes_) {
            int32_t v;
            if (!readInt4(v))
                return false;
            code = v;
        }

        // Link vars
        if (!readInt4(nv))
            return false;
        n_link_vars_ = static_cast<int>(nv);
        if (std::fseek(file_, static_cast<long>(nv) * static_cast<long>(sizeof(int32_t)),
                       SEEK_CUR) != 0)
            return false;

        // System vars
        if (!readInt4(nv))
            return false;
        n_system_vars_ = static_cast<int>(nv);
        if (std::fseek(file_, static_cast<long>(nv) * static_cast<long>(sizeof(int32_t)),
                       SEEK_CUR) != 0)
            return false;
    }

    // Read report metadata
    if (!readReal8(start_date_))
        return false;
    {
        int32_t rs = 0;
        if (!readInt4(rs))
            return false;
        report_step_ = static_cast<int>(rs);
    }

    return true;
}

// ============================================================================
// Seek helpers
// ============================================================================

long OutputReader::periodOffset(int period) const {
    return output_start_pos_ + static_cast<long>(period) * bytes_per_period_;
}

bool OutputReader::seekToVar(int period, int obj_type, int obj_idx, int var) const {
    // Start of period record
    long offset = periodOffset(period);

    // Skip date (8 bytes)
    offset += static_cast<long>(sizeof(double));

    // Navigate to the right object type block
    switch (obj_type) {
    case 0: // subcatchment
        // Offset into subcatch block: obj_idx * n_subcatch_vars + var
        offset += (static_cast<long>(obj_idx) * n_subcatch_vars_ + var) *
                  static_cast<long>(sizeof(float));
        break;

    case 1: // node
        // Skip entire subcatch block
        offset +=
            static_cast<long>(n_subcatch_) * n_subcatch_vars_ * static_cast<long>(sizeof(float));
        // Offset into node block
        offset +=
            (static_cast<long>(obj_idx) * n_node_vars_ + var) * static_cast<long>(sizeof(float));
        break;

    case 2: // link
        // Skip subcatch + node blocks
        offset +=
            static_cast<long>(n_subcatch_) * n_subcatch_vars_ * static_cast<long>(sizeof(float));
        offset += static_cast<long>(n_nodes_) * n_node_vars_ * static_cast<long>(sizeof(float));
        // Offset into link block
        offset +=
            (static_cast<long>(obj_idx) * n_link_vars_ + var) * static_cast<long>(sizeof(float));
        break;

    case 3: // system
        // Skip subcatch + node + link blocks
        offset +=
            static_cast<long>(n_subcatch_) * n_subcatch_vars_ * static_cast<long>(sizeof(float));
        offset += static_cast<long>(n_nodes_) * n_node_vars_ * static_cast<long>(sizeof(float));
        offset += static_cast<long>(n_links_) * n_link_vars_ * static_cast<long>(sizeof(float));
        // Offset into system block
        offset += static_cast<long>(var) * static_cast<long>(sizeof(float));
        break;

    default:
        return false;
    }

    return std::fseek(file_, offset, SEEK_SET) == 0;
}

// ============================================================================
// Binary read helpers
// ============================================================================

bool OutputReader::readInt4(int32_t& value) const {
    return std::fread(&value, sizeof(int32_t), 1, file_) == 1;
}

bool OutputReader::readReal4(float& value) const {
    return std::fread(&value, sizeof(float), 1, file_) == 1;
}

bool OutputReader::readReal8(double& value) const {
    return std::fread(&value, sizeof(double), 1, file_) == 1;
}

// ----------------------------------------------------------------------------
// Slice QA-01 — per-node summary statistics (computed on-demand)
// ----------------------------------------------------------------------------
//
// All four aggregators walk the node's full period range via
// get_node_series(). For a typical project (a few thousand periods) the
// cost is sub-millisecond — well below the human-perceptible threshold
// for an attribute-panel refresh. The same shape is reused across the
// four functions because the math collapses to a single fold; pulling
// it into a helper would obscure the variable selection and unit
// conventions documented per-function in the header.
//
// Var indices (from openswmm_output.h SWMM_OutNodeVar):
//   SWMM_OUT_NODE_DEPTH    = 0
//   SWMM_OUT_NODE_OVERFLOW = 5
//
// Hard-coded here to keep this TU free of a header coupling — the .out
// format's variable ordering is part of the binary contract and only
// changes with a file-format version bump.

namespace {
constexpr int kNodeVarDepth = 0;
constexpr int kNodeVarOverflow = 5;
} // anonymous

bool OutputReader::get_node_stat_max_depth(int node_idx, double* value) const {
    if (!value || !is_open())
        return false;
    if (node_idx < 0 || node_idx >= n_nodes_)
        return false;
    if (n_periods_ <= 0) {
        *value = 0.0;
        return true;
    }

    std::vector<float> series(static_cast<size_t>(n_periods_));
    if (!get_node_series(node_idx, kNodeVarDepth, 0, n_periods_ - 1, series.data()))
        return false;

    double maxV = static_cast<double>(series[0]);
    for (size_t i = 1; i < series.size(); ++i) {
        if (series[i] > maxV)
            maxV = static_cast<double>(series[i]);
    }
    *value = maxV;
    return true;
}

bool OutputReader::get_node_stat_max_overflow(int node_idx, double* value) const {
    if (!value || !is_open())
        return false;
    if (node_idx < 0 || node_idx >= n_nodes_)
        return false;
    if (n_periods_ <= 0) {
        *value = 0.0;
        return true;
    }

    std::vector<float> series(static_cast<size_t>(n_periods_));
    if (!get_node_series(node_idx, kNodeVarOverflow, 0, n_periods_ - 1, series.data()))
        return false;

    double maxV = static_cast<double>(series[0]);
    for (size_t i = 1; i < series.size(); ++i) {
        if (series[i] > maxV)
            maxV = static_cast<double>(series[i]);
    }
    *value = maxV;
    return true;
}

bool OutputReader::get_node_stat_vol_flooded(int node_idx, double* value) const {
    if (!value || !is_open())
        return false;
    if (node_idx < 0 || node_idx >= n_nodes_)
        return false;
    if (n_periods_ <= 0) {
        *value = 0.0;
        return true;
    }

    std::vector<float> overflow(static_cast<size_t>(n_periods_));
    if (!get_node_series(node_idx, kNodeVarOverflow, 0, n_periods_ - 1, overflow.data()))
        return false;

    // Sum overflow * report_step over periods with positive overflow.
    // The legacy engine accumulates this at routing-step resolution
    // (`NodeStats[j].volFlooded += Node[j].overflow * tStep` in
    // stats.c:554); we accumulate at report-step resolution because
    // that's the only granularity the .out file preserves.
    const double dt = reportStepSeconds();
    double total = 0.0;
    for (float v : overflow) {
        if (v > 0.0f)
            total += static_cast<double>(v) * dt;
    }
    *value = total;
    return true;
}

bool OutputReader::get_node_stat_time_flooded(int node_idx, double* value) const {
    if (!value || !is_open())
        return false;
    if (node_idx < 0 || node_idx >= n_nodes_)
        return false;
    if (n_periods_ <= 0) {
        *value = 0.0;
        return true;
    }

    std::vector<float> overflow(static_cast<size_t>(n_periods_));
    if (!get_node_series(node_idx, kNodeVarOverflow, 0, n_periods_ - 1, overflow.data()))
        return false;

    // Count positive-overflow periods, multiply by report_step (seconds).
    // Matches `swmm_node_get_stat_time_flooded` units (seconds);
    // statsrpt.c:468 divides by 3600 for the display-only "hours"
    // column. Counts a full report step even when overflow happened
    // only in part of it — same first-order approximation as the
    // legacy engine when run with a coarse report step.
    long count = 0;
    for (float v : overflow) {
        if (v > 0.0f)
            ++count;
    }
    *value = static_cast<double>(count) * reportStepSeconds();
    return true;
}

} /* namespace openswmm */
