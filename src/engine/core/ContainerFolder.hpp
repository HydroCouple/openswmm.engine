// SPDX-License-Identifier: Apache-2.0
/**
 * @file      ContainerFolder.hpp
 * @brief     Where a model container's files are unpacked when it is opened.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once

#include "FileIO.hpp"
#include "RunId.hpp"
#include "SimulationContext.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

namespace openswmm::container_folder {

/// Create @p folder if needed and check that a file can be created in it.
inline bool writable(const std::filesystem::path& folder) {
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec)
        return false;
    const auto probe = folder / (newRunId() + ".probe");
    const bool ok = std::ofstream(probe).is_open();
    std::filesystem::remove(probe, ec);
    return ok;
}

/**
 * @brief The folder to unpack a container's files into.
 *
 * That is @p beside, the folder next to the container, created when missing. When it cannot be
 * written (the container is in a read-only folder), it is a folder of the same name in a new
 * temporary folder, which a warning names. The context owns the temporary folder: it is removed
 * when the model closes, with the last copy of the context.
 *
 * @param[in,out] ctx Model being read from the container.
 * @param[in] beside Preferred folder.
 * @return An existing folder that can be written.
 * @throws std::runtime_error when neither folder can be written.
 */
inline std::filesystem::path unpackInto(SimulationContext& ctx,
                                        const std::filesystem::path& beside) {
    namespace fs = std::filesystem;
    if (!ctx.container_temp_dir) {
        if (writable(beside))
            return beside;
        std::error_code ec;
        const fs::path temp = fs::temp_directory_path(ec) / ("openswmm_" + newRunId());
        // create_directory() is false for a folder that exists, so this one is ours alone.
        if (ec || !fs::create_directory(temp, ec) || ec)
            throw std::runtime_error("Cannot unpack the model's files: neither '" +
                                     io::path_utf8(beside) +
                                     "' nor the temporary folder can be written.");
        ctx.container_temp_dir = std::shared_ptr<const fs::path>(new fs::path(temp), [](auto* p) {
            std::error_code ignored;
            fs::remove_all(*p, ignored);
            delete p;
        });
        fs::permissions(temp, fs::perms::owner_all, ec);
        ctx.warnings.push_back("The folder '" + io::path_utf8(beside) +
                               "' cannot be written, so the model's files are unpacked in '" +
                               io::path_utf8(temp) + "' until the model closes.");
    }
    const fs::path folder = *ctx.container_temp_dir / beside.filename();
    fs::create_directories(folder);
    return folder;
}

} // namespace openswmm::container_folder
