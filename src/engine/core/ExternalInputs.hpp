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
 * @file      ExternalInputs.hpp
 * @brief     The files a model reads, carried inside a model container.
 *
 * @details A GeoPackage or HDF5 model holds a copy of every file the model reads (rain, time
 *          series, climate, meteorology, interface and hot start files, restart sources and
 *          initial-quality files), so the container alone opens the same model anywhere. Files
 *          the model writes are not copied; they keep their names relative to the container.
 *
 *          collect() reads each referenced file once, however many objects name it. restore()
 *          writes the copies into a folder beside the container and points every reference at
 *          its copy. A reader calls it after parsing the model and before the engine resolves
 *          file paths, so every consumer opens the copy.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once

#include "AtomicOutputFile.hpp"
#include "FileIO.hpp"
#include "PathResolver.hpp"
#include "SimulationContext.hpp"
#include "../2d/gw/GwTransportData.hpp"
#include "../input/MultiColumnSeriesFile.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace openswmm::external_inputs {

/// One copied input file.
struct File {
    std::string name;  ///< The original file name without its folder; names the restored copy.
    std::string bytes; ///< The file's content.
};

/// One model reference to an input file.
struct Reference {
    std::string key;    ///< The referring slot, e.g. "gage/RG1" or "timeseries/TS1".
    int file = -1;      ///< Index into Bundle::files; -1 when the file did not exist.
    std::string column; ///< A time series' `:column` selector, without the colon.
    /// For a file that did not exist (file == -1): its path relative to the container's folder
    /// (absolute when it cannot be relative), as the .inp writer would name it.
    std::string path;
};

/// Every input file of a model and the references to them.
struct Bundle {
    std::vector<File> files;
    std::vector<Reference> refs;
    /// One message per referenced file that did not exist, so was not copied.
    std::vector<std::string> missing;
};

/**
 * @brief Visit the model's input-file slots.
 *
 * Output slots (SAVE files, [RESTART] RECORD_FILE, LID reports, 2D results) are not visited.
 * The visitor receives (key, slot, what) where slot is a FilePathPair or a std::string path and
 * what names the referring object for messages.
 *
 * @tparam Ctx SimulationContext or const SimulationContext.
 * @param[in,out] ctx Model whose slots are visited.
 * @param[in] every False visits the slots the model reads (set, and in USE mode); true visits
 *     every slot that could hold an input, for binding restored copies into a model whose
 *     container kept only the copies.
 * @param[in] visit Called once per slot.
 */
template <class Ctx, class Visit> void forEachSlot(Ctx& ctx, bool every, Visit&& visit) {
    auto& files = ctx.files;
    const auto reads = [every](FileMode mode, const FilePathPair& slot) {
        return every || (mode == FileMode::USE && !slot.empty());
    };
    if (reads(files.rainfall_mode, files.rainfall_path))
        visit("files/RAINFALL", files.rainfall_path, std::string("[FILES] USE RAINFALL"));
    if (reads(files.runoff_mode, files.runoff_path))
        visit("files/RUNOFF", files.runoff_path, std::string("[FILES] USE RUNOFF"));
    if (reads(files.rdii_mode, files.rdii_path))
        visit("files/RDII", files.rdii_path, std::string("[FILES] USE RDII"));
    if (reads(FileMode::USE, files.inflows_path))
        visit("files/INFLOWS", files.inflows_path, std::string("[FILES] USE INFLOWS"));
    if (reads(FileMode::USE, files.hotstart_use_path))
        visit("files/HOTSTART", files.hotstart_use_path, std::string("[FILES] USE HOTSTART"));
    if (reads(FileMode::USE, ctx.restart.source_file))
        visit("restart/SOURCE_FILE", ctx.restart.source_file, std::string("[RESTART] SOURCE_FILE"));
    if (reads(FileMode::USE, ctx.options.temp_file))
        visit("temperature/FILE", ctx.options.temp_file, std::string("[TEMPERATURE] FILE"));
    if (reads(FileMode::USE, ctx.snowpacks.config.met_file))
        visit("snow/MET_FILE", ctx.snowpacks.config.met_file, std::string("MET_FILE"));
    for (int g = 0; g < ctx.gage_names.size(); ++g) {
        const auto u = static_cast<std::size_t>(g);
        if (u >= ctx.gages.source.size() || ctx.gages.source[u] != RainSource::FILE_RAIN)
            continue;
        if constexpr (!std::is_const_v<Ctx>)
            if (every && ctx.gages.file_path.size() <= u)
                ctx.gages.file_path.resize(u + 1);
        if (u < ctx.gages.file_path.size() && reads(FileMode::USE, ctx.gages.file_path[u]))
            visit("gage/" + ctx.gage_names.name_of(g), ctx.gages.file_path[u],
                  "rain gage " + ctx.gage_names.name_of(g));
    }
    for (auto& table : ctx.tables.tables)
        if (table.type == TableType::TIMESERIES && reads(FileMode::USE, table.file_path))
            visit("timeseries/" + table.id, table.file_path, "time series " + table.id);
    if (every || !ctx.initial_quality.file.empty())
        visit("initial_quality/FILE", ctx.initial_quality.file,
              std::string("[INITIAL_QUALITY] FILE"));
    if (ctx.twod_io.gw && (every || !ctx.twod_io.gw->initial_quality_file.empty()))
        visit("gw_initial_quality/FILE", ctx.twod_io.gw->initial_quality_file,
              std::string("[GW_INITIAL_QUALITY] FILE"));
}

namespace detail {

/// A slot's token, as written.
inline const std::string& token(const FilePathPair& slot) {
    return slot.original;
}
inline const std::string& token(const std::string& slot) {
    return slot;
}

/// The file a slot reads: its resolved path, or its token resolved against the model's folder.
inline std::string resolved(const FilePathPair& slot, const std::string& folder) {
    return slot.absolute.empty() ? io::resolveRelative(slot.original, folder) : slot.absolute;
}
inline std::string resolved(const std::string& slot, const std::string& folder) {
    return io::resolveRelative(slot, folder);
}

/// Point a slot at a restored copy.
inline void bind(FilePathPair& slot, const std::string& path) {
    slot.original = path;
    slot.absolute = path;
}
inline void bind(std::string& slot, const std::string& path) {
    slot = path;
}

/// Give a slot a path token that the engine resolves against the model's folder.
inline void name(FilePathPair& slot, const std::string& token) {
    slot.original = token;
    slot.absolute.clear();
}
inline void name(std::string& slot, const std::string& token) {
    slot = token;
}

/// The same file, compared by its absolute, normalized path.
inline std::string identity(const std::string& path) {
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(io::utf8_path(path), ec);
    if (ec)
        p = std::filesystem::absolute(io::utf8_path(path), ec).lexically_normal();
    return io::path_utf8(p, true);
}

} // namespace detail

/**
 * @brief Read every input file the model references.
 *
 * A time series' `path:column` token is split; the column travels with the reference. A file
 * referenced by several objects is read once. A reference to the container itself (a restart
 * from runs stored in it) is not copied. A file that does not exist yet (one another run will
 * write, say) is not copied either: its reference keeps the path relative to the container and
 * Bundle::missing names it.
 *
 * @param[in] ctx Model to save.
 * @param[in] container Destination container path.
 * @return The files and references.
 * @throws std::runtime_error when an existing file cannot be read.
 */
inline Bundle collect(const SimulationContext& ctx, const std::string& container) {
    Bundle bundle;
    const std::string folder = io::parentDir(ctx.inp_file_path);
    const std::string self = detail::identity(container);
    const std::string destination = io::parentDir(self);
    std::map<std::string, int> seen;
    forEachSlot(ctx, false, [&](const std::string& key, const auto& slot, const std::string& what) {
        std::string path = detail::resolved(slot, folder);
        std::string column;
        if (key.starts_with("timeseries/")) {
            std::string file;
            if (input::split_series_file_token(path, file, column))
                path = file;
        }
        // Like the run, fall back to the token as written (relative to the working folder) when
        // it does not name a file beside the model.
        std::error_code ec;
        if (!std::filesystem::is_regular_file(io::utf8_path(path), ec)) {
            std::string written = detail::token(slot), file;
            if (key.starts_with("timeseries/") &&
                input::split_series_file_token(written, file, column))
                written = file;
            if (std::filesystem::is_regular_file(io::utf8_path(written), ec))
                path = written;
        }
        const std::string id = detail::identity(path);
        if (id == self)
            return;
        if (!std::filesystem::is_regular_file(io::utf8_path(path), ec)) {
            bundle.missing.push_back("The " + what + " file '" + detail::token(slot) +
                                     "' does not exist (" + path +
                                     "), so the container names it instead of holding a copy.");
            bundle.refs.push_back({key, -1, column, io::makeRelative(id, destination).path});
            return;
        }
        auto found = seen.find(id);
        if (found == seen.end()) {
            std::ifstream in(io::utf8_path(path), std::ios::binary);
            File file;
            file.name = io::path_utf8(io::utf8_path(path).filename());
            if (in)
                file.bytes.assign(std::istreambuf_iterator<char>(in), {});
            if (!in || in.bad())
                throw std::runtime_error("The " + what + " file '" + path +
                                         "' cannot be read, so it cannot be saved with the model.");
            found = seen.emplace(id, static_cast<int>(bundle.files.size())).first;
            bundle.files.push_back(std::move(file));
        }
        bundle.refs.push_back({key, found->second, column, {}});
    });
    return bundle;
}

/**
 * @brief The token a container stores for an input reference whose file it holds a copy of.
 *
 * That is the file's name alone, with a time series' `:column`. A reader binds the reference to
 * the restored copy whatever the token says, so the folder in an authored token, or in the path
 * of a copy another container restored, would only record where the model was read from, and
 * two containers of one model would differ (#346).
 *
 * @param[in] key The referring slot, as forEachSlot() names it.
 * @param[in] slot The slot.
 * @param[in] folder The model's folder, which a relative token resolves against.
 * @param[in] container Destination container path.
 * @return The name to store; empty when the file does not exist or is the container itself, so
 *     the reference keeps its path.
 */
template <class Slot>
std::string storedToken(const std::string& key, const Slot& slot, const std::string& folder,
                        const std::string& container) {
    std::string path = detail::resolved(slot, folder), column, file;
    const bool series = key.starts_with("timeseries/");
    if (series && input::split_series_file_token(path, file, column))
        path = file;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(io::utf8_path(path), ec)) {
        // The fallback collect() takes: the token as written, against the working folder.
        std::string written = detail::token(slot);
        if (series && input::split_series_file_token(written, file, column))
            written = file;
        if (!std::filesystem::is_regular_file(io::utf8_path(written), ec))
            return {};
        path = written;
    }
    if (detail::identity(path) == detail::identity(container))
        return {};
    return io::path_utf8(io::utf8_path(path).filename()) + (column.empty() ? "" : ":" + column);
}

/**
 * @brief Whether a container will hold a copy of any file the model reads.
 * @param[in] ctx Model to save.
 * @param[in] container Destination container path.
 */
inline bool holdsFiles(const SimulationContext& ctx, const std::string& container) {
    const std::string folder = io::parentDir(ctx.inp_file_path);
    bool any = false;
    forEachSlot(ctx, false, [&](const std::string& key, const auto& slot, const std::string&) {
        any |= !storedToken(key, slot, folder, container).empty();
    });
    return any;
}

/**
 * @brief Make the .inp text writer name each file a container holds by its stored token.
 *
 * Binds every such reference to that name in the container's own folder: the writer names a
 * path relative to its destination, which for a container's text is that folder.
 *
 * @param[in,out] ctx A private copy of the model to save; the 2D groundwater data it points at
 *     must be its own.
 * @param[in] container Destination container path.
 */
inline void nameStoredFiles(SimulationContext& ctx, const std::string& container) {
    const std::string folder = io::parentDir(ctx.inp_file_path);
    const auto beside = io::utf8_path(io::parentDir(detail::identity(container)));
    forEachSlot(ctx, false, [&](const std::string& key, auto& slot, const std::string&) {
        const std::string stored = storedToken(key, slot, folder, container);
        if (!stored.empty())
            detail::bind(slot, io::path_utf8(beside / io::utf8_path(stored)));
    });
}

/**
 * @brief The model a container's stored .inp text is written from.
 *
 * The model itself when the container holds none of its files; otherwise a private copy (with
 * its own 2D groundwater data, which a copy shares by pointer) on which nameStoredFiles() has
 * named each held file by its file name.
 */
class StoredModel {
public:
    /**
     * @param[in] ctx Model to save; must outlive this object.
     * @param[in] container Destination container path.
     */
    StoredModel(const SimulationContext& ctx, const std::string& container) : source_(ctx) {
        if (!holdsFiles(ctx, container))
            return;
        named_ = std::make_unique<SimulationContext>(ctx);
        if (named_->twod_io.gw) {
            gw_ = *named_->twod_io.gw;
            named_->twod_io.gw = &*gw_;
        }
        nameStoredFiles(*named_, container);
    }

    /// The model to write the text from.
    [[nodiscard]] const SimulationContext& model() const noexcept {
        return named_ ? *named_ : source_;
    }

private:
    const SimulationContext& source_;
    std::unique_ptr<SimulationContext> named_;
    std::optional<twoD::GwTransportData> gw_;
};

/**
 * @brief Write the copied files into a folder and point the model's references at them.
 *
 * The folder is recorded in SimulationContext::container_inputs_dir, so the .inp writer can copy
 * the files beside a new .inp.
 *
 * A reference to a file that was not copied gets its stored path back. Each file keeps its
 * original name; a second file with a name already used gets its index as
 * a prefix. A time series named by a reference but not yet in the model is added, because a
 * container may keep only the file of a file-backed series.
 *
 * @param[in,out] ctx Model just read from the container.
 * @param[in] bundle Files and references read from the container.
 * @param[in] folder Folder for the copies; created when missing.
 * @throws std::runtime_error when a copy cannot be written.
 */
inline void restore(SimulationContext& ctx, const Bundle& bundle,
                    const std::filesystem::path& folder) {
    if (bundle.refs.empty())
        return;
    if (!bundle.files.empty())
        std::filesystem::create_directories(folder);
    std::vector<std::string> paths;
    std::set<std::string> used;
    for (std::size_t i = 0; i < bundle.files.size(); ++i) {
        std::string name = bundle.files[i].name.empty() ? "input" : bundle.files[i].name;
        if (!used.insert(name).second)
            used.insert(name = std::to_string(i) + "_" + name);
        const auto path = std::filesystem::absolute(folder / io::utf8_path(name));
        io::AtomicOutputFile out(path, true);
        const auto& bytes = bundle.files[i].bytes;
        if (!out.stream() ||
            std::fwrite(bytes.data(), 1, bytes.size(), out.stream()) != bytes.size() ||
            !out.commit())
            throw std::runtime_error("Cannot restore the model's input file " + name + ": " +
                                     out.error());
        paths.push_back(io::path_utf8(path));
    }
    if (!paths.empty())
        ctx.container_inputs_dir = io::path_utf8(std::filesystem::absolute(folder));
    std::map<std::string, const Reference*> byKey;
    for (const auto& ref : bundle.refs)
        if (ref.file < 0 || static_cast<std::size_t>(ref.file) < paths.size())
            byKey[ref.key] = &ref;
    // A file-backed series lives only in the copied file.
    for (const auto& [key, ref] : byKey)
        if (key.starts_with("timeseries/") && ctx.find_timeseries(key.substr(11)) < 0)
            ctx.tables.add(key.substr(11), TableType::TIMESERIES);
    forEachSlot(ctx, true, [&](const std::string& key, auto& slot, const std::string&) {
        const auto found = byKey.find(key);
        if (found == byKey.end())
            return;
        const auto& ref = *found->second;
        const std::string suffix = ref.column.empty() ? "" : ":" + ref.column;
        if (ref.file < 0)
            detail::name(slot, ref.path + suffix); // resolved later against the container
        else
            detail::bind(slot, paths[static_cast<std::size_t>(ref.file)] + suffix);
    });
}

} // namespace openswmm::external_inputs
