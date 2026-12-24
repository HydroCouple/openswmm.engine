#include "../hydrology/LidNode.hpp"
#include "../hydraulics/Node.hpp"
#include "../hydraulics/Link.hpp"
#include "../hydraulics/XSectBatch.hpp"
#include "../hydraulics/DynamicWave.hpp"
#include "UnitConversion.hpp"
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
 * @file      HotStartManager.cpp
 * @brief     Hot start file I/O — implementation.
 *
 * @details Implements the OPENSWMM_HS_V1 binary format:
 *
 *          ```
 *          [magic 16B][version 4B][timestamp 8B][sim_time 8B]
 *          [start_date 8B][end_date 8B][crs_len 4B][crs nB]
 *          [node_count 4B] { [name_len 4B][name nB][depth 8B][head 8B][volume 8B] } ...
 *          [link_count 4B] { [name_len 4B][name nB][flow 8B][depth 8B][volume 8B] } ...
 *          [subcatch_count 4B] { [name_len 4B][name nB][runoff 8B][gwater 8B] } ...
 *          [crc32 4B]
 *          ```
 *
 *          Strings are stored as: uint32_t length (including NUL) followed by
 *          the null-terminated bytes. Empty CRS is stored as length=1, '\0'.
 *
 * @see HotStartManager.hpp
 * @see Legacy reference: src/solver/hotstart.c
 * @ingroup engine_hotstart
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "HotStartManager.hpp"
#include "AtomicOutputFile.hpp"
#include <algorithm>
#include "core/FileIO.hpp" // issue #7: UTF-8 paths on Windows
#include "SimulationContext.hpp"
#include "../transport/components/ReactionModule/ReactionLegacyBinding.hpp" // ensureMsxState
#include "../hydrology/Runoff.hpp"
#include "../hydrology/Groundwater.hpp"
#ifdef OPENSWMM_HAS_2D
#include "../2d/SurfaceRouter2D.hpp"
#include "../2d/subsurface/SubsurfaceData.hpp"
#include "../2d/subsurface/SubsurfaceTransportState.hpp" // T7.5   // G1: the V5 aquifer block
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <limits>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace openswmm {
namespace {
/**
 * @brief Detect a storage LID tied to the mesh aquifer restart path.
 *
 * @param[in] ctx Borrowed coherent model with live optional 2D attachments; no mutation.
 * @return True when any storage LID has control>=0 and MeshAquifer bottom; does not validate
 *     control index or runtime activity.
 */
bool meshLidRestartUnsupported(const SimulationContext& ctx) {
    return std::any_of(
        ctx.node_subtypes.storages.lid.begin(), ctx.node_subtypes.storages.lid.end(),
        [](const auto& c) { return c.control >= 0 && c.bottom == LidNodeBottom::MeshAquifer; });
}
/**
 * @brief Query whether the attached subsurface router needs transport restart state.
 *
 * @param[in] ctx Borrowed coherent model with live optional 2D attachments; no mutation.
 * @return Router needsTransportRestart result, or false without an attached/compiled 2D router.
 */
bool independentGroundwaterRestart(const SimulationContext& ctx) {
#ifdef OPENSWMM_HAS_2D
    return ctx.twod_io.surface_router &&
           ctx.twod_io.surface_router->subsurface().independentClock();
#else
    (void)ctx;
    return false;
#endif
}
bool layeredGroundwaterRestart(const SimulationContext& ctx) {
#ifdef OPENSWMM_HAS_2D
    return ctx.twod_io.surface_router &&
           (ctx.twod_io.surface_router->subsurface().needsTransportRestart() ||
            ctx.twod_io.surface_router->subsurface().independentClock());
#else
    (void)ctx;
    return false;
#endif
}
/**
 * @brief Detect active surface or subsurface coupled thermal state.
 *
 * @param[in] ctx Borrowed coherent model with live optional 2D attachments; no mutation.
 * @return True for enabled surface heat or active subsurface heat; false without a
 *     compiled/attached 2D router.
 */
bool coupledThermalRestartUnsupported(const SimulationContext& ctx) {
#ifdef OPENSWMM_HAS_2D
    const auto* router = ctx.twod_io.surface_router;
    return router && (router->state().heat.enabled || router->subsurface().heat().active());
#else
    (void)ctx;
    return false;
#endif
}
}

// ============================================================================
// Thread-local last error
// ============================================================================

static thread_local std::string tl_last_io_error;

const std::string& HotStartManager::last_io_error() noexcept {
    return tl_last_io_error;
}

// ============================================================================
// CRC32 (IEEE 802.3) — no external dependency
// ============================================================================

/**
 * @brief Compute one reflected IEEE CRC32 lookup-table entry without a static table.
 *
 * @param[in] i Initial 32-bit remainder, normally an unsigned-byte table index.
 * @return Remainder after eight shifts/XORs using polynomial 0xEDB88320; no initial/final CRC
 *     complement.
 */
static uint32_t compute_crc32_table(uint32_t i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k)
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    return c;
}

uint32_t HotStartManager::crc32(const uint8_t* data, std::size_t len) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        const uint8_t b = data[i];
        const uint8_t idx = static_cast<uint8_t>((crc ^ b) & 0xFFu);
        // Inline table lookup to avoid static-init-order issues
        crc = (crc >> 8) ^ compute_crc32_table(idx);
    }
    return crc ^ 0xFFFFFFFFu;
}

// ============================================================================
// Binary I/O helpers
// ============================================================================

namespace {

/**
 * @brief Write the host representation of one trivially copyable value.
 *
 * No endian conversion, padding normalization or exception barrier; enabled stream exceptions
 * propagate.
 *
 * @param[in,out] os Borrowed writable binary stream; cursor/status change, ownership remains with
 *     caller.
 * @param[in] v Readable value with compatible host representation; caller restricts T to suitable
 *     POD types.
 * @return Stream good() after writing sizeof(T) bytes.
 */
template <typename T> static bool write_pod(std::ostream& os, const T& v) {
    os.write(reinterpret_cast<const char*>(&v), sizeof(v));
    return os.good();
}

/**
 * @brief Write a uint32 length including terminator followed by raw string bytes.
 *
 * Uses host uint32 representation and writes a final NUL; does not enforce the reader's4096-byte
 * limit. Partial writes persist; stream exceptions propagate.
 *
 * @param[in,out] os Borrowed writable binary stream.
 * @param[in] s Borrowed string; size+1 must fit uint32. Embedded NUL bytes are retained.
 * @return False when prefix/data write leaves the stream not good, otherwise true.
 */
static bool write_string(std::ostream& os, const std::string& s) {
    const uint32_t len = static_cast<uint32_t>(s.size() + 1u); // +1 for NUL
    if (!write_pod(os, len))
        return false;
    os.write(s.c_str(), len);
    return os.good();
}

/**
 * @brief Read sizeof(T) host-representation bytes directly into a value.
 *
 * No endian conversion or semantic validation; caller supplies a compatible representation. Stream
 * exceptions propagate.
 *
 * @param[in,out] is Borrowed readable binary stream; cursor/status advance.
 * @param[out] v Writable suitable POD value; short reads may partially overwrite it.
 * @return Stream good() after read.
 */
template <typename T> static bool read_pod(std::istream& is, T& v) {
    is.read(reinterpret_cast<char*>(&v), sizeof(v));
    return is.good();
}

/// Legacy's word for a hotstart header's flow-units code, or the code itself if it has none.
static std::string flowUnitsWord(int32_t code) {
    return (code >= 0 && code < 6) ? ucf::FlowUnitWords[code] : std::to_string(code);
}

/**
 * @brief Decode a bounded length-prefixed string and discard its final stored byte.
 *
 * Does not require the discarded last byte to be NUL; embedded NULs before it remain.
 * Stream/allocation exceptions propagate; read cursor is not rolled back.
 *
 * @param[in,out] is Borrowed readable binary stream using compatible host uint32 representation.
 * @param[out] s Replaced only after full data read; earlier contents remain on false return.
 * @return True on complete length1..4096-byte record, false for prefix/data failure or invalid
 *     length.
 */
static bool read_string(std::istream& is, std::string& s) {
    uint32_t len = 0;
    if (!read_pod(is, len))
        return false;
    if (len == 0 || len > 4096u)
        return false; // sanity guard
    std::vector<char> buf(len);
    is.read(buf.data(), len);
    if (!is.good())
        return false;
    // Remove trailing NUL (stored as part of the string)
    s.assign(buf.data(), buf.data() + (len - 1u));
    return true;
}

} // anonymous namespace

// ============================================================================
// write_file()
// ============================================================================

bool HotStartManager::encode(const HotStartFile& hs, std::string& bytes) {
    // Accumulate into a memory buffer first so we can compute CRC on it
    std::ostringstream buf(std::ios::binary);

    // Magic (16 bytes — includes NUL)
    static constexpr char MAGIC[16] = "OPENSWMM_HS_V1";
    buf.write(MAGIC, 16);

    // Header fields
    if (!write_pod(buf, hs.header.version))
        return false;
    if (!write_pod(buf, hs.header.timestamp))
        return false;
    if (!write_pod(buf, hs.header.sim_time))
        return false;
    if (!write_pod(buf, hs.header.start_date))
        return false;
    if (!write_pod(buf, hs.header.end_date))
        return false;
    if (!write_string(buf, hs.header.crs))
        return false;

    // Nodes
    const auto node_count = static_cast<uint32_t>(hs.nodes.size());
    if (!write_pod(buf, node_count))
        return false;
    for (const auto& n : hs.nodes) {
        if (!write_string(buf, n.id))
            return false;
        if (!write_pod(buf, n.depth))
            return false;
        if (!write_pod(buf, n.head))
            return false;
        if (!write_pod(buf, n.volume))
            return false;
        // V3 (A2a): water age, -1 = not tracked.
        if (hs.header.version >= 3u) {
            if (!write_pod(buf, n.age))
                return false;
        }
        if (hs.header.version >= 8u) {
            if (!write_pod(buf, static_cast<uint32_t>(n.lid_cells.size())) ||
                !write_pod(buf, n.lid_treated_volume))
                return false;
            for (const auto& c : n.lid_cells)
                if (!write_pod(buf, static_cast<int32_t>(c.layer)) || !write_pod(buf, c.bottom) ||
                    !write_pod(buf, c.top) || !write_pod(buf, c.porosity) ||
                    !write_pod(buf, c.volume) || !write_pod(buf, c.theta))
                    return false;
        }
        if (hs.header.version >= 9u) {
            if (!write_pod(buf, static_cast<uint32_t>(n.lid_quality_mass.size())))
                return false;
            for (double mass : n.lid_quality_mass)
                if (!write_pod(buf, mass))
                    return false;
        }
        if (hs.header.version >= 10u) {
            if (!write_pod(buf, static_cast<uint32_t>(n.lid_infiltration.size())))
                return false;
            for (double value : n.lid_infiltration)
                if (!write_pod(buf, value))
                    return false;
        }
        if (hs.header.version >= 11u) {
            if (!write_pod(buf, static_cast<uint32_t>(n.lid_richards.size())))
                return false;
            for (double value : n.lid_richards)
                if (!write_pod(buf, value))
                    return false;
        }
    }

    // Links
    const auto link_count = static_cast<uint32_t>(hs.links.size());
    if (!write_pod(buf, link_count))
        return false;
    for (const auto& l : hs.links) {
        if (!write_string(buf, l.id))
            return false;
        if (!write_pod(buf, l.flow))
            return false;
        if (!write_pod(buf, l.depth))
            return false;
        if (!write_pod(buf, l.volume))
            return false;
        // V3 (A2a): water age, -1 = not tracked.
        if (hs.header.version >= 3u) {
            if (!write_pod(buf, l.age))
                return false;
        }
    }

    // Subcatchments
    const auto sub_count = static_cast<uint32_t>(hs.subcatches.size());
    if (!write_pod(buf, sub_count))
        return false;
    for (const auto& s : hs.subcatches) {
        if (!write_string(buf, s.id))
            return false;
        if (!write_pod(buf, s.runoff))
            return false;
        if (!write_pod(buf, s.gwater))
            return false;
        // V2: infiltration model state + GW zone state
        if (hs.header.version >= 2u) {
            uint32_t im = static_cast<uint32_t>(s.infil_model < 0 ? 0 : s.infil_model);
            if (!write_pod(buf, im))
                return false;
            for (int k = 0; k < 6; ++k) {
                if (!write_pod(buf, s.infil[k]))
                    return false;
            }
            if (!write_pod(buf, s.gw_theta))
                return false;
            if (!write_pod(buf, s.gw_lower_depth))
                return false;
        }
    }

    // V4 (U2, D-IQ5): species block — names, then [node * ns + s] and
    // [link * ns + s] concentrations in the element order above.
    if (hs.header.version >= 4u) {
        const auto ns = static_cast<uint32_t>(hs.species.size());
        if (!write_pod(buf, ns))
            return false;
        for (const auto& name : hs.species)
            if (!write_string(buf, name))
                return false;
        const std::size_t want_n = hs.nodes.size() * hs.species.size();
        const std::size_t want_l = hs.links.size() * hs.species.size();
        for (std::size_t i = 0; i < want_n; ++i)
            if (!write_pod(buf, i < hs.node_species.size() ? hs.node_species[i] : 0.0))
                return false;
        for (std::size_t i = 0; i < want_l; ++i)
            if (!write_pod(buf, i < hs.link_species.size() ? hs.link_species[i] : 0.0))
                return false;
    }

    // V5 (G1): the two-zone groundwater state. Written only when a kernel
    // actually ran, so a model without [2D_AQUIFER] still produces a V4 file
    // and every existing reader keeps working.
    if (hs.header.version >= 5u) {
        if (!write_pod(buf, hs.gw_n_cells))
            return false;
        if (!write_pod(buf, hs.gw_m_layers))
            return false;
        const auto nc = static_cast<std::size_t>(hs.gw_n_cells);
        const std::size_t want_t = nc * static_cast<std::size_t>(hs.gw_m_layers);
        for (std::size_t i = 0; i < nc; ++i)
            if (!write_pod(buf, i < hs.gw_hg.size() ? hs.gw_hg[i] : 0.0))
                return false;
        for (std::size_t i = 0; i < nc; ++i)
            if (!write_pod(buf, i < hs.gw_hu.size() ? hs.gw_hu[i] : 0.0))
                return false;
        // An empty theta block is legal and means "no cell uses closure B";
        // it is flagged by a zero layer count so the reader does not have to
        // infer it from a size.
        for (std::size_t i = 0; i < want_t; ++i)
            if (!write_pod(buf, i < hs.gw_theta_sigma.size() ? hs.gw_theta_sigma[i] : 0.0))
                return false;
        const auto nl = static_cast<uint32_t>(hs.gw_ledger.size());
        if (!write_pod(buf, nl))
            return false;
        for (double v : hs.gw_ledger)
            if (!write_pod(buf, v))
                return false;
    }

    // T7.5 (V6): the aquifer's transported tuple. Written only when the
    // kernel actually carried species, so an aquifer deck with no quality
    // still produces a V5 file and every V5 reader keeps working.
    if (hs.header.version >= 6u) {
        const auto ns = static_cast<uint32_t>(hs.gw_species.size());
        if (!write_pod(buf, ns))
            return false;
        for (const auto& name : hs.gw_species)
            if (!write_string(buf, name))
                return false;
        const std::size_t want =
            static_cast<std::size_t>(ns) * static_cast<std::size_t>(hs.gw_n_cells);
        for (std::size_t i = 0; i < want; ++i)
            if (!write_pod(buf, i < hs.gw_sat_mass.size() ? hs.gw_sat_mass[i] : 0.0))
                return false;
        for (std::size_t i = 0; i < want; ++i)
            if (!write_pod(buf, i < hs.gw_unsat_mass.size() ? hs.gw_unsat_mass[i] : 0.0))
                return false;
        const int terms = hs.header.version >= 7u ? HotStartFile::kGwSpeciesLedgerTerms : 11;
        for (std::size_t row = 0; row < ns; ++row)
            for (int term = 0; term < terms; ++term) {
                const auto i = row * HotStartFile::kGwSpeciesLedgerTerms + term;
                if (!write_pod(buf,
                               i < hs.gw_species_ledger.size() ? hs.gw_species_ledger[i] : 0.0))
                    return false;
            }
    }

    if (hs.header.version >= 12u) {
        if (!write_pod(buf, static_cast<uint32_t>(hs.gw_interface.size())))
            return false;
        for (const auto& row : hs.gw_interface) {
            if (!write_pod(buf, static_cast<uint32_t>(row.size())))
                return false;
            for (double value : row)
                if (!write_pod(buf, value))
                    return false;
        }
    }

    if (hs.header.version >= 14u) {
        if (hs.snow_state.size() > 64u * 1024u * 1024u ||
            !write_pod(buf, static_cast<uint32_t>(hs.snow_state.size())))
            return false;
        buf.write(hs.snow_state.data(), static_cast<std::streamsize>(hs.snow_state.size()));
        if (!buf.good())
            return false;
    }
    if (hs.header.version >= 15u) {
        // From V16 the engine checkpoint is optional (size 0 = none).
        if ((hs.engine_checkpoint.empty() && hs.header.version < 16u) ||
            hs.engine_checkpoint.size() > 512u * 1024u * 1024u ||
            !write_pod(buf, static_cast<uint32_t>(hs.engine_checkpoint.size())))
            return false;
        buf.write(hs.engine_checkpoint.data(),
                  static_cast<std::streamsize>(hs.engine_checkpoint.size()));
        if (!buf.good())
            return false;
    }
    if (hs.header.version >= 16u) {
        if (hs.surface_state.size() > 256u * 1024u * 1024u ||
            !write_pod(buf, static_cast<uint32_t>(hs.surface_state.size())))
            return false;
        buf.write(hs.surface_state.data(), static_cast<std::streamsize>(hs.surface_state.size()));
        if (!buf.good())
            return false;
    }
    if (hs.header.version >= 17u) {
        if (hs.gw_transport_state.size() > 64u * 1024u * 1024u ||
            !write_pod(buf, static_cast<uint32_t>(hs.gw_transport_state.size())))
            return false;
        buf.write(hs.gw_transport_state.data(),
                  static_cast<std::streamsize>(hs.gw_transport_state.size()));
        if (!buf.good())
            return false;
    }
    if (hs.header.version >= 18u) {
        if (hs.fv_dry_state.size() > 64u * 1024u * 1024u ||
            !write_pod(buf, static_cast<uint32_t>(hs.fv_dry_state.size())))
            return false;
        buf.write(hs.fv_dry_state.data(), static_cast<std::streamsize>(hs.fv_dry_state.size()));
        if (!buf.good())
            return false;
    }
    if (hs.header.version == 19u && (hs.engine_checkpoint.empty() ||
                                     hs.gw_transport_state.empty() || !write_pod(buf, uint32_t{1})))
        return false;
    // Compute CRC32 over the body
    bytes = buf.str();
    const uint32_t crc = crc32(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    bytes.append(reinterpret_cast<const char*>(&crc), sizeof crc);
    return true;
}

bool HotStartManager::write_file(const HotStartFile& hs, const std::string& path) {
    std::string bytes;
    if (!encode(hs, bytes))
        return false;
    io::AtomicOutputFile file(io::utf8_path(path), true);
    if (!file.stream()) {
        tl_last_io_error = file.error();
        return false;
    }
    if (std::fwrite(bytes.data(), 1, bytes.size(), file.stream()) != bytes.size() ||
        !file.commit()) {
        tl_last_io_error =
            file.error().empty() ? "Hotstart write failed for '" + path + "'" : file.error();
        return false;
    }
    return true;
}

// ============================================================================
// read_file()
// ============================================================================

bool HotStartManager::read_file(HotStartFile& hs, const std::string& path) {
    std::ifstream file(openswmm::io::utf8_path(path), std::ios::binary);
    if (!file) {
        tl_last_io_error = "Cannot open '" + path + "' for reading";
        return false;
    }

    // Read entire file into memory for CRC validation
    file.seekg(0, std::ios::end);
    const auto file_size = static_cast<std::size_t>(file.tellg());
    if (file_size < 16u + 4u + 4u) { // magic + version + crc minimum
        tl_last_io_error = "File '" + path + "' is too small to be a valid hot start file";
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::string data(file_size, '\0');
    file.read(data.data(), static_cast<std::streamsize>(file_size));
    if (!file) {
        tl_last_io_error = "Read error on '" + path + "'";
        return false;
    }
    return decode(hs, data, path);
}

bool HotStartManager::decode(HotStartFile& hs, const std::string& data, const std::string& path) {
    const std::size_t file_size = data.size();
    if (file_size < 16u + 4u + 4u) {
        tl_last_io_error = "'" + path + "' is too small to be a valid hot start file";
        return false;
    }
    const std::vector<uint8_t> raw(data.begin(), data.end());

    // Validate CRC32 (last 4 bytes)
    // Variable-length strings leave the trailing checksum at arbitrary byte
    // alignment. Copy its representation instead of dereferencing a cast
    // pointer (undefined behavior, and a fault on alignment-strict targets).
    uint32_t stored_crc = 0;
    std::memcpy(&stored_crc, raw.data() + file_size - sizeof(stored_crc), sizeof(stored_crc));
    const uint32_t computed_crc = crc32(raw.data(), file_size - 4);
    if (stored_crc != computed_crc) {
        tl_last_io_error = "CRC32 checksum mismatch in '" + path + "' (corrupt or truncated file)";
        return false;
    }

    // Parse — wrap in a stream over the raw bytes (excluding trailing CRC)
    std::string body(reinterpret_cast<const char*>(raw.data()), file_size - 4);
    std::istringstream is(body, std::ios::binary);

    // Magic
    char magic[16] = {};
    is.read(magic, 16);
    if (!is || std::memcmp(magic, "OPENSWMM_HS_V1", 15) != 0) {
        tl_last_io_error = "Invalid magic number in '" + path + "'";
        return false;
    }

    // Header
    if (!read_pod(is, hs.header.version))
        return false;
    if (hs.header.version < 1u || hs.header.version > 20u) {
        tl_last_io_error = "Unsupported hot start version " + std::to_string(hs.header.version) +
                           " in '" + path + "'";
        return false;
    }
    if (!read_pod(is, hs.header.timestamp))
        return false;
    if (!read_pod(is, hs.header.sim_time))
        return false;
    if (!read_pod(is, hs.header.start_date))
        return false;
    if (!read_pod(is, hs.header.end_date))
        return false;
    if (!read_string(is, hs.header.crs))
        return false;

    // Nodes
    uint32_t node_count = 0;
    if (!read_pod(is, node_count))
        return false;
    hs.nodes.resize(node_count);
    for (auto& n : hs.nodes) {
        if (!read_string(is, n.id))
            return false;
        if (!read_pod(is, n.depth))
            return false;
        if (!read_pod(is, n.head))
            return false;
        if (!read_pod(is, n.volume))
            return false;
        // V3 (A2a): water age; pre-V3 files leave the -1 default.
        if (hs.header.version >= 3u) {
            if (!read_pod(is, n.age))
                return false;
        }
        if (hs.header.version >= 8u) {
            uint32_t count = 0;
            if (!read_pod(is, count) || count > file_size / 44 ||
                !read_pod(is, n.lid_treated_volume))
                return false;
            if (!std::isfinite(n.lid_treated_volume) || n.lid_treated_volume < 0.0)
                return false;
            n.lid_cells.resize(count);
            for (auto& c : n.lid_cells) {
                int32_t layer;
                if (!read_pod(is, layer) || !read_pod(is, c.bottom) || !read_pod(is, c.top) ||
                    !read_pod(is, c.porosity) || !read_pod(is, c.volume) || !read_pod(is, c.theta))
                    return false;
                c.layer = layer;
                if (!std::isfinite(c.bottom) || !std::isfinite(c.top) ||
                    !std::isfinite(c.porosity) || !std::isfinite(c.volume) ||
                    !std::isfinite(c.theta) || c.bottom < 0 || c.top <= c.bottom ||
                    c.porosity <= 0 || c.porosity > 1 || c.theta < 0 || c.theta > c.porosity ||
                    c.volume <= 0 || c.layer < 1)
                    return false;
            }
        }
        if (hs.header.version >= 9u) {
            uint32_t count = 0;
            if (!read_pod(is, count) || count > file_size / sizeof(double))
                return false;
            n.lid_quality_mass.resize(count);
            for (auto& mass : n.lid_quality_mass)
                if (!read_pod(is, mass) || !std::isfinite(mass) || mass < 0)
                    return false;
        }
        if (hs.header.version >= 10u) {
            uint32_t count = 0;
            if (!read_pod(is, count) || (count != 0 && count != 11))
                return false;
            n.lid_infiltration.resize(count);
            for (auto& value : n.lid_infiltration)
                if (!read_pod(is, value) || !std::isfinite(value))
                    return false;
            if (count &&
                (n.lid_infiltration[0] < 0 || n.lid_infiltration[1] <= 0 ||
                 n.lid_infiltration[2] <= 0 || n.lid_infiltration[2] > 1 ||
                 n.lid_infiltration[3] < 0 || n.lid_infiltration[3] > n.lid_infiltration[2] ||
                 n.lid_infiltration[4] < 0 || n.lid_infiltration[5] < 0 ||
                 n.lid_infiltration[5] > n.lid_infiltration[6] || n.lid_infiltration[6] <= 0 ||
                 n.lid_infiltration[7] <= 0 || n.lid_infiltration[9] < 0 ||
                 (n.lid_infiltration[10] != 0 && n.lid_infiltration[10] != 1)))
                return false;
        }
        if (hs.header.version >= 11u) {
            uint32_t count = 0;
            if (!read_pod(is, count) || count > file_size / sizeof(double) || count % 8 != 0)
                return false;
            n.lid_richards.resize(count);
            for (auto& value : n.lid_richards)
                if (!read_pod(is, value) || !std::isfinite(value))
                    return false;
        }
    }

    // Links
    uint32_t link_count = 0;
    if (!read_pod(is, link_count))
        return false;
    hs.links.resize(link_count);
    for (auto& l : hs.links) {
        if (!read_string(is, l.id))
            return false;
        if (!read_pod(is, l.flow))
            return false;
        if (!read_pod(is, l.depth))
            return false;
        if (!read_pod(is, l.volume))
            return false;
        // V3 (A2a): water age; pre-V3 files leave the -1 default.
        if (hs.header.version >= 3u) {
            if (!read_pod(is, l.age))
                return false;
        }
    }

    // Subcatchments
    uint32_t sub_count = 0;
    if (!read_pod(is, sub_count))
        return false;
    hs.subcatches.resize(sub_count);
    for (auto& s : hs.subcatches) {
        if (!read_string(is, s.id))
            return false;
        if (!read_pod(is, s.runoff))
            return false;
        if (!read_pod(is, s.gwater))
            return false;
        // V2: infiltration model state + GW zone state
        if (hs.header.version >= 2u) {
            uint32_t im = 0;
            if (!read_pod(is, im))
                return false;
            s.infil_model = static_cast<int>(im);
            for (int k = 0; k < 6; ++k) {
                if (!read_pod(is, s.infil[k]))
                    return false;
            }
            if (!read_pod(is, s.gw_theta))
                return false;
            if (!read_pod(is, s.gw_lower_depth))
                return false;
        }
    }

    // V4 (U2, D-IQ5): species block.
    hs.species.clear();
    hs.node_species.clear();
    hs.link_species.clear();
    if (hs.header.version >= 4u) {
        uint32_t ns = 0;
        if (!read_pod(is, ns))
            return false;
        hs.species.resize(ns);
        for (auto& name : hs.species)
            if (!read_string(is, name))
                return false;
        hs.node_species.resize(hs.nodes.size() * static_cast<std::size_t>(ns));
        hs.link_species.resize(hs.links.size() * static_cast<std::size_t>(ns));
        for (auto& v : hs.node_species)
            if (!read_pod(is, v))
                return false;
        for (auto& v : hs.link_species)
            if (!read_pod(is, v))
                return false;
    }

    hs.gw_n_cells = 0;
    hs.gw_m_layers = 0;
    hs.gw_hg.clear();
    hs.gw_hu.clear();
    hs.gw_theta_sigma.clear();
    hs.gw_ledger.clear();
    if (hs.header.version >= 5u) {
        if (!read_pod(is, hs.gw_n_cells))
            return false;
        if (!read_pod(is, hs.gw_m_layers))
            return false;
        const auto nc = static_cast<std::size_t>(hs.gw_n_cells);
        hs.gw_hg.resize(nc);
        hs.gw_hu.resize(nc);
        hs.gw_theta_sigma.resize(nc * static_cast<std::size_t>(hs.gw_m_layers));
        for (auto& v : hs.gw_hg)
            if (!read_pod(is, v))
                return false;
        for (auto& v : hs.gw_hu)
            if (!read_pod(is, v))
                return false;
        for (auto& v : hs.gw_theta_sigma)
            if (!read_pod(is, v))
                return false;
        uint32_t nl = 0;
        if (!read_pod(is, nl))
            return false;
        hs.gw_ledger.resize(nl);
        for (auto& v : hs.gw_ledger)
            if (!read_pod(is, v))
                return false;
    }

    hs.gw_species.clear();
    hs.gw_sat_mass.clear();
    hs.gw_unsat_mass.clear();
    hs.gw_species_ledger.clear();
    if (hs.header.version >= 6u) { // T7.5
        uint32_t ns = 0;
        if (!read_pod(is, ns))
            return false;
        hs.gw_species.resize(ns);
        for (auto& n : hs.gw_species)
            if (!read_string(is, n))
                return false;
        const std::size_t want =
            static_cast<std::size_t>(ns) * static_cast<std::size_t>(hs.gw_n_cells);
        hs.gw_sat_mass.resize(want);
        hs.gw_unsat_mass.resize(want);
        for (auto& v : hs.gw_sat_mass)
            if (!read_pod(is, v))
                return false;
        for (auto& v : hs.gw_unsat_mass)
            if (!read_pod(is, v))
                return false;
        hs.gw_species_ledger.resize(static_cast<std::size_t>(ns) *
                                    static_cast<std::size_t>(HotStartFile::kGwSpeciesLedgerTerms));
        const int terms = hs.header.version >= 7u ? HotStartFile::kGwSpeciesLedgerTerms : 11;
        for (std::size_t row = 0; row < ns; ++row)
            for (int term = 0; term < terms; ++term)
                if (!read_pod(
                        is, hs.gw_species_ledger[row * HotStartFile::kGwSpeciesLedgerTerms + term]))
                    return false;
    }

    hs.gw_interface.clear();
    if (hs.header.version >= 12u) {
        uint32_t count = 0;
        if (!read_pod(is, count) || count > 64u)
            return false;
        hs.gw_interface.resize(count);
        for (auto& row : hs.gw_interface) {
            uint32_t size = 0;
            if (!read_pod(is, size) || size > file_size / sizeof(double))
                return false;
            row.resize(size);
            for (auto& value : row)
                if (!read_pod(is, value))
                    return false;
        }
    }
    if (hs.header.version >= 14u) {
        uint32_t size = 0;
        if (!read_pod(is, size) || size > 64u * 1024u * 1024u || size > file_size)
            return false;
        hs.snow_state.resize(size);
        is.read(hs.snow_state.data(), size);
        if (!is.good())
            return false;
    }
    if (hs.header.version >= 15u) {
        uint32_t size = 0;
        if (!read_pod(is, size) || (size == 0 && hs.header.version < 16u) ||
            size > 512u * 1024u * 1024u || size > file_size)
            return false;
        hs.engine_checkpoint.resize(size);
        if (size > 0) {
            is.read(hs.engine_checkpoint.data(), size);
            if (!is.good())
                return false;
        }
    }
    if (hs.header.version >= 16u) {
        uint32_t size = 0;
        if (!read_pod(is, size) || size > 256u * 1024u * 1024u || size > file_size)
            return false;
        hs.surface_state.resize(size);
        if (size > 0) {
            is.read(hs.surface_state.data(), size);
            if (!is.good())
                return false;
        }
    }
    if (hs.header.version >= 17u) {
        uint32_t size = 0;
        if (!read_pod(is, size) || (size == 0 && hs.header.version < 18u) ||
            size > 64u * 1024u * 1024u || size > file_size)
            return false;
        hs.gw_transport_state.resize(size);
        is.read(hs.gw_transport_state.data(), size);
        if (!is.good())
            return false;
    }
    if (hs.header.version >= 18u) {
        uint32_t size = 0;
        if (!read_pod(is, size) || size > 64u * 1024u * 1024u || size > file_size)
            return false;
        hs.fv_dry_state.resize(size);
        if (size) {
            is.read(hs.fv_dry_state.data(), size);
            if (!is.good())
                return false;
        }
    }
    if (hs.header.version == 19u) {
        uint32_t clock_schema = 0;
        if (!read_pod(is, clock_schema) || clock_schema != 1 || hs.engine_checkpoint.empty() ||
            hs.gw_transport_state.empty())
            return false;
    }

    hs.path = path;
    return true;
}

// ============================================================================
// HotStartFile modification helpers
// ============================================================================

bool HotStartFile::set_node_depth(const std::string& id, double v) {
    for (auto& n : nodes) {
        if (n.id == id) {
            n.depth = v;
            dirty = true;
            return true;
        }
    }
    return false;
}

bool HotStartFile::set_node_head(const std::string& id, double v) {
    for (auto& n : nodes) {
        if (n.id == id) {
            n.head = v;
            dirty = true;
            return true;
        }
    }
    return false;
}

bool HotStartFile::set_link_flow(const std::string& id, double v) {
    for (auto& l : links) {
        if (l.id == id) {
            l.flow = v;
            dirty = true;
            return true;
        }
    }
    return false;
}

bool HotStartFile::set_link_depth(const std::string& id, double v) {
    for (auto& l : links) {
        if (l.id == id) {
            l.depth = v;
            dirty = true;
            return true;
        }
    }
    return false;
}

bool HotStartFile::set_node_state(const std::string& id, double depth) {
    for (auto& n : nodes) {
        if (n.id == id) {
            n.depth = depth;
            n.head = std::numeric_limits<double>::quiet_NaN();
            n.volume = std::numeric_limits<double>::quiet_NaN();
            dirty = true;
            return true;
        }
    }
    return false;
}

bool HotStartFile::set_link_state(const std::string& id, double flow, double depth) {
    for (auto& l : links) {
        if (l.id == id) {
            l.flow = flow;
            l.depth = depth;
            l.volume = std::numeric_limits<double>::quiet_NaN();
            dirty = true;
            return true;
        }
    }
    return false;
}

bool HotStartFile::set_subcatch_runoff(const std::string& id, double v) {
    for (auto& s : subcatches) {
        if (s.id == id) {
            s.runoff = v;
            dirty = true;
            return true;
        }
    }
    return false;
}

// ============================================================================
// HotStartManager::save()
// ============================================================================

// ============================================================================
// U2 (D-IQ5): species block capture / restore
// ============================================================================

namespace {

/**
 * @brief Copy combined pollutant/reaction concentrations into a name-keyed hotstart block.
 *
 * Pollutants precede reaction names. Missing pollutant slots become0; reaction arrays are used only
 * when both node/link shapes match, otherwise GLOBAL seed (or0). Does not capture
 * finite-volume/particle/wall state or check finite values. Allocation may leave partial changes.
 *
 * @param[in] ctx Borrowed coherent registries/quality stores; pollutant concentrations retain
 *     declared units, reaction values retain species units.
 * @param[in,out] hs Borrowed file; species names and node/link species arrays are replaced when any
 *     species exists.
 * @return True when pollutants/configured reaction species exist, false leaves the block unchanged.
 */
bool captureSpeciesBlock(const SimulationContext& ctx, HotStartFile& hs) {
    const int np = ctx.n_pollutants();
    const int nm = ctx.reactions.configured ? ctx.reactions.n_species() : 0;
    const int ns = np + nm;
    if (ns <= 0)
        return false;
    const auto nn = static_cast<std::size_t>(ctx.n_nodes());
    const auto nl = static_cast<std::size_t>(ctx.n_links());
    const auto uns = static_cast<std::size_t>(ns);
    const auto unp = static_cast<std::size_t>(np);
    const auto unm = static_cast<std::size_t>(nm);
    hs.species.clear();
    for (int p = 0; p < np; ++p)
        hs.species.push_back(ctx.pollutant_names.name_of(p));
    for (int m = 0; m < nm; ++m)
        hs.species.push_back(ctx.reactions.species_name[static_cast<std::size_t>(m)]);
    hs.node_species.assign(nn * uns, 0.0);
    hs.link_species.assign(nl * uns, 0.0);
    const bool msx_sized = ctx.reactions.msx_node_conc.size() == nn * unm &&
                           ctx.reactions.msx_link_conc.size() == nl * unm;
    for (std::size_t e = 0; e < nn; ++e) {
        for (std::size_t p = 0; p < unp; ++p)
            if (e * unp + p < ctx.nodes.conc.size())
                hs.node_species[e * uns + p] = ctx.nodes.conc[e * unp + p];
        for (std::size_t m = 0; m < unm; ++m)
            hs.node_species[e * uns + unp + m] =
                msx_sized
                    ? ctx.reactions.msx_node_conc[e * unm + m]
                    : (m < ctx.reactions.init_global.size() ? ctx.reactions.init_global[m] : 0.0);
    }
    for (std::size_t e = 0; e < nl; ++e) {
        for (std::size_t p = 0; p < unp; ++p)
            if (e * unp + p < ctx.links.conc.size())
                hs.link_species[e * uns + p] = ctx.links.conc[e * unp + p];
        for (std::size_t m = 0; m < unm; ++m)
            hs.link_species[e * uns + unp + m] =
                msx_sized
                    ? ctx.reactions.msx_link_conc[e * unm + m]
                    : (m < ctx.reactions.init_global.size() ? ctx.reactions.init_global[m] : 0.0);
    }
    return true;
}

/**
 * @brief Restore matching node/link species by object and species names after initialization.
 *
 * Pollutant names take precedence over reaction names. Unknown species warn/skip; unknown objects
 * skip. Matching reactions cause missing-shaped arrays to seed GLOBAL then element overrides before
 * restore. Missing file columns retain seeded/current values. No unit conversion, positivity checks
 * or rollback; callback/allocation failures propagate.
 *
 * @param[in] hs Borrowed species block; flattened arrays correspond to file node/link record order.
 * @param[in,out] ctx Borrowed initialized model; pollutant conc/conc_old and reaction arrays are
 *     overwritten where present.
 * @param[in] warn Synchronous callable required when unknown species occur; message reference is
 *     temporary, copy if retained.
 */
void restoreSpeciesBlock(const HotStartFile& hs, SimulationContext& ctx,
                         const std::function<void(const std::string&)>& warn) {
    if (hs.species.empty())
        return;
    const int np = ctx.n_pollutants();
    const int nm = ctx.reactions.configured ? ctx.reactions.n_species() : 0;
    const auto nn = static_cast<std::size_t>(ctx.n_nodes());
    const auto nl = static_cast<std::size_t>(ctx.n_links());
    const auto unp = static_cast<std::size_t>(np);
    const auto unm = static_cast<std::size_t>(nm);
    const auto uns = hs.species.size();

    // Column → (is_msx, index) in this model; -1 = not carried here.
    std::vector<int> col_p(uns, -1), col_m(uns, -1);
    int matched = 0;
    for (std::size_t s = 0; s < uns; ++s) {
        const int p = ctx.pollutant_names.find(hs.species[s]);
        if (p >= 0) {
            col_p[s] = p;
            ++matched;
            continue;
        }
        const int m = nm > 0 ? ctx.reactions.find_species(hs.species[s]) : -1;
        if (m >= 0) {
            col_m[s] = m;
            ++matched;
            continue;
        }
        warn("Hot start: species '" + hs.species[s] +
             "' is not in the current model — its concentrations are skipped");
    }
    if (matched == 0)
        return;

    bool any_msx = false;
    for (std::size_t s = 0; s < uns; ++s)
        any_msx = any_msx || col_m[s] >= 0;
    if (any_msx) {
        auto& rx = ctx.reactions;
        if (rx.msx_node_conc.size() != nn * unm || rx.msx_link_conc.size() != nl * unm) {
            // Size and seed exactly as ensureMsxState would, then overwrite
            // the restored columns below.
            rx.msx_node_conc.assign(nn * unm, 0.0);
            rx.msx_link_conc.assign(nl * unm, 0.0);
            rx.msx_link_react_loss.clear();
            rx.link_pollutant_react_loss.clear();
            for (std::size_t e = 0; e < nn; ++e)
                for (std::size_t m = 0; m < unm; ++m)
                    rx.msx_node_conc[e * unm + m] =
                        m < rx.init_global.size() ? rx.init_global[m] : 0.0;
            for (std::size_t e = 0; e < nl; ++e)
                for (std::size_t m = 0; m < unm; ++m)
                    rx.msx_link_conc[e * unm + m] =
                        m < rx.init_global.size() ? rx.init_global[m] : 0.0;
            for (std::size_t k = 0; k < rx.init_elem_idx.size(); ++k) {
                const auto e = static_cast<std::size_t>(rx.init_elem_idx[k]);
                const auto m = static_cast<std::size_t>(rx.init_elem_species[k]);
                if (m >= unm)
                    continue;
                auto& arr = rx.init_elem_is_link[k] ? rx.msx_link_conc : rx.msx_node_conc;
                if (e * unm + m < arr.size())
                    arr[e * unm + m] = rx.init_elem_value[k];
            }
        }
    }

    for (std::size_t r = 0; r < hs.nodes.size(); ++r) {
        const int idx = ctx.node_names.find(hs.nodes[r].id);
        if (idx < 0)
            continue; // already warned by the record pass
        const auto e = static_cast<std::size_t>(idx);
        for (std::size_t s = 0; s < uns; ++s) {
            const std::size_t src = r * uns + s;
            if (src >= hs.node_species.size())
                break;
            const double v = hs.node_species[src];
            if (col_p[s] >= 0) {
                const std::size_t i = e * unp + static_cast<std::size_t>(col_p[s]);
                if (i < ctx.nodes.conc.size())
                    ctx.nodes.conc[i] = v;
                if (i < ctx.nodes.conc_old.size())
                    ctx.nodes.conc_old[i] = v;
            } else if (col_m[s] >= 0) {
                const std::size_t i = e * unm + static_cast<std::size_t>(col_m[s]);
                if (i < ctx.reactions.msx_node_conc.size())
                    ctx.reactions.msx_node_conc[i] = v;
            }
        }
    }
    for (std::size_t r = 0; r < hs.links.size(); ++r) {
        const int idx = ctx.link_names.find(hs.links[r].id);
        if (idx < 0)
            continue;
        const auto e = static_cast<std::size_t>(idx);
        for (std::size_t s = 0; s < uns; ++s) {
            const std::size_t src = r * uns + s;
            if (src >= hs.link_species.size())
                break;
            const double v = hs.link_species[src];
            if (col_p[s] >= 0) {
                const std::size_t i = e * unp + static_cast<std::size_t>(col_p[s]);
                if (i < ctx.links.conc.size())
                    ctx.links.conc[i] = v;
                if (i < ctx.links.conc_old.size())
                    ctx.links.conc_old[i] = v;
            } else if (col_m[s] >= 0) {
                const std::size_t i = e * unm + static_cast<std::size_t>(col_m[s]);
                if (i < ctx.reactions.msx_link_conc.size())
                    ctx.reactions.msx_link_conc[i] = v;
            }
        }
    }
}

#ifdef OPENSWMM_HAS_2D
/** Copy between legacy species-major hotstart rows and live edge-major packets.
 * Caller supplies distinct equal-sized vectors and coherent model-derived species/edge
 * extents. No allocation, validation or independent rollback; empty/single-row copies
 * retain their former representation. Loop order is legacy species then edge. */
void copyAquiferFaceSides(const std::vector<double>& from, std::vector<double>& to,
                          std::size_t species, bool legacy_to_runtime) noexcept {
    if (species < 2 || from.empty()) {
        std::copy(from.begin(), from.end(), to.begin());
        return;
    }
    const auto edges = from.size() / species;
    for (std::size_t row = 0; row < species; ++row)
        for (std::size_t edge = 0; edge < edges; ++edge) {
            const auto legacy = row * edges + edge;
            const auto runtime = edge * species + row;
            if (legacy_to_runtime)
                to[runtime] = from[legacy];
            else
                to[legacy] = from[runtime];
        }
}
#endif

/**
 * @brief Copy active two-zone aquifer and pending surface-interface continuation state.
 *
 * Copies native SI levels/volumes, exchange accumulators, ET state and optional transport/surface
 * interface. Sigma profile is copied only if any cell uses SIGMA closure; caller uses a fresh file
 * to avoid stale fields otherwise. Does not validate state dimensions or capture thermal energy.
 * Allocation may leave partial changes.
 *
 * @param[in] ctx Borrowed live 2D/aquifer/router attachments with coherent aligned state vectors.
 * @param[in,out] hs Borrowed file whose aquifer counts, water levels, ledgers and interface rows
 *     are replaced.
 * @return True for an active aquifer with positive cells; false without it or compiled2D, leaving
 *     block unchanged.
 */
bool captureAquiferBlock(const SimulationContext& ctx, HotStartFile& hs) {
#ifdef OPENSWMM_HAS_2D
    const twoD::SubsurfaceState* st = ctx.twod_io.aquifer_state;
    if (st == nullptr || !st->active || st->n_cells <= 0)
        return false;
    hs.gw_n_cells = static_cast<uint32_t>(st->n_cells);
    hs.gw_hg = st->hg;
    hs.gw_hu = st->hu;
    // The sigma layers are only meaningful if some cell actually uses
    // closure B. Writing them for an all-closure-A model would triple the
    // block for nothing, so a zero layer count is the signal.
    const bool any_sigma = std::any_of(st->closure.begin(), st->closure.end(), [](int8_t c) {
        return c == static_cast<int8_t>(twoD::GwClosure::SIGMA);
    });
    if (any_sigma) {
        hs.gw_m_layers = static_cast<uint32_t>(st->m_layers);
        hs.gw_theta_sigma = st->theta_sigma;
    }
    hs.gw_ledger = {st->led_recharge,     st->led_lateral, st->led_deep,      st->led_node,
                    st->led_dunne,        st->led_caprise, st->led_et,        st->led_infil_in,
                    st->led_init_storage, st->led_link,    st->led_source_in, st->led_source_out,
                    st->led_reject}; // Length-prefixed.
    hs.gw_interface = {st->infil_capacity,
                       st->infil_remaining,
                       st->infil_refresh,
                       st->infil_interval,
                       st->wetting_front,
                       st->reject_last,
                       st->reject_cumulative,
                       st->dunne_cumulative,
                       st->xacc_from_surface,
                       st->xacc_to_surface,
                       st->eacc_L,
                       st->eacc_R,
                       st->nacc,
                       st->lacc};
    const auto* tr = ctx.twod_io.aquifer_transport;
    hs.gw_interface.push_back(tr ? tr->xacc_from_surface : std::vector<double>{});
    hs.gw_interface.push_back(tr ? tr->xacc_to_surface : std::vector<double>{});
    for (const auto* side : {tr ? &tr->sacc_L : nullptr, tr ? &tr->sacc_R : nullptr}) {
        std::vector<double> legacy(side ? side->size() : 0);
        if (side)
            copyAquiferFaceSides(*side, legacy, static_cast<std::size_t>(tr->n_species), false);
        hs.gw_interface.push_back(std::move(legacy));
    }
    hs.gw_interface.push_back(tr ? tr->nacc_mass : std::vector<double>{});
    hs.gw_interface.push_back(tr ? tr->lacc_mass : std::vector<double>{});
    hs.gw_interface.push_back(tr ? tr->node_out_mass : std::vector<double>{});
    const auto* router = ctx.twod_io.surface_router;
    if (router) {
        router->ensureHostLedgers(twoD::ISurfaceSolver::kHostAll);
        const auto& surf = router->state();
        hs.gw_interface.push_back(surf.volume);
        hs.gw_interface.push_back(surf.head);
        hs.gw_interface.push_back(surf.depth);
        hs.gw_interface.push_back(surf.infil_rate);
        hs.gw_interface.push_back(surf.infil_applied);
        hs.gw_interface.push_back(router->infilCumulative());
        hs.gw_interface.push_back({router->infiltrationElapsed()});
        hs.gw_interface.push_back(surf.transport.cell_mass);
    }
    for (const auto* row : std::vector<const std::vector<double>*>{
             &st->et_pending, &st->et_potential_cumulative, &st->et_surface_cumulative,
             &st->et_soil_cumulative, &st->et_unused_cumulative, &st->et_surface_last,
             &st->et_potential_last, &st->et_stress, &st->et_refresh})
        hs.gw_interface.push_back(*row);
    if (router) {
        hs.gw_interface.push_back(router->state().evap_rate);
        hs.gw_interface.push_back({router->state().evap_loss_total});
        if (!router->state().transport.attached_density.empty())
            hs.gw_interface.push_back(router->state().transport.attached_density);
    }
    return true;
#else
    (void)ctx;
    (void)hs;
    return false;
#endif
}

/**
 * @brief Capture the 2D surface of a model without an active aquifer (V20).
 *
 * The aquifer block carried the surface rows only beside an active aquifer, so a plain surface
 * was never saved and a continuation started it dry. This block uses the aquifer layout with the
 * aquifer and ET rows empty: 14 + 7 empty rows, then volume, head, depth, infil_rate,
 * infil_applied, cumulative infiltration, {elapsed}, cell_mass, 9 empty ET rows, evap_rate,
 * {evap_loss_total}, and the face fluxes (edge_flux) as row 40. A mesh with attached (WALL)
 * species appends their densities as row 41. A device backend's arrays are pulled first.
 *
 * @param[in] ctx Borrowed live 2D router attachment.
 * @param[in,out] hs Borrowed file whose aquifer counts and interface rows are replaced.
 * @return True when the surface is active and no aquifer is; false otherwise, leaving hs unchanged.
 */
bool captureSurfaceBlock(const SimulationContext& ctx, HotStartFile& hs) {
#ifdef OPENSWMM_HAS_2D
    const auto* router = ctx.twod_io.surface_router;
    const twoD::SubsurfaceState* st = ctx.twod_io.aquifer_state;
    if (!router || !router->isActive() || (st != nullptr && st->active && st->n_cells > 0))
        return false;
    router->ensureHostLedgers(twoD::ISurfaceSolver::kHostAll);
    const auto& surf = router->state();
    hs.gw_n_cells = 0;
    hs.gw_interface.assign(21, std::vector<double>{});
    hs.gw_interface.push_back(surf.volume);
    hs.gw_interface.push_back(surf.head);
    hs.gw_interface.push_back(surf.depth);
    hs.gw_interface.push_back(surf.infil_rate);
    hs.gw_interface.push_back(surf.infil_applied);
    hs.gw_interface.push_back(router->infilCumulative());
    hs.gw_interface.push_back({router->infiltrationElapsed()});
    hs.gw_interface.push_back(surf.transport.cell_mass);
    for (int k = 0; k < 9; ++k)
        hs.gw_interface.emplace_back();
    hs.gw_interface.push_back(surf.evap_rate);
    hs.gw_interface.push_back({surf.evap_loss_total});
    hs.gw_interface.push_back(surf.edge_flux);
    if (!surf.transport.attached_density.empty())
        hs.gw_interface.push_back(surf.transport.attached_density);
    return true;
#else
    (void)ctx;
    (void)hs;
    return false;
#endif
}

/**
 * @brief Copy active aquifer species masses and per-species accounting ledgers.
 *
 * Flattens thirteen ledger terms per species; does not validate finite values, shapes, unit
 * compatibility or species-name uniqueness. Allocation can leave partial block changes.
 *
 * @param[in] ctx Borrowed active transport with aligned row names/mass/ledger vectors in native
 *     species mass units.
 * @param[in,out] hs Borrowed file; gw_n_cells must already match transport cells, then
 *     species/mass/ledger arrays are replaced.
 * @return True on capture, false without active species/matching cells/compiled2D.
 */
bool captureAquiferSpeciesBlock(const SimulationContext& ctx, HotStartFile& hs) {
#ifdef OPENSWMM_HAS_2D
    const twoD::SubsurfaceTransportState* tr = ctx.twod_io.aquifer_transport;
    if (tr == nullptr || !tr->active() || hs.gw_n_cells == 0)
        return false;
    if (static_cast<uint32_t>(tr->n_cells) != hs.gw_n_cells)
        return false;
    hs.gw_species = tr->row_names;
    hs.gw_sat_mass = tr->sat_mass;
    hs.gw_unsat_mass = tr->unsat_mass;
    hs.gw_species_ledger.assign(static_cast<std::size_t>(tr->n_species) *
                                    static_cast<std::size_t>(HotStartFile::kGwSpeciesLedgerTerms),
                                0.0);
    for (int s = 0; s < tr->n_species; ++s) {
        const auto u = static_cast<std::size_t>(s);
        double* d = &hs.gw_species_ledger[u * HotStartFile::kGwSpeciesLedgerTerms];
        d[0] = tr->init_mass[u];
        d[1] = tr->gained_infil[u];
        d[2] = tr->gained_node[u];
        d[3] = tr->gained_link[u];
        d[4] = tr->net_lateral[u];
        d[5] = tr->lost_deep[u];
        d[6] = tr->lost_node[u];
        d[7] = tr->lost_link[u];
        d[8] = tr->lost_dunne[u];
        d[9] = tr->lost_et[u];
        d[10] = tr->lost_reaction[u];
        d[11] = tr->gained_source[u];
        d[12] = tr->lost_source[u];
    }
    return true;
#else
    (void)ctx;
    (void)hs;
    return false;
#endif
}

/**
 * @brief Restore matching aquifer species by name while retaining unmatched model seeds.
 *
 * No-op without active transport/species or matching cells, and without compiled2D. Copies
 * available saturated/unsaturated mass prefixes and legacy eleven or current thirteen ledger terms.
 * Missing entries retain current state; unknown species are dropped with warning. Cells match by
 * index, not geometry; no finite/unit checks or rollback.
 *
 * @param[in] hs Borrowed aquifer mass block; saved cell count must match live transport.
 * @param[in,out] ctx Borrowed initialized aquifer transport with aligned destination mass/ledger
 *     vectors.
 * @param[in] warn Synchronous callable invoked once for dropped file species; copy transient
 *     message if retained.
 */
void restoreAquiferSpeciesBlock(const HotStartFile& hs, SimulationContext& ctx,
                                const std::function<void(const std::string&)>& warn) {
#ifdef OPENSWMM_HAS_2D
    twoD::SubsurfaceTransportState* tr = ctx.twod_io.aquifer_transport;
    if (tr == nullptr || !tr->active() || hs.gw_species.empty())
        return;
    if (static_cast<uint32_t>(tr->n_cells) != hs.gw_n_cells)
        return; // V5 already warned
    const auto nc = static_cast<std::size_t>(tr->n_cells);
    std::string dropped;
    for (std::size_t fs = 0; fs < hs.gw_species.size(); ++fs) {
        const int row = tr->rowIndex(hs.gw_species[fs]);
        if (row < 0) {
            if (!dropped.empty())
                dropped += ", ";
            dropped += hs.gw_species[fs];
            continue;
        }
        const auto src = fs * nc;
        const auto dst = static_cast<std::size_t>(row) * nc;
        for (std::size_t c = 0; c < nc; ++c) {
            if (src + c < hs.gw_sat_mass.size())
                tr->sat_mass[dst + c] = hs.gw_sat_mass[src + c];
            if (src + c < hs.gw_unsat_mass.size())
                tr->unsat_mass[dst + c] = hs.gw_unsat_mass[src + c];
        }
        const auto lsrc = fs * static_cast<std::size_t>(HotStartFile::kGwSpeciesLedgerTerms);
        if (lsrc + 10 < hs.gw_species_ledger.size()) {
            const double* d = &hs.gw_species_ledger[lsrc];
            const auto u = static_cast<std::size_t>(row);
            tr->init_mass[u] = d[0];
            tr->gained_infil[u] = d[1];
            tr->gained_node[u] = d[2];
            tr->gained_link[u] = d[3];
            tr->net_lateral[u] = d[4];
            tr->lost_deep[u] = d[5];
            tr->lost_node[u] = d[6];
            tr->lost_link[u] = d[7];
            tr->lost_dunne[u] = d[8];
            tr->lost_et[u] = d[9];
            tr->lost_reaction[u] = d[10];
            if (lsrc + 12 < hs.gw_species_ledger.size()) {
                tr->gained_source[u] = d[11];
                tr->lost_source[u] = d[12];
            }
        }
    }
    if (!dropped.empty())
        warn("Hot start: the file carries aquifer species (" + dropped +
             ") this model does not have — their stored mass was dropped. "
             "Species are matched by name, so a [POLLUTANTS] change between "
             "runs drops exactly what it removed and keeps the rest.");
#else
    (void)hs;
    (void)ctx;
    (void)warn;
#endif
}

/// …and back. Cells are matched by INDEX, so a mismatched count is refused
/// outright: applying cell 400's table to cell 400 of a different mesh is a
/// silent, plausible-looking corruption, which is worse than not restarting.
// Validate the new interface before any hotstart state is changed. A
// mismatched pending-volume layout cannot safely be restored in part.
/**
 * @brief Check V12/V13 pending surface-aquifer interface dimensions without mutation.
 *
 * Checks current interface schema dimensions including optional router/ET rows; does not validate
 * numeric values, cell geometry, material identity or all other hotstart blocks. Temporary vector
 * allocation can throw.
 *
 * @param[in] hs Borrowed saved interface rows, version and species ordering.
 * @param[in] ctx Borrowed live aquifer/transport/router attachments with coherent vector sizes.
 * @return True for compatible expected row counts/sizes and species order; also true for pre-V12,
 *     empty, inactive/missing or uncompiled aquifer.
 */
bool validAquiferInterface(const HotStartFile& hs, const SimulationContext& ctx) {
#ifdef OPENSWMM_HAS_2D
    if (hs.header.version < 12u || hs.gw_interface.empty())
        return true;
    const auto* st = ctx.twod_io.aquifer_state;
    if (!st || !st->active)
        return true;
    const auto* tr = ctx.twod_io.aquifer_transport;
    const auto* router = ctx.twod_io.surface_router;
    if (tr && hs.gw_species != tr->row_names)
        return false;
    std::vector<const std::vector<double>*> fields = {&st->infil_capacity,
                                                      &st->infil_remaining,
                                                      &st->infil_refresh,
                                                      &st->infil_interval,
                                                      &st->wetting_front,
                                                      &st->reject_last,
                                                      &st->reject_cumulative,
                                                      &st->dunne_cumulative,
                                                      &st->xacc_from_surface,
                                                      &st->xacc_to_surface,
                                                      &st->eacc_L,
                                                      &st->eacc_R,
                                                      &st->nacc,
                                                      &st->lacc};
    if (tr)
        fields.insert(fields.end(),
                      {&tr->xacc_from_surface, &tr->xacc_to_surface, &tr->sacc_L, &tr->sacc_R,
                       &tr->nacc_mass, &tr->lacc_mass, &tr->node_out_mass});
    else
        fields.resize(21, nullptr);
    if (router) {
        const auto& surf = router->state();
        fields.insert(fields.end(), {&surf.volume, &surf.head, &surf.depth, &surf.infil_rate,
                                     &surf.infil_applied});
    }
    const auto& rows = hs.gw_interface;
    const std::size_t base = router ? 29u : 21u;
    const std::size_t count = base + (hs.header.version >= 13u ? (router ? 11u : 9u) : 0u);
    if (rows.size() != count && !(router && rows.size() == count + 1)) // + attached densities
        return false;
    if (hs.header.version >= 13u) {
        for (std::size_t k = 0; k < 9; ++k)
            if (rows[base + k].size() != static_cast<std::size_t>(st->n_cells))
                return false;
        if (router && (rows[base + 9].size() != router->state().evap_rate.size() ||
                       rows[base + 10].size() != 1))
            return false;
    }
    for (std::size_t k = 0; k < fields.size(); ++k)
        if (rows[k].size() != (fields[k] ? fields[k]->size() : 0u))
            return false;
    return !router ||
           (rows[26].size() == router->infilCumulative().size() && rows[27].size() == 1 &&
            rows[28].size() == router->state().transport.cell_mass.size());
#else
    (void)hs;
    (void)ctx;
    return true;
#endif
}

#ifdef OPENSWMM_HAS_2D
/**
 * @brief Restore the bed densities of a mesh's attached (WALL) species from their optional row.
 * @param[in] rows Validated interface rows of the file.
 * @param[in] at Position the row takes when the file has one.
 * @param[in,out] tr Initialized surface transport; keeps its [2D_INITIAL_QUALITY] densities when
 * the file has none that fit.
 * @param[in] warn Synchronous diagnostic callable, used when the file and the model disagree.
 */
void restoreAttachedDensity(const std::vector<std::vector<double>>& rows, std::size_t at,
                            twoD::SurfaceTransportState& tr,
                            const std::function<void(const std::string&)>& warn) {
    const bool present = rows.size() > at;
    if (!present && tr.attached_density.empty())
        return;
    if (present && rows[at].size() == tr.attached_density.size())
        tr.attached_density = rows[at];
    else
        warn("Hot start: the attached (WALL) species of the 2D mesh do not match the file; their "
             "densities start from [2D_INITIAL_QUALITY].");
}
#endif

/**
 * @brief Restore aquifer levels, ledgers and compatible held surface-interface state.
 *
 * No-op for absent/inactive/empty/uncompiled aquifer; count mismatch warns and leaves aquifer
 * unchanged. Clamps hg to0..zs and hu>=0, restores sigma only for matching layer count/shape, and
 * copies available ledger versions. Valid V12/V13 interface restores exchanges/surface inventories
 * and pending receipts; invalid interface warns after earlier level/ledger changes. Older files
 * retain reconstructed interface, V12 lacks shared ET demand. No complete atomicity,
 * geometry/finite check or thermal restore.
 *
 * @param[in] hs Borrowed validated file, with cell-index identity established by caller.
 * @param[in,out] ctx Borrowed initialized aquifer/router; destination vectors must be aligned and
 *     live.
 * @param[in] warn Synchronous diagnostic callable for count/layer/interface incompatibility and
 *     legacy continuation limitations.
 */
void restoreAquiferBlock(const HotStartFile& hs, SimulationContext& ctx,
                         const std::function<void(const std::string&)>& warn) {
#ifdef OPENSWMM_HAS_2D
    twoD::SubsurfaceState* st = ctx.twod_io.aquifer_state;
    auto* surface_router = ctx.twod_io.surface_router;
    const bool surface_only_model =
        (st == nullptr || !st->active) && surface_router && surface_router->isActive();
    if (surface_only_model && hs.gw_n_cells == 0 && hs.header.version >= 20u &&
        !hs.gw_interface.empty()) {
        // V20: the surface of a model without an aquifer, at the aquifer layout's positions.
        const auto& rows = hs.gw_interface;
        auto& surf = surface_router->hotstartState();
        const std::size_t nt = surf.volume.size();
        const bool sized =
            rows.size() >= 41 && rows[21].size() == nt && rows[22].size() == nt &&
            rows[23].size() == nt && rows[24].size() == surf.infil_rate.size() &&
            rows[25].size() == surf.infil_applied.size() &&
            rows[26].size() == surface_router->infilCumulative().size() && rows[27].size() == 1 &&
            (rows[28].empty() || rows[28].size() == surf.transport.cell_mass.size()) &&
            rows[38].size() == surf.evap_rate.size() && rows[39].size() == 1 &&
            (rows[40].empty() || rows[40].size() == surf.edge_flux.size());
        if (!sized) {
            warn("Hot start: the file's 2D surface does not match this mesh; the surface starts "
                 "from its initial state.");
            return;
        }
        surf.volume = rows[21];
        surf.head = rows[22];
        surf.depth = rows[23];
        surf.infil_rate = rows[24];
        ++surf.infil_epoch;
        surf.infil_applied = rows[25];
        surface_router->restoreInfiltration(rows[26], rows[27][0]);
        if (!rows[28].empty())
            surf.transport.cell_mass = rows[28];
        surf.evap_rate = rows[38];
        ++surf.evap_epoch;
        surf.evap_loss_total = rows[39][0];
        if (!rows[40].empty())
            surf.edge_flux = rows[40];
        restoreAttachedDensity(rows, 41, surf.transport, warn);
        surface_router->surfaceRestoredFromHotstart(ctx);
        return;
    }
    if (surface_only_model && hs.gw_interface.empty())
        warn("Hot start: the file carries no 2D surface (written before V20); the surface starts "
             "from its initial state.");
    if (st == nullptr || !st->active || hs.gw_n_cells == 0)
        return;
    if (static_cast<int>(hs.gw_n_cells) != st->n_cells) {
        warn("Hot start: the file carries " + std::to_string(hs.gw_n_cells) +
             " groundwater cells but this model has " + std::to_string(st->n_cells) +
             " — the aquifer state was NOT restored (cells are matched by "
             "index; a mesh has no cell ids).");
        return;
    }
    const auto nc = static_cast<std::size_t>(st->n_cells);
    for (std::size_t i = 0; i < nc && i < hs.gw_hg.size(); ++i)
        st->hg[i] = std::min(std::max(hs.gw_hg[i], 0.0), st->zs[i]);
    for (std::size_t i = 0; i < nc && i < hs.gw_hu.size(); ++i)
        st->hu[i] = std::max(hs.gw_hu[i], 0.0);
    if (hs.gw_m_layers > 0) {
        if (static_cast<int>(hs.gw_m_layers) != st->m_layers) {
            warn("Hot start: the file has " + std::to_string(hs.gw_m_layers) +
                 " sigma layers and this model has " + std::to_string(st->m_layers) +
                 " — the columns were left at their seeded profiles. Set "
                 "M_LAYERS to match, or accept the reseed.");
        } else if (hs.gw_theta_sigma.size() == st->theta_sigma.size()) {
            st->theta_sigma = hs.gw_theta_sigma;
        }
    }
    if (hs.gw_ledger.size() >= 9) {
        st->led_recharge = hs.gw_ledger[0];
        st->led_lateral = hs.gw_ledger[1];
        st->led_deep = hs.gw_ledger[2];
        st->led_node = hs.gw_ledger[3];
        st->led_dunne = hs.gw_ledger[4];
        st->led_caprise = hs.gw_ledger[5];
        st->led_et = hs.gw_ledger[6];
        st->led_infil_in = hs.gw_ledger[7];
        st->led_init_storage = hs.gw_ledger[8];
        if (hs.gw_ledger.size() >= 10)
            st->led_link = hs.gw_ledger[9];
        if (hs.gw_ledger.size() >= 13)
            st->led_reject = hs.gw_ledger[12];
        if (hs.gw_ledger.size() >= 12) {
            st->led_source_in = hs.gw_ledger[10];
            st->led_source_out = hs.gw_ledger[11];
        }
    }
    if (hs.header.version >= 12u && !hs.gw_interface.empty()) {
        std::vector<std::vector<double>*> targets = {&st->infil_capacity,
                                                     &st->infil_remaining,
                                                     &st->infil_refresh,
                                                     &st->infil_interval,
                                                     &st->wetting_front,
                                                     &st->reject_last,
                                                     &st->reject_cumulative,
                                                     &st->dunne_cumulative,
                                                     &st->xacc_from_surface,
                                                     &st->xacc_to_surface,
                                                     &st->eacc_L,
                                                     &st->eacc_R,
                                                     &st->nacc,
                                                     &st->lacc};
        auto* tr = ctx.twod_io.aquifer_transport;
        if (tr) {
            targets.push_back(&tr->xacc_from_surface);
            targets.push_back(&tr->xacc_to_surface);
            targets.push_back(&tr->sacc_L);
            targets.push_back(&tr->sacc_R);
            targets.push_back(&tr->nacc_mass);
            targets.push_back(&tr->lacc_mass);
            targets.push_back(&tr->node_out_mass);
        }
        if (!tr)
            targets.resize(21, nullptr);
        auto* router = ctx.twod_io.surface_router;
        if (router) {
            auto& surf = router->state();
            targets.push_back(&surf.volume);
            targets.push_back(&surf.head);
            targets.push_back(&surf.depth);
            targets.push_back(&surf.infil_rate);
            targets.push_back(&surf.infil_applied);
        }
        const auto& rows = hs.gw_interface;
        if (validAquiferInterface(hs, ctx)) {
            if (hs.header.version >= 13u) {
                const std::size_t base = router ? 29u : 21u;
                std::vector<std::vector<double>*> et = {&st->et_pending,
                                                        &st->et_potential_cumulative,
                                                        &st->et_surface_cumulative,
                                                        &st->et_soil_cumulative,
                                                        &st->et_unused_cumulative,
                                                        &st->et_surface_last,
                                                        &st->et_potential_last,
                                                        &st->et_stress,
                                                        &st->et_refresh};
                for (std::size_t k = 0; k < et.size(); ++k)
                    *et[k] = rows[base + k];
                if (router) {
                    router->state().evap_rate = rows[base + 9];
                    ++router->state().evap_epoch;
                    router->state().evap_loss_total = rows[base + 10][0];
                }
            } else
                warn(
                    "Hot start V12 lacks pending shared ET demand; atmospheric accounting begins with subsequent surface intervals.");
            for (std::size_t k = 0; k < targets.size(); ++k)
                if (targets[k]) {
                    if (tr && (targets[k] == &tr->sacc_L || targets[k] == &tr->sacc_R))
                        copyAquiferFaceSides(rows[k], *targets[k],
                                             static_cast<std::size_t>(tr->n_species), true);
                    else
                        *targets[k] = rows[k];
                }
            if (router) {
                router->restoreInfiltration(rows[26], rows[27][0]);
                router->state().transport.cell_mass = rows[28];
                if (hs.header.version >= 13u)
                    restoreAttachedDensity(rows, 40, router->state().transport, warn);
                router->ledgersChangedOnHost(twoD::ISurfaceSolver::kLedgerApplied |
                                             twoD::ISurfaceSolver::kHostMass);
                router->subsurface().restorePendingSurface();
                router->surfaceRestoredFromHotstart(ctx);
            }
        } else
            warn("Hot start: incompatible V12 surface/aquifer interface dimensions");
    } else if (st->active) {
        warn(
            "Hot start: pre-V12 aquifer file has no held receiving allowance or pending deliveries; interface continuation is reconstructed");
    }
#else
    (void)hs;
    (void)ctx;
    (void)warn;
#endif
}

} // namespace

HotStartFile* HotStartManager::save(const SimulationContext& ctx, const std::string& path,
                                    std::string* bytes) {
    tl_last_io_error.clear();

    if (ctx.state_accessors.has_fv_retained_dry_mass &&
        ctx.state_accessors.has_fv_retained_dry_mass() && !ctx.state_accessors.get_fv_dry_state) {
        tl_last_io_error =
            "Hotstart cannot preserve retained FV dry scalar inventory; save after it remobilizes.";
        return nullptr;
    }
    if (!ctx.reactions.lid_controls.empty()) {
        tl_last_io_error = "LID reaction inventories require a full native engine checkpoint";
        return nullptr;
    }
    if (independentGroundwaterRestart(ctx)) {
        tl_last_io_error =
            "Independent groundwater hotstart needs the complete routing and surface clocks. Start a checkpoint session or configure a native SAVE HOTSTART before starting the run.";
        return nullptr;
    }
    if (coupledThermalRestartUnsupported(ctx)) {
        tl_last_io_error =
            "Coupled mesh/ground heat hotstart requires its thermal energy restart extension";
        return nullptr;
    }
    if (meshLidRestartUnsupported(ctx)) {
        tl_last_io_error = "Mesh LID hotstart requires the R5 joint owner restart extension";
        return nullptr;
    }
    if (ctx.runtime_coupling_used) {
        tl_last_io_error =
            "Hotstart cannot preserve runtime 2D coupling prescriptions and receipts";
        return nullptr;
    }

    if (ctx.options.heat_transport || ctx.lid_layer_state.active() ||
        (ctx.options.quality_solver != QualitySolverKind::LEGACY &&
         (ctx.options.water_age || ctx.n_pollutants() > 0 || ctx.reactions.configured))) {
        tl_last_io_error =
            "Record hotstart cannot preserve heat, LID-layer age or ARD/LAGRANGIAN inventories; use a supported full engine checkpoint.";
        return nullptr;
    }

    // Auto-promote to V2 when ctx exposes solver-internal state via
    // accessors, and to V3 when water age is tracked (A2a — the age field
    // rides every node/link record; V3 implies the V2 subcatch fields,
    // written as defaults when no accessors are wired).
    const bool use_v2 = ctx.state_accessors.can_read();

    auto* hs = new HotStartFile();
    hs->path = path;

    // Header. V4 (U2) whenever the model carries species: the block is
    // written after the subcatchments and implies the V3 age field.
    hs->header.version = ctx.options.water_age ? 3u : (use_v2 ? 2u : 1u);
    if (captureSpeciesBlock(ctx, *hs))
        hs->header.version = 4u;
    // V5 (G1) implies V4: the aquifer block sits after the species block, so
    // a reader that stops at V4 still reads a coherent file.
    bool surface_block = false;
    if (captureAquiferBlock(ctx, *hs)) {
        hs->header.version = 5u;
        if (captureAquiferSpeciesBlock(ctx, *hs)) {
            hs->header.version = 6u;
            for (std::size_t i = 0; i < hs->gw_species.size(); ++i)
                if (hs->gw_species_ledger[i * HotStartFile::kGwSpeciesLedgerTerms + 11] != 0.0 ||
                    hs->gw_species_ledger[i * HotStartFile::kGwSpeciesLedgerTerms + 12] != 0.0)
                    hs->header.version = 7u;
        }
    } else {
        surface_block = captureSurfaceBlock(ctx, *hs);
    }
    hs->header.timestamp = static_cast<int64_t>(std::time(nullptr));
    hs->header.sim_time = ctx.current_time;
    hs->header.start_date = ctx.options.start_date;
    hs->header.end_date = ctx.options.end_date;
    hs->header.crs = ctx.spatial.crs;

    // Nodes — capture depth/head/volume from live SoA arrays
    const int n_nodes = ctx.n_nodes();
    hs->nodes.resize(static_cast<std::size_t>(n_nodes));
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        hs->nodes[ui].id = ctx.node_names.name_of(i);
        hs->nodes[ui].depth = ctx.nodes.depth[ui];
        hs->nodes[ui].head = ctx.nodes.head[ui];
        hs->nodes[ui].volume = ctx.nodes.volume[ui];
        if (lidnode::active(ctx, i)) {
            hs->header.version = std::max(hs->header.version, 10u);
            const auto& state =
                ctx.node_subtypes.storages.lid_state[ctx.node_subtypes.storage_row(i)];
            hs->nodes[ui].lid_treated_volume = state.treated_volume;
            hs->nodes[ui].lid_quality_mass = state.quality_mass;
            if (state.richards) {
                hs->header.version = 11u;
                const auto stack = lidnode::layers(
                    ctx, ctx.node_subtypes.storages.lid[ctx.node_subtypes.storage_row(i)].control);
                for (std::size_t k = 0; k < state.cells.size(); ++k) {
                    const auto& cell = state.cells[k];
                    const auto& p = stack[cell.layer - 1].retention;
                    auto& values = hs->nodes[ui].lid_richards;
                    values.insert(values.end(),
                                  {state.richards_water[k], p.theta_r, p.alpha, p.n, p.l,
                                   p.specific_storage, cell.conductivity, cell.wilting_point});
                }
            }
            if (state.infiltration_cell >= 0) {
                const auto& ga = state.surface_infil;
                hs->nodes[ui].lid_infiltration = {ga.S,
                                                  ga.Ks,
                                                  ga.IMDmax,
                                                  ga.IMD,
                                                  ga.F,
                                                  ga.Fu,
                                                  ga.Fumax,
                                                  ga.Lu,
                                                  ga.T,
                                                  state.infiltration_head,
                                                  ga.saturated ? 1.0 : 0.0};
            }
            for (const auto& c : state.cells)
                hs->nodes[ui].lid_cells.push_back(
                    {c.layer, c.bottom, c.top, c.porosity, c.geometric_volume, c.theta});
        }
        if (ctx.options.water_age && ui < ctx.water_age_state.node_age.size())
            hs->nodes[ui].age = ctx.water_age_state.node_age[ui];
    }

    // Links
    const int n_links = ctx.n_links();
    hs->links.resize(static_cast<std::size_t>(n_links));
    for (int i = 0; i < n_links; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        hs->links[ui].id = ctx.link_names.name_of(i);
        hs->links[ui].flow = ctx.links.flow[ui];
        hs->links[ui].depth = ctx.links.depth[ui];
        hs->links[ui].volume = ctx.links.volume[ui];
        if (ctx.options.water_age && ui < ctx.water_age_state.link_age.size())
            hs->links[ui].age = ctx.water_age_state.link_age[ui];
    }

    // Subcatchments — V2 includes infil + GW state pulled via accessors
    const int n_sub = ctx.n_subcatches();
    hs->subcatches.resize(static_cast<std::size_t>(n_sub));
    for (int i = 0; i < n_sub; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        auto& rec = hs->subcatches[ui];
        rec.id = ctx.subcatch_names.name_of(i);
        rec.runoff = ctx.subcatches.runoff[ui];
        rec.gwater = ctx.subcatches.gw_flow[ui];

        if (use_v2) {
            if (ctx.state_accessors.get_infil_state) {
                ctx.state_accessors.get_infil_state(i, rec.infil_model, rec.infil);
            } else {
                rec.infil_model = 0;
            }
            if (ctx.state_accessors.get_gw_state) {
                ctx.state_accessors.get_gw_state(i, rec.gw_theta, rec.gw_lower_depth);
            }
        }
    }

    if (!hs->gw_interface.empty())
        hs->header.version = std::max(hs->header.version, 13u);
    try {
        if (ctx.state_accessors.get_fv_dry_state)
            hs->fv_dry_state = ctx.state_accessors.get_fv_dry_state();
        if (ctx.state_accessors.get_snow_state)
            hs->snow_state = ctx.state_accessors.get_snow_state();
        if (!hs->snow_state.empty())
            hs->header.version = 14u;
        if (ctx.state_accessors.get_surface_state)
            hs->surface_state = ctx.state_accessors.get_surface_state();
        if (!hs->surface_state.empty())
            hs->header.version = 16u;
#ifdef OPENSWMM_HAS_2D
        if (ctx.twod_io.surface_router)
            hs->gw_transport_state =
                ctx.twod_io.surface_router->subsurface().transportRestartState();
        if (!hs->gw_transport_state.empty())
            hs->header.version = 17u;
#endif
        if (!hs->fv_dry_state.empty())
            hs->header.version = 18u;
        if (surface_block)
            hs->header.version =
                std::max(hs->header.version, 20u); // the 2D surface without an aquifer
    } catch (const std::exception& e) {
        tl_last_io_error = e.what();
        delete hs;
        return nullptr;
    }
    if (bytes ? !encode(*hs, *bytes) : !write_file(*hs, path)) {
        delete hs;
        return nullptr;
    }

    return hs;
}

// ============================================================================
// HotStartManager::save() — V2 overload with infil + GW state (Gap #54)
// ============================================================================

HotStartFile* HotStartManager::save(const SimulationContext& ctx,
                                    const runoff::RunoffSolver* runoff_solver,
                                    const groundwater::GWSolver* gw_solver,
                                    const std::string& path) {
    return save_with_engine_checkpoint(ctx, runoff_solver, gw_solver, path, {});
}

HotStartFile* HotStartManager::save_with_engine_checkpoint(
    const SimulationContext& ctx, const runoff::RunoffSolver* runoff_solver,
    const groundwater::GWSolver* gw_solver, const std::string& path,
    const std::string& engine_checkpoint, std::string* bytes) {
    tl_last_io_error.clear();

    if (ctx.state_accessors.has_fv_retained_dry_mass &&
        ctx.state_accessors.has_fv_retained_dry_mass() && !ctx.state_accessors.get_fv_dry_state) {
        tl_last_io_error =
            "Hotstart cannot preserve retained FV dry scalar inventory; save after it remobilizes.";
        return nullptr;
    }
    if (engine_checkpoint.empty() && !ctx.reactions.lid_controls.empty()) {
        tl_last_io_error = "LID reaction inventories require a full native engine checkpoint";
        return nullptr;
    }
    if (engine_checkpoint.empty() && independentGroundwaterRestart(ctx)) {
        tl_last_io_error =
            "Independent groundwater hotstart needs a prepared complete engine checkpoint.";
        return nullptr;
    }
    if (engine_checkpoint.empty() && coupledThermalRestartUnsupported(ctx)) {
        tl_last_io_error =
            "Coupled mesh/ground heat hotstart requires its thermal energy restart extension";
        return nullptr;
    }
    if (engine_checkpoint.empty() && meshLidRestartUnsupported(ctx)) {
        tl_last_io_error = "Mesh LID hotstart requires the R5 joint owner restart extension";
        return nullptr;
    }
    if (engine_checkpoint.empty() && ctx.runtime_coupling_used) {
        tl_last_io_error =
            "Hotstart cannot preserve runtime 2D coupling prescriptions and receipts";
        return nullptr;
    }
    if (engine_checkpoint.size() > 512u * 1024u * 1024u) {
        tl_last_io_error = "Native engine hotstart checkpoint exceeds the 512 MiB limit";
        return nullptr;
    }

    if (engine_checkpoint.empty() &&
        (ctx.options.heat_transport || ctx.lid_layer_state.active() ||
         (ctx.options.quality_solver != QualitySolverKind::LEGACY &&
          (ctx.options.water_age || ctx.n_pollutants() > 0 || ctx.reactions.configured)))) {
        tl_last_io_error =
            "Record hotstart requires a full engine checkpoint for heat, LID layers or ARD/LAGRANGIAN inventories.";
        return nullptr;
    }

    auto* hs = new HotStartFile();
    hs->path = path;

    // Header — V2 (V4 when the model carries species, U2)
    hs->header.version = 2;
    if (captureSpeciesBlock(ctx, *hs))
        hs->header.version = 4u;
    // V5 (G1) implies V4: the aquifer block sits after the species block, so
    // a reader that stops at V4 still reads a coherent file.
    bool surface_block = false;
    if (captureAquiferBlock(ctx, *hs)) {
        hs->header.version = 5u;
        if (captureAquiferSpeciesBlock(ctx, *hs)) {
            hs->header.version = 6u;
            for (std::size_t i = 0; i < hs->gw_species.size(); ++i)
                if (hs->gw_species_ledger[i * HotStartFile::kGwSpeciesLedgerTerms + 11] != 0.0 ||
                    hs->gw_species_ledger[i * HotStartFile::kGwSpeciesLedgerTerms + 12] != 0.0)
                    hs->header.version = 7u;
        }
    } else {
        surface_block = captureSurfaceBlock(ctx, *hs);
    }
    hs->header.timestamp = static_cast<int64_t>(std::time(nullptr));
    hs->header.sim_time = ctx.current_time;
    hs->header.start_date = ctx.options.start_date;
    hs->header.end_date = ctx.options.end_date;
    hs->header.crs = ctx.spatial.crs;

    // Nodes
    const int n_nodes = ctx.n_nodes();
    hs->nodes.resize(static_cast<std::size_t>(n_nodes));
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        hs->nodes[ui].id = ctx.node_names.name_of(i);
        hs->nodes[ui].depth = ctx.nodes.depth[ui];
        hs->nodes[ui].head = ctx.nodes.head[ui];
        hs->nodes[ui].volume = ctx.nodes.volume[ui];
        if (lidnode::active(ctx, i)) {
            hs->header.version = std::max(hs->header.version, 10u);
            const auto& state =
                ctx.node_subtypes.storages.lid_state[ctx.node_subtypes.storage_row(i)];
            hs->nodes[ui].lid_treated_volume = state.treated_volume;
            hs->nodes[ui].lid_quality_mass = state.quality_mass;
            if (state.richards) {
                hs->header.version = 11u;
                const auto stack = lidnode::layers(
                    ctx, ctx.node_subtypes.storages.lid[ctx.node_subtypes.storage_row(i)].control);
                for (std::size_t k = 0; k < state.cells.size(); ++k) {
                    const auto& cell = state.cells[k];
                    const auto& p = stack[cell.layer - 1].retention;
                    auto& values = hs->nodes[ui].lid_richards;
                    values.insert(values.end(),
                                  {state.richards_water[k], p.theta_r, p.alpha, p.n, p.l,
                                   p.specific_storage, cell.conductivity, cell.wilting_point});
                }
            }
            if (state.infiltration_cell >= 0) {
                const auto& ga = state.surface_infil;
                hs->nodes[ui].lid_infiltration = {ga.S,
                                                  ga.Ks,
                                                  ga.IMDmax,
                                                  ga.IMD,
                                                  ga.F,
                                                  ga.Fu,
                                                  ga.Fumax,
                                                  ga.Lu,
                                                  ga.T,
                                                  state.infiltration_head,
                                                  ga.saturated ? 1.0 : 0.0};
            }
            for (const auto& c : state.cells)
                hs->nodes[ui].lid_cells.push_back(
                    {c.layer, c.bottom, c.top, c.porosity, c.geometric_volume, c.theta});
        }
        if (ctx.options.water_age && ui < ctx.water_age_state.node_age.size())
            hs->nodes[ui].age = ctx.water_age_state.node_age[ui];
    }

    // Links
    const int n_links = ctx.n_links();
    hs->links.resize(static_cast<std::size_t>(n_links));
    for (int i = 0; i < n_links; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        hs->links[ui].id = ctx.link_names.name_of(i);
        hs->links[ui].flow = ctx.links.flow[ui];
        hs->links[ui].depth = ctx.links.depth[ui];
        hs->links[ui].volume = ctx.links.volume[ui];
        if (ctx.options.water_age && ui < ctx.water_age_state.link_age.size())
            hs->links[ui].age = ctx.water_age_state.link_age[ui];
    }

    // Subcatchments — V2: include infil + GW state
    const int n_sub = ctx.n_subcatches();
    hs->subcatches.resize(static_cast<std::size_t>(n_sub));
    for (int i = 0; i < n_sub; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        auto& rec = hs->subcatches[ui];
        rec.id = ctx.subcatch_names.name_of(i);
        rec.runoff = ctx.subcatches.runoff[ui];
        rec.gwater = ctx.subcatches.gw_flow[ui];

        // Infiltration state
        if (runoff_solver) {
            runoff_solver->infil_get_state(i, rec.infil_model, rec.infil);
        } else {
            rec.infil_model = 0;
        }

        // GW zone state
        if (gw_solver) {
            const auto& gwa = gw_solver->state();
            if (ui < gwa.theta.size()) {
                rec.gw_theta = gwa.theta[ui];
                rec.gw_lower_depth = ui < gwa.lower_depth.size() ? gwa.lower_depth[ui] : 0.0;
            }
        }
    }

    if (!hs->gw_interface.empty())
        hs->header.version = std::max(hs->header.version, 13u);
    try {
        if (ctx.state_accessors.get_fv_dry_state)
            hs->fv_dry_state = ctx.state_accessors.get_fv_dry_state();
        if (ctx.state_accessors.get_snow_state)
            hs->snow_state = ctx.state_accessors.get_snow_state();
        if (!hs->snow_state.empty())
            hs->header.version = 14u;
        if (ctx.state_accessors.get_surface_state)
            hs->surface_state = ctx.state_accessors.get_surface_state();
        if (!hs->surface_state.empty())
            hs->header.version = 16u;
#ifdef OPENSWMM_HAS_2D
        if (ctx.twod_io.surface_router)
            hs->gw_transport_state =
                ctx.twod_io.surface_router->subsurface().transportRestartState();
        if (!hs->gw_transport_state.empty())
            hs->header.version = 17u;
#endif
        if (!hs->fv_dry_state.empty())
            hs->header.version = 18u;
        if (surface_block)
            hs->header.version =
                std::max(hs->header.version, 20u); // the 2D surface without an aquifer
    } catch (const std::exception& e) {
        tl_last_io_error = e.what();
        delete hs;
        return nullptr;
    }
    if (!engine_checkpoint.empty()) {
        hs->engine_checkpoint = engine_checkpoint;
        hs->header.version =
            std::max(hs->header.version, independentGroundwaterRestart(ctx) ? 19u : 15u);
    }
    if (bytes ? !encode(*hs, *bytes) : !write_file(*hs, path)) {
        delete hs;
        return nullptr;
    }

    return hs;
}

// ============================================================================
// HotStartManager::open()
// ============================================================================

HotStartFile* HotStartManager::open(const std::string& path) {
    tl_last_io_error.clear();

    auto* hs = new HotStartFile();
    if (!read_file(*hs, path)) {
        delete hs;
        return nullptr;
    }
    return hs;
}

bool HotStartManager::may_write_hotstart(const std::string& path) noexcept {
    try {
        std::error_code ec;
        const auto target = openswmm::io::utf8_path(path);
        if (!std::filesystem::exists(target, ec))
            return true;
        if (std::filesystem::is_regular_file(target, ec)) {
            if (std::filesystem::file_size(target, ec) == 0 && !ec)
                return true;
            std::ifstream file(target, std::ios::binary);
            char stamp[15] = {};
            file.read(stamp, sizeof(stamp));
            const auto n = file.gcount();
            if (n >= 15 && std::memcmp(stamp, "OPENSWMM_HS_V1", 14) == 0)
                return true;
            if (n >= 14 && std::memcmp(stamp, "SWMM5-HOTSTART", 14) == 0)
                return true;
        }
        tl_last_io_error = "'" + path +
                           "' exists and is not a hot start file; it was left unchanged. Restart "
                           "states go into a GeoPackage or HDF5 file through [RESTART] RECORD_FILE "
                           "and RECORD_FORMAT.";
    } catch (...) {
        tl_last_io_error = "cannot test hot start destination '" + path + "'";
    }
    return false;
}

bool HotStartManager::is_native_file(const std::string& path) noexcept {
    std::ifstream file(openswmm::io::utf8_path(path), std::ios::binary);
    char magic[16] = {};
    file.read(magic, sizeof(magic));
    return file.gcount() == static_cast<std::streamsize>(sizeof(magic)) &&
           std::memcmp(magic, "OPENSWMM_HS_V1", 15) == 0;
}

// ============================================================================
// HotStartManager::apply()
// ============================================================================

int HotStartManager::apply(HotStartFile& hs, SimulationContext& ctx,
                           std::function<void(const std::string&)> warn_cb) {
    hs.warnings.clear();
    if (!ctx.reactions.lid_controls.empty() && hs.engine_checkpoint.empty()) {
        tl_last_io_error = "LID reaction inventories require a full native engine checkpoint";
        hs.warnings.push_back(tl_last_io_error);
        return -1;
    }
    if (!hs.engine_checkpoint.empty()) {
        tl_last_io_error =
            "Native V15 engine checkpoint must be restored through SWMMEngine start; partial hotstart apply is refused";
        hs.warnings.push_back(tl_last_io_error);
        if (warn_cb)
            warn_cb(tl_last_io_error);
        return -1;
    }
    if (coupledThermalRestartUnsupported(ctx)) {
        tl_last_io_error =
            "Coupled mesh/ground heat hotstart requires its thermal energy restart extension";
        hs.warnings.push_back(tl_last_io_error);
        if (warn_cb)
            warn_cb(tl_last_io_error);
        return -1;
    }
    if (!hs.fv_dry_state.empty() || ctx.state_accessors.set_fv_dry_state) {
        const auto error = ctx.state_accessors.set_fv_dry_state
                               ? ctx.state_accessors.set_fv_dry_state(hs.fv_dry_state, false)
                               : "FV dry inventory accessor is unavailable.";
        if (!error.empty()) {
            tl_last_io_error = error;
            hs.warnings.push_back(error);
            if (warn_cb)
                warn_cb(error);
            return -1;
        }
    }
    if (!hs.snow_state.empty()) {
        const std::string error = ctx.state_accessors.set_snow_state
                                      ? ctx.state_accessors.set_snow_state(hs.snow_state, false)
                                      : "Snow state accessor is unavailable.";
        if (!error.empty()) {
            tl_last_io_error = error;
            hs.warnings.push_back(error);
            if (warn_cb)
                warn_cb(error);
            return -1;
        }
    }
    if (!hs.surface_state.empty()) {
        const std::string error =
            ctx.state_accessors.set_surface_state
                ? ctx.state_accessors.set_surface_state(hs.surface_state, false)
                : "Subcatchment surface state accessor is unavailable.";
        if (!error.empty()) {
            tl_last_io_error = error;
            hs.warnings.push_back(error);
            if (warn_cb)
                warn_cb(error);
            return -1;
        }
    }
#ifdef OPENSWMM_HAS_2D
    if (ctx.twod_io.surface_router) {
        const auto error = ctx.twod_io.surface_router->subsurface().restoreTransportRestart(
            hs.gw_transport_state, false);
        if (!error.empty()) {
            tl_last_io_error = error;
            hs.warnings.push_back(error);
            if (warn_cb)
                warn_cb(error);
            return -1;
        }
    } else if (!hs.gw_transport_state.empty()) {
        tl_last_io_error = "Groundwater transport hotstart requires its spatial model.";
        return -1;
    }
#endif
    if (meshLidRestartUnsupported(ctx)) {
        tl_last_io_error = "Mesh LID hotstart requires the R5 joint owner restart extension";
        hs.warnings.push_back(tl_last_io_error);
        if (warn_cb)
            warn_cb(tl_last_io_error);
        return 1;
    }
    int missing = 0;

    auto emit_warning = [&](const std::string& msg) {
        hs.warnings.push_back(msg);
        if (warn_cb)
            warn_cb(msg);
        ++missing;
    };

    if (!validAquiferInterface(hs, ctx)) {
        tl_last_io_error = "Incompatible V12 surface/aquifer interface dimensions";
        emit_warning(tl_last_io_error);
        return missing;
    }

    // Apply node records
    for (const auto& rec : hs.nodes) {
        const int idx = ctx.node_names.find(rec.id);
        if (idx < 0) {
            emit_warning("Hot start: node '" + rec.id + "' not found in current model");
            continue;
        }
        const auto i = static_cast<std::size_t>(idx);
        if (lidnode::active(ctx, idx) || !rec.lid_cells.empty()) {
            const int r = ctx.node_subtypes.storage_row(idx);
            bool compatible =
                r >= 0 &&
                ctx.node_subtypes.storages.lid_state[r].cells.size() == rec.lid_cells.size() &&
                !rec.lid_cells.empty();
            if (compatible) {
                const auto& cells = ctx.node_subtypes.storages.lid_state[r].cells;
                for (std::size_t k = 0; k < cells.size(); ++k) {
                    const auto& a = cells[k];
                    const auto& b = rec.lid_cells[k];
                    compatible &= a.layer == b.layer && a.bottom == b.bottom && a.top == b.top &&
                                  a.porosity == b.porosity && a.geometric_volume == b.volume &&
                                  (ctx.node_subtypes.storages.lid_state[r].richards ||
                                   b.theta >= a.wilting_point);
                }
            }
            compatible &= rec.lid_quality_mass.empty() ||
                          rec.lid_quality_mass.size() == rec.lid_cells.size() * ctx.n_pollutants();
            if (compatible) {
                const auto& state = ctx.node_subtypes.storages.lid_state[r];
                compatible &= state.richards ? rec.lid_richards.size() == state.cells.size() * 8
                                             : rec.lid_richards.empty();
                if (compatible && state.richards) {
                    const auto stack =
                        lidnode::layers(ctx, ctx.node_subtypes.storages.lid[r].control);
                    for (std::size_t k = 0; k < state.cells.size(); ++k) {
                        const auto& cell = state.cells[k];
                        const auto& p = stack[cell.layer - 1].retention;
                        const auto* v = rec.lid_richards.data() + k * 8;
                        compatible &= v[1] == p.theta_r && v[2] == p.alpha && v[3] == p.n &&
                                      v[4] == p.l && v[5] == p.specific_storage &&
                                      v[6] == cell.conductivity && v[7] == cell.wilting_point;
                        if (k)
                            compatible &= v[0] > p.theta_r * cell.geometric_volume;
                    }
                }
            }
            if (compatible && hs.header.version >= 10u) {
                const auto& state = ctx.node_subtypes.storages.lid_state[r];
                const auto& ga = state.surface_infil;
                compatible &= state.infiltration_cell < 0
                                  ? rec.lid_infiltration.empty()
                                  : rec.lid_infiltration.size() == 11 &&
                                        rec.lid_infiltration[0] == ga.S &&
                                        rec.lid_infiltration[1] == ga.Ks &&
                                        rec.lid_infiltration[2] == ga.IMDmax &&
                                        rec.lid_infiltration[6] == ga.Fumax &&
                                        rec.lid_infiltration[7] == ga.Lu;
            }
            if (!compatible) {
                emit_warning("Hot start: LID profile missing or incompatible for node '" + rec.id +
                             "'; node state not applied");
                continue;
            }
            auto& state = ctx.node_subtypes.storages.lid_state[r];
            state.held_volume = 0.0;
            state.treated_volume = rec.lid_treated_volume;
            state.quality_mass = rec.lid_quality_mass;
            std::fill(state.port_delta.begin(), state.port_delta.end(), 0.0);
            for (std::size_t k = 0; k < state.cells.size(); ++k) {
                state.cells[k].theta = rec.lid_cells[k].theta;
                state.held_volume += state.cells[k].theta * state.cells[k].geometric_volume;
            }
            if (state.richards) {
                for (std::size_t k = 0; k < state.cells.size(); ++k)
                    state.richards_water[k] = rec.lid_richards[k * 8];
                lidnode::refreshRichardsState(ctx, r);
            }
            ctx.nodes.full_volume[i] = 0.0;
            ctx.nodes.full_volume[i] = node::getVolume(
                ctx.nodes, idx, ctx.nodes.full_depth[i], &ctx.tables,
                ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)), &ctx.node_subtypes);
            ctx.nodes.rpt_full_volume[i] = ctx.nodes.full_volume[i];
            if (!rec.lid_infiltration.empty()) {
                const auto& v = rec.lid_infiltration;
                auto& ga = state.surface_infil;
                ga.IMD = v[3];
                ga.F = v[4];
                ga.Fu = v[5];
                ga.T = v[8];
                state.infiltration_head = v[9];
                ga.saturated = v[10] != 0;
            } else if (hs.header.version < 10u && state.infiltration_cell >= 0) {
                ctx.nodes.depth[i] = rec.depth;
                lidnode::initializeInfiltration(ctx, idx);
                emit_warning(
                    "Hot start: pre-V10 LID infiltration history reconstructed from moisture for node '" +
                    rec.id + "'; exact continuation unavailable");
            }
        }
        ctx.nodes.depth[i] = rec.depth;
        ctx.nodes.head[i] = rec.head;
        ctx.nodes.volume[i] = rec.volume;
        // A depth edited through set_node_state() leaves head and volume NaN: derive them from
        // this model's geometry, as initialization does, so the restart is consistent.
        if (!std::isfinite(rec.head))
            ctx.nodes.head[i] = ctx.nodes.invert_elev[i] + rec.depth;
        if (!std::isfinite(rec.volume))
            ctx.nodes.volume[i] = node::getVolume(
                ctx.nodes, idx, rec.depth, &ctx.tables,
                ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)), &ctx.node_subtypes);
        // The record carries no SEMI_IMPLICIT held surcharge water (NodeData::held_volume).
        ctx.nodes.held_volume[i] = 0.0;
        // A2a: restore water age. Sizing happens once (guarded resize);
        // both engines then seed FROM the loaded state instead of
        // INITIAL_STATE (hotstart_loaded; legacy_seeded suppresses the
        // mirror's first-step fill).
        if (rec.age >= 0.0 && ctx.options.water_age) {
            auto& ws = ctx.water_age_state;
            if (ws.node_age.size() != static_cast<std::size_t>(ctx.n_nodes()))
                ws.resize(ctx.n_nodes(), ctx.n_links(), ctx.n_subcatches());
            ws.node_age[i] = rec.age;
            ws.hotstart_loaded = true;
            ws.legacy_seeded = true;
        }
    }

    // Apply link records
    for (const auto& rec : hs.links) {
        const int idx = ctx.link_names.find(rec.id);
        if (idx < 0) {
            emit_warning("Hot start: link '" + rec.id + "' not found in current model");
            continue;
        }
        const auto i = static_cast<std::size_t>(idx);
        ctx.links.flow[i] = rec.flow;
        ctx.links.depth[i] = rec.depth;
        ctx.links.volume[i] = rec.volume;
        // set_link_state() leaves the volume NaN: a conduit stores initialization's volume,
        // which under the dynamic wave is the mean of the end areas the first step reads from
        // the restored node heads (dynwave::openingVolume, issues #256, #258) and otherwise
        // area(depth) x routing length x barrels; other links store none.
        if (!std::isfinite(rec.volume)) {
            ctx.links.volume[i] = 0.0;
            const int cr =
                ctx.links.type[i] == LinkType::CONDUIT ? ctx.link_subtypes.conduit_row(idx) : -1;
            if (cr >= 0 && ctx.options.routing_model == RoutingModel::DYNWAVE) {
                ctx.links.volume[i] = dynwave::openingVolume(ctx, idx);
            } else if (cr >= 0) {
                const auto& conduits = ctx.link_subtypes.conduits;
                const auto ucr = static_cast<std::size_t>(cr);
                const XSectParams xs =
                    link::buildXSectParams(ctx.links, i, &ctx.transect_tables, &ctx.cheb_sections);
                ctx.links.volume[i] = xsect::getAofY(xs, rec.depth) * conduits.true_length[ucr] *
                                      conduits.barrels[ucr];
            }
        }
        if (rec.age >= 0.0 && ctx.options.water_age) {
            auto& ws = ctx.water_age_state;
            if (ws.link_age.size() != static_cast<std::size_t>(ctx.n_links()))
                ws.resize(ctx.n_nodes(), ctx.n_links(), ctx.n_subcatches());
            ws.link_age[i] = rec.age;
            ws.hotstart_loaded = true;
            ws.legacy_seeded = true;
        }
    }

    // Apply subcatchment records — and any V2 solver-internal state via
    // ctx.state_accessors when the file is V2 and accessors are wired.
    const bool apply_v2 = (hs.header.version >= 2u) && ctx.state_accessors.can_write();

    for (const auto& rec : hs.subcatches) {
        const int idx = ctx.subcatch_names.find(rec.id);
        if (idx < 0) {
            emit_warning("Hot start: subcatchment '" + rec.id + "' not found in current model");
            continue;
        }
        const auto i = static_cast<std::size_t>(idx);
        ctx.subcatches.runoff[i] = rec.runoff;
        ctx.subcatches.gw_flow[i] = rec.gwater;

        if (apply_v2) {
            if (ctx.state_accessors.set_infil_state && rec.infil_model >= 0) {
                ctx.state_accessors.set_infil_state(idx, rec.infil_model, rec.infil);
            }
            if (ctx.state_accessors.set_gw_state && rec.gw_theta >= 0.0) {
                ctx.state_accessors.set_gw_state(idx, rec.gw_theta, rec.gw_lower_depth);
            }
        }
    }

    // V4 (U2, D-IQ5): species concentrations, by name.
    if (hs.header.version >= 4u)
        restoreSpeciesBlock(hs, ctx, [&](const std::string& m) {
            hs.warnings.push_back(m);
            if (warn_cb)
                warn_cb(m);
        });

    // V5 (G1): the two-zone groundwater state, by cell index.
    if (hs.header.version >= 5u)
        restoreAquiferBlock(hs, ctx, [&](const std::string& m) {
            hs.warnings.push_back(m);
            if (warn_cb)
                warn_cb(m);
        });
    // V6 (T7.5): and what is dissolved in it, by species name. After the
    // water, because it reads `gw_n_cells` the V5 block validated.
    if (hs.header.version >= 6u)
        restoreAquiferSpeciesBlock(hs, ctx, [&](const std::string& m) {
            hs.warnings.push_back(m);
            if (warn_cb)
                warn_cb(m);
        });

    if (!hs.snow_state.empty()) {
        const auto error = ctx.state_accessors.set_snow_state(hs.snow_state, true);
        if (!error.empty()) {
            tl_last_io_error = error;
            return -1;
        }
    } else if (ctx.state_accessors.set_snow_state &&
               (std::any_of(ctx.subcatches.snowpack.begin(), ctx.subcatches.snowpack.end(),
                            [](int p) { return p >= 0; }) ||
                (ctx.state_accessors.get_snow_state &&
                 !ctx.state_accessors.get_snow_state().empty()))) {
        const auto error = ctx.state_accessors.set_snow_state({}, true);
        if (!error.empty()) {
            tl_last_io_error = error;
            return -1;
        }
        emit_warning(
            "Hot start lacks snow state: assigned native and mesh snowpacks start bare; future snow forcing is retained.");
    }
    if (!hs.surface_state.empty()) {
        const auto error = ctx.state_accessors.set_surface_state(hs.surface_state, true);
        if (!error.empty()) {
            tl_last_io_error = error;
            return -1;
        }
    } else if (ctx.state_accessors.set_surface_state && ctx.n_subcatches() > 0) {
        // A file from before V16 is still usable, so this is a warning, not
        // a missing object (emit_warning counts those, and USE HOTSTART
        // refuses a file with any).
        const std::string msg =
            "Hot start lacks subcatchment surface state (version " +
            std::to_string(hs.header.version) +
            " file): ponded water and buildup start from the model's initial conditions.";
        hs.warnings.push_back(msg);
        if (warn_cb)
            warn_cb(msg);
    }
#ifdef OPENSWMM_HAS_2D
    if (ctx.twod_io.surface_router && !hs.gw_transport_state.empty()) {
        const auto error = ctx.twod_io.surface_router->subsurface().restoreTransportRestart(
            hs.gw_transport_state, true);
        if (!error.empty()) {
            tl_last_io_error = error;
            return -1;
        }
    }
#endif
    if (ctx.state_accessors.set_fv_dry_state) {
        const auto error = ctx.state_accessors.set_fv_dry_state(hs.fv_dry_state, true);
        if (!error.empty()) {
            tl_last_io_error = error;
            return -1;
        }
    }
    return missing;
}

// ============================================================================
// HotStartManager::apply() — V2 overload with infil + GW state (Gap #54)
// ============================================================================

int HotStartManager::apply(HotStartFile& hs, SimulationContext& ctx,
                           runoff::RunoffSolver* runoff_solver, groundwater::GWSolver* gw_solver,
                           std::function<void(const std::string&)> warn_cb) {
    // Apply hydraulic state (nodes, links) via the existing V1 overload
    int missing = apply(hs, ctx, warn_cb);
    if (missing < 0)
        return missing;
    if (meshLidRestartUnsupported(ctx))
        return missing;
    if (!validAquiferInterface(hs, ctx))
        return missing;

    // Apply V2 infiltration + GW state if the file has it
    if (hs.header.version < 2u)
        return missing;

    for (const auto& rec : hs.subcatches) {
        const int idx = ctx.subcatch_names.find(rec.id);
        if (idx < 0)
            continue; // already counted as missing in V1 path

        // Infiltration model state
        if (runoff_solver && rec.infil_model >= 0) {
            runoff_solver->infil_set_state(idx, rec.infil_model, rec.infil);
        }

        // GW zone state
        if (gw_solver && rec.gw_theta >= 0.0) {
            auto& gwa = gw_solver->state();
            const auto ui = static_cast<std::size_t>(idx);
            if (ui < gwa.theta.size())
                gwa.theta[ui] = rec.gw_theta;
            if (ui < gwa.lower_depth.size())
                gwa.lower_depth[ui] = rec.gw_lower_depth;
        }
    }

    return missing;
}

// ============================================================================
// HotStartManager::apply_legacy_routing()
// ============================================================================
//
// Reads a legacy EPA SWMM5 `.hsf` file (the format written by the reference
// engine for SAVE/USE HOTSTART) and applies its node/link routing state BY
// OBJECT INDEX. Mirrors legacy hotstart.c initializeFromHotstartFile() +
// readRouting(); see also hotstart_is_valid() for the stamp/version logic.

/// Marks the reaction species trailer after a legacy-layout body.
static constexpr char kSpeciesTrailerTag[15] = {'O', 'P', 'E', 'N', 'S', 'W', 'M', 'M',
                                                '-', 'H', 'S', 'M', 'S', 'X', '1'};

std::size_t HotStartManager::legacy_runoff_size(const SimulationContext& ctx, int n_land) {
    const auto& sub = ctx.subcatches;
    const auto np = static_cast<std::size_t>(std::max(ctx.n_pollutants(), 0));
    std::size_t n = 0;
    for (int i = 0; i < ctx.n_subcatches(); ++i) {
        const auto ui = static_cast<std::size_t>(i);
        n += 4 + 6;
        if (ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0)
            n += 4;
        if (ui < sub.snowpack.size() && sub.snowpack[ui] >= 0)
            n += 15;
        if (np > 0)
            n += 2 * np + static_cast<std::size_t>(std::max(n_land, 0)) * (np + 1);
    }
    return n;
}

HotStartFile* HotStartManager::read_legacy(const std::string& path, const SimulationContext& ctx) {
    tl_last_io_error.clear();
    std::ifstream file(openswmm::io::utf8_path(path), std::ios::binary);
    if (!file) {
        tl_last_io_error = "Cannot open hotstart file '" + path + "'";
        return nullptr;
    }
    // Same stamp rules as apply_legacy_routing().
    char stamp[16] = {};
    file.read(stamp, 15);
    if (!file) {
        tl_last_io_error = "Hotstart file '" + path + "' too small for header";
        return nullptr;
    }
    int version = 0;
    if (std::memcmp(stamp, "SWMM5-HOTSTART4", 15) == 0)
        version = 4;
    else if (std::memcmp(stamp, "SWMM5-HOTSTART3", 15) == 0)
        version = 3;
    else if (std::memcmp(stamp, "SWMM5-HOTSTART2", 15) == 0)
        version = 2;
    else {
        file.clear();
        file.seekg(0, std::ios::beg);
        char s14[15] = {};
        file.read(s14, 14);
        if (!file || std::memcmp(s14, "SWMM5-HOTSTART", 14) != 0) {
            tl_last_io_error = "'" + path + "' is not a legacy EPA SWMM5 hotstart file";
            return nullptr;
        }
        version = 1;
    }
    const auto truncated = [&](const char* what) -> HotStartFile* {
        tl_last_io_error = std::string("Hotstart ") + what + " truncated in '" + path + "'";
        return nullptr;
    };
    int32_t nSub = ctx.n_subcatches(), nLand = 0, nNodes = 0, nLinks = 0, nPollut = 0,
            flowUnits = 0;
    if ((version >= 2 && !read_pod(file, nSub)) || (version >= 3 && !read_pod(file, nLand)) ||
        !read_pod(file, nNodes) || !read_pod(file, nLinks) || !read_pod(file, nPollut) ||
        !read_pod(file, flowUnits))
        return truncated("header");
    if (nSub != ctx.n_subcatches() || nNodes != ctx.n_nodes() || nLinks != ctx.n_links() ||
        nPollut != ctx.n_pollutants() || nLand < 0) {
        tl_last_io_error =
            "The hotstart file was written for another model: it holds " + std::to_string(nSub) +
            " subcatchments, " + std::to_string(nNodes) + " nodes, " + std::to_string(nLinks) +
            " links and " + std::to_string(nPollut) + " pollutants; the model has " +
            std::to_string(ctx.n_subcatches()) + ", " + std::to_string(ctx.n_nodes()) + ", " +
            std::to_string(ctx.n_links()) + " and " + std::to_string(ctx.n_pollutants()) + ".";
        return nullptr;
    }
    if (flowUnits != static_cast<int32_t>(ctx.options.flow_units)) {
        tl_last_io_error = "The hotstart file was written in " + flowUnitsWord(flowUnits) +
                           " flow units; the model uses " +
                           flowUnitsWord(static_cast<int32_t>(ctx.options.flow_units)) + ".";
        return nullptr;
    }
    const double nan = std::numeric_limits<double>::quiet_NaN();
    auto hs = std::make_unique<HotStartFile>();
    hs->legacy_version = version;
    hs->header.version = 0;

    // Subcatchments (saveRunoff record layout; see the skip in apply_legacy_routing()).
    const auto& sub = ctx.subcatches;
    hs->subcatches.resize(static_cast<std::size_t>(nSub));
    for (int i = 0; i < nSub; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        auto& rec = hs->subcatches[ui];
        rec.id = ctx.subcatch_names.name_of(i);
        rec.runoff = nan;
        rec.gwater = nan;
        const bool gw = ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0;
        if (version >= 3) {
            std::size_t nd = 4 + 6;
            if (gw)
                nd += 4;
            if (ui < sub.snowpack.size() && sub.snowpack[ui] >= 0)
                nd += 15;
            if (nPollut > 0)
                nd += 2 * static_cast<std::size_t>(nPollut) +
                      static_cast<std::size_t>(nLand) * (static_cast<std::size_t>(nPollut) + 1);
            std::vector<double> values(nd);
            file.read(reinterpret_cast<char*>(values.data()),
                      static_cast<std::streamsize>(nd * sizeof(double)));
            if (!file)
                return truncated("runoff section");
            rec.runoff = values[3];
            // gwater_getState order: theta, water-table elevation, flow, max infil volume. The
            // lower-zone depth needs the aquifer bottom, so it is left unset (NaN).
            if (gw) {
                rec.gw_theta = values[10];
                rec.gw_lower_depth = nan;
                rec.gwater = values[12];
            }
        } else if (version == 2) {
            float theta = 0.0f, table = 0.0f;
            if (!read_pod(file, theta) || !read_pod(file, table))
                return truncated("groundwater block");
            if (gw)
                rec.gw_theta = static_cast<double>(theta);
        }
    }

    // Pollutant concentrations become the species block, by pollutant name.
    for (int j = 0; j < nPollut; ++j)
        hs->species.push_back(ctx.pollutant_names.name_of(j));
    const auto np = static_cast<std::size_t>(nPollut);
    hs->node_species.assign(static_cast<std::size_t>(nNodes) * np, 0.0);
    hs->link_species.assign(static_cast<std::size_t>(nLinks) * np, 0.0);

    hs->nodes.resize(static_cast<std::size_t>(nNodes));
    for (int i = 0; i < nNodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        auto& rec = hs->nodes[ui];
        rec.id = ctx.node_names.name_of(i);
        float depth = 0.0f, lat = 0.0f;
        if (!read_pod(file, depth) || !read_pod(file, lat))
            return truncated("node records");
        rec.depth = static_cast<double>(depth);
        rec.head = nan;
        rec.volume = nan;
        if (version >= 4 && ctx.nodes.type[ui] == NodeType::STORAGE) {
            float hrt = 0.0f;
            if (!read_pod(file, hrt))
                return truncated("node records");
        }
        for (std::size_t j = 0; j < np; ++j) {
            float q = 0.0f;
            if (!read_pod(file, q))
                return truncated("node records");
            hs->node_species[ui * np + j] = static_cast<double>(q);
        }
        if (version <= 2)
            for (std::size_t j = 0; j < np; ++j) {
                float q = 0.0f;
                if (!read_pod(file, q))
                    return truncated("node records");
            }
    }

    hs->links.resize(static_cast<std::size_t>(nLinks));
    for (int i = 0; i < nLinks; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        auto& rec = hs->links[ui];
        rec.id = ctx.link_names.name_of(i);
        float flow = 0.0f, depth = 0.0f, setting = 0.0f;
        if (!read_pod(file, flow) || !read_pod(file, depth) || !read_pod(file, setting))
            return truncated("link records");
        rec.flow = static_cast<double>(flow);
        rec.depth = static_cast<double>(depth);
        rec.volume = nan;
        for (std::size_t j = 0; j < np; ++j) {
            float q = 0.0f;
            if (!read_pod(file, q))
                return truncated("link records");
            hs->link_species[ui * np + j] = static_cast<double>(q);
        }
    }
    return hs.release();
}

int HotStartManager::apply_legacy_routing(const std::string& path, SimulationContext& ctx,
                                          std::function<void(const std::string&)> warn_cb,
                                          std::vector<double>* runoff,
                                          LegacySpeciesTrailer* species) {
    tl_last_io_error.clear();
    if (!ctx.reactions.lid_controls.empty()) {
        tl_last_io_error = "LID reaction inventories require a full native engine checkpoint";
        return 1;
    }
    if (layeredGroundwaterRestart(ctx)) {
        tl_last_io_error =
            "Legacy hotstart cannot restore groundwater boundary/layer transport state; use NATIVE.";
        return 1;
    }
    if (coupledThermalRestartUnsupported(ctx)) {
        tl_last_io_error = "Legacy hotstart has no coupled mesh/ground thermal energy";
        return -1;
    }
    if (meshLidRestartUnsupported(ctx)) {
        tl_last_io_error = "Mesh LID hotstart requires the R5 joint owner restart extension";
        return 1;
    }
    std::ifstream file(openswmm::io::utf8_path(path), std::ios::binary);
    if (!file) {
        tl_last_io_error = "Cannot open hotstart file '" + path + "'";
        return 1;
    }

    // Legacy reports every header problem below as ERROR 333 (hotstart.c
    // hotstart_is_valid, initializeFromHotstartFile): a stamp it does not
    // recognize, a header cut short (its counts stay -1, which no model has),
    // or object counts or flow units other than the model's. They return 3,
    // which SWMMEngine reports as that error with the reason after it.
    const auto incompatible = [](std::string why) {
        tl_last_io_error = std::move(why);
        return 3;
    };
    // A section that ends before its records do returns 4, which SWMMEngine
    // reports as ERROR 335, legacy's error for reading a hot start file
    // (hotstart.c readDouble at end of file in the runoff section). Legacy's
    // readFloat does not test for the end of the file, so it runs on from a
    // routing section cut short; the engine refuses that file too, with a reason.
    const auto truncated = [&path](const char* what) {
        tl_last_io_error = std::string("hotstart ") + what + " truncated in '" + path + "'";
        return 4;
    };

    // --- detect version from the file stamp (hotstart_is_valid) ---
    // Versions 2-4 use a 15-char stamp "SWMM5-HOTSTART<n>"; version 1 uses the
    // 14-char "SWMM5-HOTSTART".
    char stamp[16] = {};
    file.read(stamp, 15);
    if (!file)
        return incompatible("'" + path + "' is too small for a hotstart header");
    int version = 0;
    if (std::memcmp(stamp, "SWMM5-HOTSTART4", 15) == 0)
        version = 4;
    else if (std::memcmp(stamp, "SWMM5-HOTSTART3", 15) == 0)
        version = 3;
    else if (std::memcmp(stamp, "SWMM5-HOTSTART2", 15) == 0)
        version = 2;
    else {
        file.clear();
        file.seekg(0, std::ios::beg);
        char s14[15] = {};
        file.read(s14, 14);
        if (file && std::memcmp(s14, "SWMM5-HOTSTART", 14) == 0)
            version = 1;
        else
            return incompatible("'" + path + "' is not a legacy EPA SWMM5 hotstart file");
    }

    // --- header object counts (legacy initializeFromHotstartFile) ---
    int32_t nSub = 0, nLand = 0, nNodes = 0, nLinks = 0, nPollut = 0, flowUnits = 0;
    if ((version >= 2 && !read_pod(file, nSub)) || (version >= 3 && !read_pod(file, nLand)) ||
        !read_pod(file, nNodes) || !read_pod(file, nLinks) || !read_pod(file, nPollut) ||
        !read_pod(file, flowUnits))
        return incompatible("hotstart header truncated in '" + path + "'");
    if (version < 2)
        nSub = ctx.n_subcatches();

    if (nNodes != ctx.n_nodes() || nLinks != ctx.n_links())
        return incompatible("node/link count mismatch, file " + std::to_string(nNodes) + "/" +
                            std::to_string(nLinks) + " vs model " + std::to_string(ctx.n_nodes()) +
                            "/" + std::to_string(ctx.n_links()));

    if (nPollut != ctx.n_pollutants())
        return incompatible("pollutant count mismatch, file " + std::to_string(nPollut) +
                            " vs model " + std::to_string(ctx.n_pollutants()));

    if (flowUnits != static_cast<int32_t>(ctx.options.flow_units))
        return incompatible("flow units mismatch, file " + flowUnitsWord(flowUnits) + " vs model " +
                            flowUnitsWord(static_cast<int32_t>(ctx.options.flow_units)));

    // --- runoff (subcatchment) section ---
    // Legacy initializeFromHotstartFile() calls readRunoff() BEFORE readRouting()
    // for fileVersion >= 3, and readRouting() itself consumes an inline 2-float
    // groundwater block per subcatchment for fileVersion == 2. The refactored
    // engine applies only the routing (node/link) state, but it MUST advance the
    // stream past the runoff section to reach the routing records — otherwise
    // every model that has subcatchments (i.e. almost all real models) was
    // rejected outright with "Hot start file error" (#93), even though legacy
    // reads the same file fine.
    //
    // The runoff record layout is NOT self-describing: each subcatchment's
    // length depends on whether it has groundwater and/or a snowpack, exactly as
    // legacy saveRunoff() wrote it. We reconstruct that length from the CURRENT
    // model's structure (gw_aquifer[i] >= 0 mirrors legacy Subcatch[i].
    // groundwater != NULL; snowpack[i] >= 0 mirrors Subcatch[i].snowpack !=
    // NULL) — the same "model must match the file" assumption legacy
    // readRunoff() itself relies on, since the file records subcatchment state
    // positionally with no per-object type tags.
    if (nSub != ctx.n_subcatches())
        return incompatible("subcatchment count mismatch, file " + std::to_string(nSub) +
                            " vs model " + std::to_string(ctx.n_subcatches()));

    // Legacy initializeFromHotstartFile refuses a land-use count that differs
    // from the model's: the runoff section is positional per land use.
    if (runoff && version >= 3 && nLand != ctx.n_landuses())
        return incompatible("land use count mismatch, file " + std::to_string(nLand) +
                            " vs model " + std::to_string(ctx.n_landuses()));

    if (runoff) {
        runoff->clear();
        if (version >= 3 && nSub > 0) {
            runoff->resize(legacy_runoff_size(ctx, nLand));
            file.read(reinterpret_cast<char*>(runoff->data()),
                      static_cast<std::streamsize>(runoff->size() * sizeof(double)));
            if (!file)
                return truncated("runoff section");
        }
    }

    if (nSub > 0 && (!runoff || version < 3)) {
        // Routing state IS applied below; subcatchment runoff/infiltration/
        // groundwater/snowpack/buildup state in the file is skipped, not
        // applied — a continuation run is hydraulically hot-started but its
        // hydrology restarts cold. Surface that so it is not silently lossy.
        const std::string msg = "USE HOTSTART: subcatchment runoff/infiltration/groundwater/"
                                "snowpack state was skipped (routing state applied only)";
        if (warn_cb)
            warn_cb(msg);
    }

    if (!runoff && version >= 3 && nSub > 0) {
        // Skip the readRunoff() section. All fields legacy wrote here are
        // 8-byte doubles (saveRunoff). Per subcatchment: 3 sub-area ponded
        // depths + total runoff (4), infiltration state (6), +4 if it has
        // groundwater, +15 (3 surfaces x 5) if it has a snowpack, and — only
        // when pollutants exist — runoff + ponded quality (2*nPollut) plus
        // per-land-use buildup and last-swept (nLand*(nPollut+1)).
        const auto& sub = ctx.subcatches;
        std::streamoff skip_doubles = 0;
        for (int i = 0; i < nSub; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            std::streamoff nd = 4 + 6;
            if (ui < sub.gw_aquifer.size() && sub.gw_aquifer[ui] >= 0)
                nd += 4;
            if (ui < sub.snowpack.size() && sub.snowpack[ui] >= 0)
                nd += 15;
            if (nPollut > 0) {
                nd += 2 * static_cast<std::streamoff>(nPollut);
                nd +=
                    static_cast<std::streamoff>(nLand) * (static_cast<std::streamoff>(nPollut) + 1);
            }
            skip_doubles += nd;
        }
        file.seekg(skip_doubles * static_cast<std::streamoff>(sizeof(double)), std::ios::cur);
        if (!file)
            return truncated("runoff section");
    } else if (version == 2 && nSub > 0) {
        // fileVersion 2 has no separate runoff section; legacy readRouting()
        // instead reads 2 floats (GW moisture content, water-table elevation)
        // per subcatchment immediately before the node records.
        file.seekg(static_cast<std::streamoff>(nSub) * 2 *
                       static_cast<std::streamoff>(sizeof(float)),
                   std::ios::cur);
        if (!file)
            return truncated("v2 groundwater block");
    }

    auto& nodes = ctx.nodes;
    auto& links = ctx.links;

    // --- node states (legacy readRouting): depth, lateral inflow, [storage hrt],
    //     pollutant quality. All float, internal units. ---
    for (int i = 0; i < nNodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        float depth = 0.0f, lat = 0.0f;
        if (!read_pod(file, depth))
            return truncated("node records");
        if (!read_pod(file, lat))
            return truncated("node records");
        nodes.depth[ui] = static_cast<double>(depth);
        nodes.lat_flow[ui] = static_cast<double>(lat);
        if (version >= 4 && nodes.type[ui] == NodeType::STORAGE) {
            float hrt = 0.0f;
            if (!read_pod(file, hrt))
                return truncated("node records");
            if (ui < nodes.hrt.size())
                nodes.hrt[ui] = static_cast<double>(hrt);
        }
        for (int j = 0; j < nPollut; ++j) {
            float q = 0.0f;
            if (!read_pod(file, q))
                return truncated("node records");
            const auto qi = ui * static_cast<std::size_t>(nPollut) + j;
            nodes.conc[qi] = nodes.conc_old[qi] = static_cast<double>(q);
        }
        if (version <= 2)
            for (int j = 0; j < nPollut; ++j) {
                float q = 0.0f;
                if (!read_pod(file, q))
                    return truncated("node records");
            }
    }

    // --- link states (legacy readRouting): flow, depth, setting, quality. ---
    for (int i = 0; i < nLinks; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        float flow = 0.0f, depth = 0.0f, setting = 0.0f;
        if (!read_pod(file, flow))
            return truncated("link records");
        if (!read_pod(file, depth))
            return truncated("link records");
        if (!read_pod(file, setting))
            return truncated("link records");
        links.flow[ui] = static_cast<double>(flow);
        links.depth[ui] = static_cast<double>(depth);
        links.setting[ui] = static_cast<double>(setting);
        links.target_setting[ui] = static_cast<double>(setting);
        for (int j = 0; j < nPollut; ++j) {
            float q = 0.0f;
            if (!read_pod(file, q))
                return truncated("link records");
            const auto qi = ui * static_cast<std::size_t>(nPollut) + j;
            links.conc[qi] = links.conc_old[qi] = static_cast<double>(q);
        }
    }

    // --- reaction species trailer (v6 only; legacy stops reading above) ---
    if (species) {
        *species = LegacySpeciesTrailer{};
        char tag[15] = {};
        file.read(tag, 15);
        if (file && std::memcmp(tag, kSpeciesTrailerTag, 15) == 0) {
            int32_t ns = 0, nn = 0, nl = 0, surf = 0;
            bool ok = read_pod(file, ns) && ns >= 0 && ns < 100000;
            std::vector<std::string> names(ok ? static_cast<std::size_t>(ns) : 0u);
            for (auto& n : names)
                ok = ok && read_string(file, n);
            ok = ok && read_pod(file, nn) && read_pod(file, nl);
            ok = ok && nn == nNodes && nl == nLinks;
            const auto uns = static_cast<std::size_t>(std::max(ns, 0));
            std::vector<double> node(ok ? static_cast<std::size_t>(nn) * uns : 0u);
            std::vector<double> link(ok ? static_cast<std::size_t>(nl) * uns : 0u);
            if (ok) {
                file.read(reinterpret_cast<char*>(node.data()),
                          static_cast<std::streamsize>(node.size() * sizeof(double)));
                file.read(reinterpret_cast<char*>(link.data()),
                          static_cast<std::streamsize>(link.size() * sizeof(double)));
                ok = static_cast<bool>(file) && read_pod(file, surf);
            }
            if (ok && surf == 1) {
                int32_t nsc = 0, nlu = 0;
                ok = read_pod(file, nsc) && read_pod(file, nlu) && nsc >= 0 && nlu >= 0;
                if (ok) {
                    species->n_subcatch = nsc;
                    species->n_landuses = nlu;
                    const auto a = static_cast<std::size_t>(nsc) * uns;
                    species->washoff.resize(a);
                    species->ponded.resize(a);
                    species->buildup.resize(a * static_cast<std::size_t>(nlu));
                    for (auto* v : {&species->washoff, &species->ponded, &species->buildup})
                        file.read(reinterpret_cast<char*>(v->data()),
                                  static_cast<std::streamsize>(v->size() * sizeof(double)));
                    ok = static_cast<bool>(file);
                }
            }
            if (!ok) {
                tl_last_io_error = "Hotstart reaction species block is malformed in '" + path + "'";
                return 1;
            }
            species->species = names;

            // Network concentrations, by name, before init_modules() so every
            // engine seeds from them (ensureMsxState fills once, when unsized).
            auto& rx = ctx.reactions;
            const int nm = rx.configured ? rx.n_species() : 0;
            const auto unm = static_cast<std::size_t>(nm);
            std::vector<int> col(uns, -1);
            for (std::size_t s = 0; s < uns; ++s) {
                col[s] = nm > 0 ? rx.find_species(names[s]) : -1;
                if (col[s] < 0 && warn_cb)
                    warn_cb("USE HOTSTART: reaction species '" + names[s] +
                            "' is not in the current model; its state is skipped");
            }
            if (nm > 0) {
                transport::ensureMsxState(ctx);
                for (std::size_t s = 0; s < uns; ++s) {
                    if (col[s] < 0)
                        continue;
                    const auto m = static_cast<std::size_t>(col[s]);
                    for (std::size_t e = 0; e < static_cast<std::size_t>(nn); ++e)
                        if (e * unm + m < rx.msx_node_conc.size())
                            rx.msx_node_conc[e * unm + m] = node[e * uns + s];
                    for (std::size_t e = 0; e < static_cast<std::size_t>(nl); ++e)
                        if (e * unm + m < rx.msx_link_conc.size())
                            rx.msx_link_conc[e * unm + m] = link[e * uns + s];
                }
            }
        } else if (file && warn_cb) {
            warn_cb("USE HOTSTART: unrecognised data after the routing records was ignored");
        }
    }

    (void)nLand;
    (void)warn_cb;
    tl_last_io_error.clear();
    return 0;
}

bool HotStartManager::apply_species_surface(const LegacySpeciesTrailer& tr, SimulationContext& ctx,
                                            const std::function<void(const std::string&)>& warn) {
    auto& s = ctx.reactions.surface;
    if (tr.n_landuses < 0 || !s.active())
        return false;
    if (tr.n_subcatch != ctx.n_subcatches() || tr.n_landuses != s.n_landuses) {
        if (warn)
            warn("USE HOTSTART: reaction species surface state skipped "
                 "(subcatchment or land use count differs from the model)");
        return false;
    }
    const auto uns = tr.species.size();
    const int nlu = tr.n_landuses;
    for (std::size_t k = 0; k < uns; ++k) {
        const int m = ctx.reactions.find_species(tr.species[k]);
        if (m < 0 || m >= s.n_species)
            continue;
        for (int sc = 0; sc < tr.n_subcatch; ++sc) {
            const auto src = static_cast<std::size_t>(sc) * uns + k;
            const auto dst = s.sidx(sc, m);
            if (dst < s.washoff_conc.size())
                s.washoff_conc[dst] = tr.washoff[src];
            if (dst < s.washoff_conc_old.size())
                s.washoff_conc_old[dst] = tr.washoff[src];
            if (dst < s.ponded_qual.size())
                s.ponded_qual[dst] = tr.ponded[src];
            for (int lu = 0; lu < nlu; ++lu) {
                const auto b = (static_cast<std::size_t>(sc) * static_cast<std::size_t>(nlu) +
                                static_cast<std::size_t>(lu)) *
                                   uns +
                               k;
                const auto d = s.bu_idx(sc, lu, m);
                if (d < s.buildup.size())
                    s.buildup[d] = tr.buildup[b];
            }
        }
    }
    return true;
}

// ============================================================================
// HotStartManager::save_legacy_routing()
//
// Op-for-op transliteration of legacy hotstart.c saveHotstart()+saveRunoff()+
// saveRouting() for the "SWMM5-HOTSTART4" format (hotstart.c:327-353,
// 492-561, 358-399).
// ============================================================================

int HotStartManager::save_legacy_routing(const std::string& path, const SimulationContext& ctx,
                                         const std::vector<double>* runoff) {
    if (!ctx.reactions.lid_controls.empty()) {
        tl_last_io_error = "LID reaction inventories require a full native engine checkpoint";
        return 1;
    }
    if (layeredGroundwaterRestart(ctx)) {
        tl_last_io_error =
            "Legacy hotstart cannot preserve groundwater boundary/layer transport state; use NATIVE.";
        return 1;
    }
    if (coupledThermalRestartUnsupported(ctx)) {
        tl_last_io_error = "Legacy hotstart cannot preserve coupled mesh/ground thermal energy";
        return -1;
    }
    if (meshLidRestartUnsupported(ctx)) {
        tl_last_io_error = "Mesh LID hotstart requires the R5 joint owner restart extension";
        return 1;
    }
    if (ctx.options.water_age || ctx.options.heat_transport || ctx.lid_layer_state.active() ||
        ctx.runtime_coupling_used || ctx.snowpacks.runtime.active) {
        tl_last_io_error =
            "Legacy hotstart cannot preserve age, heat, LID layers, UEB snow or runtime coupling; use NATIVE.";
        return 1;
    }
#ifdef OPENSWMM_HAS_2D
    if (ctx.twod_io.surface_router && ctx.twod_io.surface_router->isActive()) {
        tl_last_io_error = "Legacy hotstart cannot preserve the active 2D surface; use NATIVE.";
        return 1;
    }
#endif
    std::ostringstream file(std::ios::binary);

    // --- header: 15-char stamp (no NUL) + object counts (int32) ---
    //     legacy hotstart.c:346-352.
    const char stamp[] = "SWMM5-HOTSTART4"; // 15 chars + implicit NUL
    file.write(stamp, 15);                  // NUL not written (strlen)

    const int32_t nSub = ctx.n_subcatches();
    const int32_t nLand = runoff ? ctx.n_landuses() : 0;
    const int32_t nNodes = ctx.n_nodes();
    const int32_t nLinks = ctx.n_links();
    const int32_t nPollut = ctx.n_pollutants();
    const int32_t flowUnits = static_cast<int32_t>(ctx.options.flow_units);
    if (!write_pod(file, nSub) || !write_pod(file, nLand) || !write_pod(file, nNodes) ||
        !write_pod(file, nLinks) || !write_pod(file, nPollut) || !write_pod(file, flowUnits)) {
        tl_last_io_error = "Hotstart header write failed for '" + path + "'";
        return 1;
    }

    // --- runoff state (legacy saveRunoff), all double, before the routing.
    if (runoff) {
        if (runoff->size() != legacy_runoff_size(ctx, nLand)) {
            tl_last_io_error = "Hotstart runoff section has the wrong size for '" + path + "'";
            return 1;
        }
        file.write(reinterpret_cast<const char*>(runoff->data()),
                   static_cast<std::streamsize>(runoff->size() * sizeof(double)));
    }

    const auto& nodes = ctx.nodes;
    const auto& links = ctx.links;

    // --- node routing state (legacy saveRouting hotstart.c:368-386):
    //     depth, latFlow [, storage hrt], per-pollutant quality — all float. ---
    for (int i = 0; i < nNodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        write_pod(file, static_cast<float>(nodes.depth[ui]));
        write_pod(file, static_cast<float>(nodes.lat_flow[ui]));
        // Legacy saveRouting preserves storage treatment residence time.
        if (nodes.type[ui] == NodeType::STORAGE)
            write_pod(file, ui < nodes.hrt.size() ? static_cast<float>(nodes.hrt[ui]) : 0.0f);
        for (int j = 0; j < nPollut; ++j) {
            const auto qi = ui * static_cast<std::size_t>(nPollut) + static_cast<std::size_t>(j);
            float q = (qi < nodes.conc.size()) ? static_cast<float>(nodes.conc[qi]) : 0.0f;
            write_pod(file, q);
        }
    }

    // --- link routing state (legacy saveRouting hotstart.c:387-397):
    //     flow, depth, setting, per-pollutant quality — all float. ---
    for (int i = 0; i < nLinks; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        write_pod(file, static_cast<float>(links.flow[ui]));
        write_pod(file, static_cast<float>(links.depth[ui]));
        write_pod(file, static_cast<float>(links.setting[ui]));
        for (int j = 0; j < nPollut; ++j) {
            const auto qi = ui * static_cast<std::size_t>(nPollut) + static_cast<std::size_t>(j);
            float q = (qi < links.conc.size()) ? static_cast<float>(links.conc[qi]) : 0.0f;
            write_pod(file, q);
        }
    }

    // --- reaction species trailer: legacy reads no further than the links,
    //     so this is invisible to it (hotstart.c initializeFromHotstartFile).
    const auto& rx = ctx.reactions;
    const int nm = rx.configured ? rx.n_species() : 0;
    const auto unm = static_cast<std::size_t>(nm);
    if (nm > 0 && rx.msx_node_conc.size() == static_cast<std::size_t>(nNodes) * unm &&
        rx.msx_link_conc.size() == static_cast<std::size_t>(nLinks) * unm) {
        file.write(kSpeciesTrailerTag, 15);
        write_pod(file, static_cast<int32_t>(nm));
        for (int m = 0; m < nm; ++m)
            write_string(file, rx.species_name[static_cast<std::size_t>(m)]);
        write_pod(file, nNodes);
        write_pod(file, nLinks);
        file.write(reinterpret_cast<const char*>(rx.msx_node_conc.data()),
                   static_cast<std::streamsize>(rx.msx_node_conc.size() * sizeof(double)));
        file.write(reinterpret_cast<const char*>(rx.msx_link_conc.data()),
                   static_cast<std::streamsize>(rx.msx_link_conc.size() * sizeof(double)));
        const auto& s = rx.surface;
        const bool surf = s.active() && s.n_species == nm && s.n_subcatch == nSub;
        write_pod(file, static_cast<int32_t>(surf ? 1 : 0));
        if (surf) {
            write_pod(file, static_cast<int32_t>(s.n_subcatch));
            write_pod(file, static_cast<int32_t>(s.n_landuses));
            for (const auto* v : {&s.washoff_conc, &s.ponded_qual, &s.buildup})
                file.write(reinterpret_cast<const char*>(v->data()),
                           static_cast<std::streamsize>(v->size() * sizeof(double)));
        }
    }

    if (!file) {
        tl_last_io_error = "Hotstart body write failed for '" + path + "'";
        return 1;
    }
    const auto bytes = file.str();
    io::AtomicOutputFile output(io::utf8_path(path), true);
    if (!output.stream() ||
        std::fwrite(bytes.data(), 1, bytes.size(), output.stream()) != bytes.size() ||
        !output.commit()) {
        tl_last_io_error =
            output.error().empty() ? "Hotstart write failed for '" + path + "'" : output.error();
        return 1;
    }
    tl_last_io_error.clear();
    return 0;
}

// ============================================================================
// HotStartManager::flush()
// ============================================================================

bool HotStartManager::flush(HotStartFile& hs) {
    if (!hs.dirty)
        return true;
    if (hs.path.empty()) {
        tl_last_io_error = "HotStartFile has no path; cannot flush";
        return false;
    }
    if (!write_file(hs, hs.path))
        return false;
    hs.dirty = false;
    return true;
}

} /* namespace openswmm */
