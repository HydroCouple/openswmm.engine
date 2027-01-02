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
 * @file      Hdf5History.cpp
 * @brief     The scenario history an HDF5 model carries, as the bytes of its database.
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Hdf5History.hpp"
#include "Hdf5Util.hpp"

#include "core/AtomicOutputFile.hpp"
#include "core/FileIO.hpp"
#include "core/restart/Sha256.hpp"

#include <filesystem>
#include <stdexcept>
#include <vector>

namespace openswmm::h5io {

namespace {

constexpr const char* kGroup = "history";

bool has_history(hid_t file) {
    return H5Lexists(file, kGroup, H5P_DEFAULT) > 0;
}

} // namespace

bool holds_model(const std::string& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(io::utf8_path(path), ec) || H5Fis_hdf5(path.c_str()) <= 0)
        return false;
    Handle file(H5Fopen(path.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT), Handle::Kind::File);
    return file && H5Lexists(file.get(), "native_input", H5P_DEFAULT) > 0;
}

std::string model_fingerprint(const std::string& path) {
    Handle file(H5Fopen(path.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT), Handle::Kind::File);
    std::string all;
    const auto add = [&all](const std::string& part) {
        all += std::to_string(part.size()) + ':' + part;
    };
    const auto column = [&](hid_t group, const char* name) {
        std::vector<std::string> values;
        if (H5Lexists(group, name, H5P_DEFAULT) > 0 && !read_column(group, name, values))
            throw std::runtime_error("Cannot read the HDF5 model " + path);
        add(std::to_string(values.size()));
        for (const auto& value : values)
            add(value);
        return values.size();
    };
    if (!file || column(file.get(), "native_input") != 1)
        throw std::runtime_error("Cannot read the HDF5 model " + path);
    column(file.get(), "component_ids");
    column(file.get(), "component_configurations");
    if (H5Lexists(file.get(), "external_inputs", H5P_DEFAULT) > 0) {
        Handle group = open_group(file.get(), "external_inputs");
        if (!group)
            throw std::runtime_error("Cannot read the HDF5 model " + path);
        const std::size_t files = column(group.get(), "file_names");
        column(group.get(), "ref_keys");
        column(group.get(), "ref_paths");
        for (std::size_t i = 0; i < files; ++i) {
            std::string bytes;
            if (!read_bytes(group.get(), "file_" + std::to_string(i), bytes))
                throw std::runtime_error("Cannot read the HDF5 model " + path);
            add(restart::sha256Hex(bytes));
        }
    }
    return restart::sha256Hex(all);
}

History read_history(const std::string& path) {
    Handle file(H5Fopen(path.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT), Handle::Kind::File);
    if (!file)
        throw std::runtime_error("Cannot read the HDF5 model " + path);
    History out;
    if (!has_history(file.get()))
        return out;
    Handle group = open_group(file.get(), kGroup);
    std::string version;
    if (!group || !read_attr(group.get(), "schema_version", version))
        throw std::runtime_error("The history in " + path + " is not readable");
    if (!same_major(version, kHistoryVersion))
        throw std::runtime_error("The history in " + path + " has format " + version +
                                 "; this engine reads " + kHistoryVersion + ".");
    if (!read_attr(group.get(), "model_hash", out.model_hash) ||
        !read_bytes(group.get(), "store", out.store))
        throw std::runtime_error("The history in " + path + " is not readable");
    return out;
}

bool carry_history(const std::string& from, std::int64_t to) {
    std::error_code ec;
    if (!std::filesystem::exists(io::utf8_path(from), ec) || H5Fis_hdf5(from.c_str()) <= 0)
        return true;
    Handle file(H5Fopen(from.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT), Handle::Kind::File);
    if (!file)
        return false;
    return !has_history(file.get()) ||
           H5Ocopy(file.get(), kGroup, to, kGroup, H5P_DEFAULT, H5P_DEFAULT) >= 0;
}

void write_history(const std::string& path, const History& history) {
    const auto fail = [&path](const std::string& why) {
        throw std::runtime_error("Cannot store the history in " + path + ": " + why);
    };
    io::AtomicOutputFile output(io::utf8_path(path), true);
    const auto staging = output.externalWriterPath();
    if (staging.empty())
        fail(output.error());
    std::error_code ec;
    std::filesystem::copy_file(io::utf8_path(path), staging,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        fail(ec.message());
    {
        Handle file(H5Fopen(io::path_utf8(staging).c_str(), H5F_ACC_RDWR, H5P_DEFAULT),
                    Handle::Kind::File);
        if (!file)
            fail("the file cannot be opened");
        // The space of the old store is used again by the new one, written before the file closes.
        if (has_history(file.get()) && H5Ldelete(file.get(), kGroup, H5P_DEFAULT) < 0)
            fail("the old history cannot be replaced");
        if (!history.store.empty()) {
            Handle group = make_group(file.get(), kGroup);
            if (!group ||
                !write_attr(group.get(), "schema_version", std::string(kHistoryVersion)) ||
                !write_attr(group.get(), "model_hash", history.model_hash) ||
                !write_bytes(group.get(), "store", history.store))
                fail("the history cannot be written");
        }
        if (H5Fflush(file.get(), H5F_SCOPE_GLOBAL) < 0)
            fail("the file cannot be written");
    }
    if (!output.commit())
        fail(output.error());
}

} // namespace openswmm::h5io
