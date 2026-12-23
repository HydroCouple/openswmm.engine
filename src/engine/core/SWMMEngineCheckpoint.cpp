// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      SWMMEngineCheckpoint.cpp
 * @brief     Engine checkpoint creation, serialization, and restoration.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Constants.hpp"
#include "SWMMEngine.hpp"
#include "HotStartManager.hpp"
#include "../hydrology/surface/NativeSnow.hpp"
#include "../hydrology/surface/SnowCheckpoint.hpp"
#include "CompletedSourceArchive.hpp"
#include "ReactionCheckpoint.hpp"
#include "QualityCheckpoint.hpp"
#include "CheckpointInspection.hpp"
#include "SplitExecution.hpp"
#include "../quality/PeerPassiveStorageExchange.hpp"
#include "DateTime.hpp"
#include "../hydrology/Gage.hpp"
#include "FileIO.hpp"
#include "../io/CheckpointFile.hpp"
#include "../io/CheckpointDirectory.hpp"
#include <openswmm/engine/openswmm_checkpoint.h>
#include "../plugins/DefaultOutputPlugin.hpp"
#include "../plugins/DefaultStateIOPlugin.hpp"
#include "../plugins/DefaultReportPlugin.hpp"
#include "../data/HeatData.hpp"
#include "../data/BedZoneData.hpp"
#ifdef OPENSWMM_HAS_2D
#include "../2d/subsurface/CommonSourceStage.hpp"
#include "../2d/subsurface/EngineSourceResultHistory.hpp"
#include "../2d/subsurface/EngineSourceResultStream.hpp"
#include "../2d/solver/ExplicitInertialSolver.hpp"
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
#include "../2d/output/Default2DOutputPlugin.hpp"
#include "../io/Hdf5Mutex.hpp"
#endif
#endif
#include "../transport/components/LidLayerCommon.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace openswmm {
namespace {
using Archive = detail::CompletedSourceArchive;
constexpr uint64_t maxBytes = 64 * 1024 * 1024;
constexpr const char* magicName = "OpenSWMM accepted water-only engine session";
/// A [RESTART] continuation record: the continuation model at the record's time around the
/// engine checkpoint (SWMMEngine::wrapContinuationRecord).
constexpr const char* continuationMagic = "OpenSWMM continuation record v1";
constexpr const char* fileMagic = "OpenSWMM file-backed water engine session";
constexpr const char* streamMagic = "OpenSWMM engine session with source stream";
/**
 * @brief Throw an engine-checkpoint diagnostic when a required invariant fails.
 *
 * No rollback or state cleanup; allocation/diagnostic exceptions propagate.
 *
 * @param[in] ok Condition to require; false throws.
 * @param[in] message Non-NULL diagnostic copied into runtime_error on failure.
 */
void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
/**
 * @brief Reject nonfinite floating-point checkpoint scalars.
 *
 * Non-floating types are deliberately ignored; does not validate enums, integer ranges or units. A
 * rejected value throws runtime_error.
 *
 * @param[in] v Borrowed scalar/container with archive-native units.
 */
template <class T> void finite(const T& v) {
    if constexpr (std::is_floating_point_v<T>)
        require(std::isfinite(v), "Nonfinite engine checkpoint field.");
}

/**
 * @brief Recursively check floating-point values in a checkpoint vector.
 *
 * No size/shape checks or mutation; throws at the first nonfinite floating leaf. A rejected value
 * throws runtime_error.
 *
 * @param[in] v Borrowed scalar/container with archive-native units.
 */
template <class T> void finite(const std::vector<T>& v) {
    for (const auto& x : v)
        finite(x);
}
/**
 * @brief Recursively check floating-point values in a fixed checkpoint array.
 *
 * Visits all N elements; no unit/range validation beyond finite floating leaves. A rejected value
 * throws runtime_error.
 *
 * @param[in] v Borrowed scalar/container with archive-native units.
 */
template <class T, std::size_t N> void finite(const std::array<T, N>& v) {
    for (const auto& x : v)
        finite(x);
}
/**
 * @brief Visit one archive field and check floating leaves for finiteness.
 *
 * Vector visitation may resize on decode. Archive consumption occurs before finite validation, so
 * failures retain decoded values and advanced cursor. Archive/finite/allocation exceptions
 * propagate.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] v Borrowed source on encode or destination on decode; units remain unchanged.
 */
template <class T> void field(Archive& a, T& v) {
    a(v);
    finite(v);
}
/**
 * @brief Visit each element of a native fixed array with finite checks.
 *
 * Preserves array length, visits in index order and leaves earlier decoded elements changed on
 * failure. Archive/finite/allocation exceptions propagate.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] v Borrowed source on encode or destination on decode; units remain unchanged.
 */
template <class T, std::size_t N> void field(Archive& a, T (&v)[N]) {
    for (auto& x : v)
        field(a, x);
}
/**
 * @brief Visit a field pack in order with finite checks.
 *
 * Earlier fields remain consumed/changed if a later archive/finite check throws.
 * Archive/finite/allocation exceptions propagate.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] v Borrowed source on encode or destination on decode; units remain unchanged.
 */
template <class... T> void fields(Archive& a, T&... v) {
    (field(a, v), ...);
}
/**
 * @brief Visit a scalar or aggregate state field through checked archive plumbing.
 *
 * Delegates to field; no additional domain/unit validation. Archive/finite/allocation exceptions
 * propagate.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] v Borrowed source on encode or destination on decode; units remain unchanged.
 */
template <class T> void stateField(Archive& a, T& v) {
    field(a, v);
}
/**
 * @brief Visit a state vector while preserving its current shape on decode.
 *
 * Uses fixed archive length, refusing a mismatch rather than resizing. Checks floating leaves after
 * consumption; no rollback. Archive/finite/allocation exceptions propagate.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] v Borrowed source on encode or destination on decode; units remain unchanged.
 */
template <class T> void stateField(Archive& a, std::vector<T>& v) {
    a.fixed(v);
    finite(v);
}
/**
 * @brief Visit explicit radiative-exchange configuration fields.
 *
 * Copies current stored W/m2, fractions, emissivities, temperature conventions, source mode and
 * series index; no finite/range checks are added by this helper. Archive/allocation exceptions
 * propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] r Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void radiativeConfig(Archive& a, RadiativeConfig& r) {
    a(r.shortwave_wm2, r.albedo, r.shade_factor, r.sky_view, r.emiss_water, r.emiss_landcover,
      r.atm_emiss_coeff, r.lw_reflection, r.landcover_temp, r.sw_mode, r.sw_ts_index);
}
/**
 * @brief Visit explicit bed/sediment material and thermal configuration fields.
 *
 * Copies stored geometry/material/diffusion/temperature settings and presence flags without unit
 * conversion or semantic checks. Archive/allocation exceptions propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] s Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void sedimentConfig(Archive& a, SedimentConfig& s) {
    a(s.mesh_ground, s.ground_source_configured, s.mesh_porosity, s.thermal_diffusivity,
      s.solute_diffusivity, s.bed_thickness, s.ground_depth, s.ground_temp, s.has_ground_temp,
      s.ground_ts_index, s.hyporheic_velocity, s.sed_density, s.sed_specific_heat, s.initial_temp,
      s.has_initial_temp);
}
/**
 * @brief Visit explicit heat configuration, source overrides, solar and cloud settings.
 *
 * Override rows can resize; resolved per-object override arrays require matching saved shapes.
 * Retains SI/material/temperature conventions; no domain validation or compiled source binding.
 * Archive/allocation exceptions propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] h Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void heatConfig(Archive& a, HeatConfigData& h) {
    a(h.configured, h.radiative_exchange, h.surface_exchange, h.dry_temp_policy, h.layer_conduction,
      h.conduction.water_conductivity, h.conduction.sed_conductivity, h.conduction.sed_density,
      h.conduction.sed_specific_heat, h.sediment_exchange);
    radiativeConfig(a, h.radiative);
    sedimentConfig(a, h.sediment);
    a.sequence(h.overrides.rows, [&](auto& row) { a(row.attr, row.scope, row.name, row.value); });
    a.sequence(h.overrides.rad_link, [&](auto& row) { radiativeConfig(a, row); }, true);
    a.sequence(h.overrides.rad_node, [&](auto& row) { radiativeConfig(a, row); }, true);
    a.sequence(h.overrides.sed_link, [&](auto& row) { sedimentConfig(a, row); }, true);
    a.sequence(h.overrides.rad_cell, [&](auto& row) { radiativeConfig(a, row); }, true);
    a.sequence(h.overrides.sed_cell, [&](auto& row) { sedimentConfig(a, row); }, true);
    a(h.overrides.resolved);
    auto& solar = h.solar;
    a(solar.latitude_deg, solar.longitude_deg, solar.timezone_hours, solar.has_latitude,
      solar.has_longitude, solar.has_timezone, solar.elevation_m, solar.has_elevation, solar.aod380,
      solar.aod500, solar.precip_water_cm, solar.ozone_cm, solar.ground_albedo);
    auto& cloud = h.cloud;
    a(cloud.configured, cloud.use_timeseries, cloud.ts_index, cloud.fraction, cloud.sw_atten_k,
      cloud.sw_atten_n, cloud.lw_cloud_k);
    for (double& value : h.global_temp)
        a(value);
    for (bool& value : h.configured_source)
        a(value);
    a(h.node_over_source, h.node_over_node, h.node_over_temp);
}
/**
 * @brief Visit heat transport inventories, temperatures and source accumulators.
 *
 * Copies retained thermal state and current forcing in their native conventions; vector decode can
 * resize. Does not rebind process components or check finite values here. Archive/allocation
 * exceptions propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] h Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void heatState(Archive& a, HeatState& h) {
    a(h.legacy_seeded, h.shortwave_now, h.cloud_now);
    a(h.mesh_contact_link, h.node_temp_vol_in, h.node_lid_drain_temp_vol_in, h.node_temp,
      h.link_temp, h.subarea_temp, h.subarea_vol_prev, h.subcatch_runoff_temp,
      h.subcatch_runon_temp_vol_in, h.subcatch_runon_temp_rate, h.subcatch_outfall_temp_vol,
      h.subcatch_lid_drain_temp_cfs);
}
/**
 * @brief Visit retained link/cell bed-zone thermal and solute state.
 *
 * Copies species counts, seeded flags, temperature and concentration vectors without validating
 * shape/count consistency. Archive/allocation exceptions propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] b Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void bedZoneState(Archive& a, BedZoneState& b) {
    a(b.n_species, b.seeded, b.cell_n_species, b.cells_seeded);
    a(b.link_temp, b.link_conc, b.cell_temp, b.cell_conc);
}
/**
 * @brief Compute reflected CRC-32 over every checkpoint byte.
 *
 * Integrity checksum only; no allocation, cryptographic identity or authenticity guarantee.
 *
 * @param[in] bytes Borrowed binary string; embedded NUL bytes participate.
 * @return CRC-32 using polynomial0xedb88320, complemented initial/final accumulator.
 */
uint32_t checksum(const std::string& bytes) {
    uint32_t crc = ~uint32_t(0);
    for (unsigned char c : bytes) {
        crc ^= c;
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return ~crc;
}
/**
 * @brief Read one nonempty bounded engine-checkpoint file as owned bytes.
 *
 * Throws runtime_error for size/read failures and filesystem/allocation exceptions as encountered.
 * Size changes during reading can fail; no file lock or content checksum validation here.
 *
 * @param[in] path Borrowed UTF-8 path to a readable file; filesystem metadata size must be1..64
 *     MiB.
 * @return Owned binary bytes after exact-length read and EOF check.
 */
std::string readFile(const std::string& path) {
    std::error_code ec;
    auto size = std::filesystem::file_size(io::utf8_path(path), ec);
    require(!ec && size > 0 && size <= maxBytes,
            "Engine checkpoint is missing or exceeds its size limit.");
    std::ifstream in(io::utf8_path(path), std::ios::binary);
    std::string bytes(size, '\0');
    in.read(bytes.data(), bytes.size());
    require(bool(in) && in.peek() == std::char_traits<char>::eof(),
            "Engine checkpoint read failed.");
    return bytes;
}
/**
 * @brief Publish checkpoint bytes through an exclusive sibling staging file.
 *
 * Writes path.session-part-N with exclusive creation, closes it, then publishes.
 * Stage/write/close/rename failures throw; cleanup is attempted, not a crash-durability/fsync
 * guarantee. Replacement inspects old/new magic only, without full archive validation. Atomic
 * serial prevents same-process suffix reuse; caller serializes writes to one destination.
 *
 * @param[in] path Borrowed UTF-8 destination. Replacement allows only an existing recognized
 *     checkpoint of the same magic kind.
 * @param[in] bytes Borrowed serialized checkpoint bytes; caller validates contents/size before
 *     publication.
 * @param[in] exclusive True refuses an existing destination and publishes with no-replace; false
 *     uses rename replacement.
 */
void publish(const std::string& path, const std::string& bytes, bool exclusive = false) {
    if (exclusive)
        require(!std::filesystem::exists(std::filesystem::symlink_status(io::utf8_path(path))),
                "Checkpoint destination already exists.");
    else if (std::filesystem::exists(io::utf8_path(path))) {
        Archive old(readFile(path));
        std::string magic;
        old(magic);
        Archive incoming(bytes);
        std::string next;
        incoming(next);
        require(magic == next && (magic == magicName || magic == streamMagic || magic == fileMagic),
                "Engine checkpoint destination is an unrelated file.");
    }
    static std::atomic<uint64_t> serial{0};
    auto part = path + ".session-part-" + std::to_string(++serial);
    FILE* f = io::fopen_path(io::utf8_path(part), "wbx");
    require(f, "Cannot create engine checkpoint publication file.");
    bool written = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    bool closed = std::fclose(f) == 0;
    if (!written || !closed) {
        std::filesystem::remove(io::utf8_path(part));
        throw std::runtime_error("Engine checkpoint write failed.");
    }
    if (exclusive) {
        try {
            io::publishCheckpointNoReplace(io::utf8_path(part), io::utf8_path(path));
        } catch (...) {
            std::error_code ignored;
            std::filesystem::remove(io::utf8_path(part), ignored);
            throw;
        }
        return;
    }
    std::error_code ec;
    std::filesystem::rename(io::utf8_path(part), io::utf8_path(path), ec);
    if (ec) {
        std::filesystem::remove(io::utf8_path(part));
        throw std::runtime_error("Cannot publish engine checkpoint: " + ec.message());
    }
}
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
struct FileCheckpointEnvelope {
    uint32_t version = 1;
    std::string physical, binary, mesh, source;
    /**
     * @brief Decode and verify a file-backed checkpoint envelope.
     *
     * Requires recognized magic, version1 or2, no trailing bytes and matching CRC over the four payload
     * strings. Archive/allocation/validation failures throw; does not open companions or restore state.
     *
     * @param[in] bytes Owned/copied envelope containing physical/binary/mesh/source byte strings.
     */
    explicit FileCheckpointEnvelope(std::string bytes) {
        Archive in(std::move(bytes));
        std::string magic;
        uint32_t crc;
        in(magic, version, crc, physical, binary, mesh, source);
        in.finish();
        Archive data;
        data(physical, binary, mesh, source);
        require(magic == fileMagic && (version == 1 || version == 2) &&
                    crc == checksum(data.bytes()),
                "File-backed checkpoint checksum or version differs.");
    }
    /**
     * @brief Encode the manifest binding excluding the source stream contract.
     * @return Owned same-platform bytes of physical, binary and mesh payloads in order.
     */
    std::string binding() {
        Archive a;
        a(physical, binary, mesh);
        return a.bytes();
    }
    /**
     * @brief Encode the versioned envelope and checksum of all four payloads.
     *
     * Throws on oversized output/archive allocation; does not publish files or validate member
     * contracts.
     * @return Owned magic/version/CRC/payload archive, limited to64 MiB.
     */
    std::string encode() {
        Archive data;
        data(physical, binary, mesh, source);
        auto crc = checksum(data.bytes());
        std::string magic = fileMagic;
        Archive out;
        out(magic, version, crc, physical, binary, mesh, source);
        require(out.bytes().size() <= maxBytes, "File checkpoint exceeds its model-state limit.");
        return out.bytes();
    }
};
struct FileOutputContract {
    uint32_t version = 1;
    int periods = 0;
    double cadence = 0, due = -1;
    hsize_t steps = 0;
    bool groundwater = false;
    io::CheckpointFile file;
    /**
     * @brief Decode one bounded binary or mesh output-resume contract.
     *
     * Requires version1, nonnegative periods and finite cadence/due, then decodes CheckpointFile. Does
     * not impose every cadence/due range or validate companion file contents; throws on invalid
     * archive.
     *
     * @param[in] bytes Owned/copied contract smaller than32768 bytes; no trailing bytes allowed.
     * @param[in] mesh True parses cadence/steps/due/groundwater layout; false parses binary periods.
     */
    FileOutputContract(std::string bytes, bool mesh) {
        require(bytes.size() < 32768, "File output contract exceeds its limit.");
        Archive in(std::move(bytes));
        std::string descriptor;
        if (mesh)
            in(version, cadence, steps, due, groundwater, descriptor);
        else
            in(version, periods, descriptor);
        in.finish();
        require(version == 1 && periods >= 0 && std::isfinite(cadence) && std::isfinite(due),
                "Invalid file output contract.");
        file = io::CheckpointFile::decode(std::move(descriptor));
    }
    /**
     * @brief Encode the current output-resume contract without opening its file.
     *
     * No complete semantic/size validation beyond descriptor/archive encoding.
     *
     * @param[in] mesh True writes mesh cadence/steps/due/groundwater layout; false writes binary
     *     periods.
     * @return Owned same-platform contract including encoded CheckpointFile descriptor.
     */
    std::string encode(bool mesh) {
        Archive out;
        auto descriptor = file.encode();
        if (mesh)
            out(version, cadence, steps, due, groundwater, descriptor);
        else
            out(version, periods, descriptor);
        return out.bytes();
    }
};
struct StreamContract {
    std::string path, cursor;
    uint64_t anchor = 0, whole = 0;
    /**
     * @brief Decode a bounded source-stream continuation contract.
     *
     * Requires nonempty path shorter than8192 bytes with no embedded NUL. Cursor, anchor and whole
     * values are copied without file access or compatibility validation. Archive/allocation failures
     * throw.
     *
     * @param[in] bytes Owned/copied archive smaller than32768 bytes; no trailing bytes permitted.
     */
    explicit StreamContract(std::string bytes) {
        require(bytes.size() < 32768, "Source stream contract exceeds its limit.");
        Archive in(std::move(bytes));
        in(path, cursor, anchor, whole);
        in.finish();
        require(!path.empty() && path.size() < 8192 && path.find('\0') == std::string::npos,
                "Invalid source stream path.");
    }
    /**
     * @brief Encode a source-stream path, cursor, anchor and whole-file binding.
     * @return Owned same-platform bytes; no path/size/file validation occurs here.
     */
    std::string encode() {
        Archive out;
        out(path, cursor, anchor, whole);
        return out.bytes();
    }
};
// Bundle v2 contains only fixed relative member names. Resolve after computing
// the saved manifest binding, which includes the original relative descriptors.
/**
 * @brief Resolve version2 fixed-name checkpoint companions against the manifest directory.
 *
 * Requires exact binary.out, mesh.h5 and source.history relative members and checks companion file
 * sizes through checkpointFileSize. Re-encodes absolute descriptors; caller computes saved binding
 * before calling. Does not restore output state, compare checksums or make a relocation
 * transaction. Throws on invalid references/files/archives.
 *
 * @param[in,out] saved Borrowed envelope; version other than2 is unchanged. Descriptor rewrites
 *     occur after validation.
 * @param[in] checkpoint Borrowed UTF-8 manifest path; root is its canonical absolute parent.
 */
void resolveBundle(FileCheckpointEnvelope& saved, const std::string& checkpoint) {
    if (saved.version != 2)
        return;
    const auto path = io::utf8_path(checkpoint);
    io::checkpointFileSize(path);
    const auto root = std::filesystem::canonical(std::filesystem::absolute(path).parent_path());
    FileOutputContract binary(saved.binary, false), mesh(saved.mesh, true);
    StreamContract source(saved.source);
    require(binary.file.path == io::utf8_path("binary.out") &&
                mesh.file.path == io::utf8_path("mesh.h5") && source.path == "source.history",
            "Bundle references must use their fixed relative member names.");
    binary.file.path = root / "binary.out";
    mesh.file.path = root / "mesh.h5";
    source.path = io::path_utf8(root / "source.history");
    io::checkpointFileSize(binary.file.path);
    io::checkpointFileSize(mesh.file.path);
    io::checkpointFileSize(root / "source.history");
    saved.binary = binary.encode(false);
    saved.mesh = mesh.encode(true);
    saved.source = source.encode();
}
#endif
#ifdef OPENSWMM_HAS_2D
using WaterDriver = twoD::RuntimeWaterDriverCheckpoint;
constexpr uint64_t maxDriverBytes = 8 * 1024 * 1024;
/**
 * @brief Validate a runtime water-driver checkpoint schedule and payload size.
 *
 * Requires finite next_update_seconds equal-1 or>=time; does not inspect opaque state bytes,
 * next_sequence or hydraulic compatibility. Throws runtime_error on failure.
 *
 * @param[in] s Borrowed snapshot; state must contain at most8 MiB.
 * @param[in] time Finite accepted-boundary seconds supplied by caller.
 */
void driverSnapshotOk(const WaterDriver::Snapshot& s, double time) {
    require(std::isfinite(s.next_update_seconds) &&
                (s.next_update_seconds == -1 || s.next_update_seconds >= time),
            "Water driver next update precedes the accepted boundary.");
    require(s.state.size() <= maxDriverBytes, "Water driver state exceeds its size limit.");
}
/**
 * @brief Capture and validate an external driver against an accepted hydraulic checkpoint.
 *
 * Checks snapshot size/schedule, agreement with live nextUpdateSeconds and a non-NULL trial
 * prepared restore. Trial is discarded without commit. Driver/archive/allocation exceptions
 * propagate; integrity CRCs are not authentication.
 *
 * @param[in] driver Borrowed live driver; capture/prepareRestore must obey its nonmutating
 *     preparation contract.
 * @param[in] time Finite accepted-boundary seconds, copied exactly into the envelope.
 * @param[in] hydraulic Borrowed physical checkpoint bytes bound by CRC-32.
 * @return Owned version1 same-platform envelope including identity, schedule, sequence, opaque
 *     state and CRCs.
 */
std::string captureDriver(const WaterDriver& driver, double time, const std::string& hydraulic) {
    auto state = driver.capture(time);
    driverSnapshotOk(state, time);
    require(state.next_update_seconds == driver.nextUpdateSeconds(),
            "Water driver captured schedule differs from its live cursor.");
    auto trial = driver.prepareRestore(state, time);
    require(bool(trial), "Water driver returned no prepared restore.");
    Archive payload;
    payload(state.next_sequence, state.next_update_seconds, state.state);
    auto identity = driver.identity(), bytes = payload.bytes();
    auto crc = checksum(bytes), water_crc = checksum(hydraulic);
    uint32_t version = 1, endian = 0x01020304;
    std::string magic = "OpenSWMM external water driver";
    Archive out;
    out(magic, version, endian, identity, time, water_crc, bytes, crc);
    return out.bytes();
}
/**
 * @brief Validate and prepare an external driver restore without committing it.
 *
 * Validates magic/version/endian, identity/time, physical and payload CRCs, bounded state and
 * schedule. Does not commit driver or hydraulic state. Driver/archive/allocation exceptions
 * propagate.
 *
 * @param[in] driver Borrowed driver whose identity and prepareRestore contract must match the
 *     envelope.
 * @param[in] time Accepted-boundary seconds; saved time must compare exactly equal.
 * @param[in] hydraulic Borrowed accepted hydraulic bytes whose CRC must match.
 * @param[in] bytes Owned/copied envelope, maximum8 MiB+8192 bytes; consumed without trailing data.
 * @param[out] inspection Optional destination assigned only after successful non-NULL
 *     prepareRestore; otherwise preserved.
 * @return Owned prepared restore; caller decides whether/when to commit.
 */
std::unique_ptr<WaterDriver::PreparedRestore>
prepareDriver(const WaterDriver& driver, double time, const std::string& hydraulic,
              std::string bytes, CheckpointInspection::Driver* inspection = nullptr) {
    require(bytes.size() <= maxDriverBytes + 8192, "Water driver archive exceeds its size limit.");
    Archive in(std::move(bytes));
    std::string magic, identity, payload;
    uint32_t version, endian, water_crc, crc;
    double saved;
    in(magic, version, endian, identity, saved, water_crc, payload, crc);
    in.finish();
    require(magic == "OpenSWMM external water driver" && version == 1 && endian == 0x01020304 &&
                identity == driver.identity() && saved == time &&
                water_crc == checksum(hydraulic) && crc == checksum(payload),
            "Water driver checkpoint identity/time/prescription binding differs.");
    WaterDriver::Snapshot state;
    Archive p(std::move(payload));
    p(state.next_sequence, state.next_update_seconds, state.state);
    p.finish();
    driverSnapshotOk(state, time);
    auto prepared = driver.prepareRestore(state, time);
    require(bool(prepared), "Water driver returned no prepared restore.");
    if (inspection)
        *inspection = {identity, state.next_sequence, state.next_update_seconds};
    return prepared;
}
#endif
// Report dates are the exact calendar grid that the output validators check,
// including REPORT_START and the writer's one-millisecond date convention.
/**
 * @brief Derive inspected report coverage on the engine's exact calendar grid.
 *
 * Checks version/count/grid/cadence and record coverage after REPORT_START using the writer's +1ms
 * convention. Mesh cadence is stored in days and rounded to a report stride after range checks.
 * Does not validate image/descriptor content or read companion files; throws on inconsistent
 * grid/coverage.
 *
 * @param[in] bytes Owned/copied version1 binary or mesh output contract bytes; parsed fully.
 * @param[in] mesh True selects mesh cadence/record layout, false binary period-count layout.
 * @param[in] ctx Borrowed options with positive finite report_step seconds and valid OADate
 *     start/report-start.
 * @param[in] next_report_ms Next report cursor in elapsed milliseconds; must lie exactly on a
 *     positive integer report grid.
 * @return Enabled metadata with count/cadence seconds and first/last OADates when records exist.
 */
CheckpointInspection::Reports inspectReports(std::string bytes, bool mesh,
                                             const SimulationContext& ctx, double next_report_ms) {
    Archive in(std::move(bytes));
    uint32_t version;
    uint64_t records = 0;
    double cadence = 0, due = 0;
    bool groundwater = false;
    std::string image_or_descriptor;
    if (mesh)
        in(version, cadence, records, due, groundwater, image_or_descriptor);
    else {
        int count;
        in(version, count, image_or_descriptor);
        require(count >= 0, "Invalid inspected report count.");
        records = count;
    }
    in.finish();
    require(version == 1, "Unsupported inspected report version.");
    const double step = ctx.options.report_step, step_ms = 1000 * step,
                 grid = std::round(next_report_ms / step_ms);
    require(std::isfinite(grid) && grid >= 1 && grid <= std::numeric_limits<int>::max() &&
                grid * step_ms == next_report_ms,
            "Invalid inspected report grid.");
    const auto completed = static_cast<int>(grid) - 1;
    const double ratio = mesh && cadence > 0 ? cadence * constants::SEC_PER_DAY_INT / step : 1;
    require(std::isfinite(ratio) && ratio >= 1 && ratio <= std::numeric_limits<int>::max(),
            "Invalid inspected report cadence.");
    const auto stride = static_cast<int>(std::round(ratio));
    CheckpointInspection::Reports result;
    result.enabled = true;
    result.records = records;
    result.cadence_seconds = stride * step;
    if (!records)
        return result;
    auto date = [&](int report) {
        return datetime::addSeconds(ctx.options.start_date, (report * step_ms + 1) / 1000);
    };
    int first = 1, upper = completed + 1;
    while (first < upper) {
        const int middle = first + (upper - first) / 2;
        if (date(middle) < ctx.options.report_start)
            first = middle + 1;
        else
            upper = middle;
    }
    require(first <= completed && records <= uint64_t(1 + (completed - first) / stride),
            "Inspected report coverage exceeds its grid.");
    result.first_date = date(first);
    result.last_date = date(first + static_cast<int>(records - 1) * stride);
    return result;
}
// Explicit fields: no padding, file handles, plugins or compiled expressions.
#define BALANCE(X)                                                                                 \
    X(runoff_rainfall)                                                                             \
    X(runoff_runon)                                                                                \
    X(runoff_evap)                                                                                 \
    X(runoff_infil)                                                                                \
    X(runoff_runoff)                                                                               \
    X(runoff_lid_drain)                                                                            \
    X(runoff_snowremov)                                                                            \
    X(runoff_init_store)                                                                           \
    X(runoff_final_store)                                                                          \
    X(runoff_init_snow)                                                                            \
    X(runoff_final_snow)                                                                           \
    X(routing_dry_weather)                                                                         \
    X(routing_wet_weather)                                                                         \
    X(routing_gw_inflow)                                                                           \
    X(routing_link_gw_inflow)                                                                      \
    X(routing_rdii)                                                                                \
    X(routing_external)                                                                            \
    X(routing_flooding)                                                                            \
    X(routing_coupling_out)                                                                        \
    X(routing_outflow)                                                                             \
    X(routing_evap_loss)                                                                           \
    X(routing_seep_loss)                                                                           \
    X(routing_init_storage)                                                                        \
    X(routing_final_storage)                                                                       \
    X(routing_forcing_inflow)                                                                      \
    X(routing_forcing_qual_inflow)                                                                 \
    X(gw_infil)                                                                                    \
    X(gw_upper_evap)                                                                               \
    X(gw_lower_evap)                                                                               \
    X(gw_lower_perc)                                                                               \
    X(gw_lateral_flow)                                                                             \
    X(gw_init_storage)                                                                             \
    X(gw_final_storage)                                                                            \
    X(gw_infil_2d_recharge)                                                                        \
    X(step_flooding)                                                                               \
    X(step_outflow)                                                                                \
    X(step_dw_inflow)                                                                              \
    X(step_gw_inflow)                                                                              \
    X(step_rdii_inflow)                                                                            \
    X(step_ext_inflow)                                                                             \
    X(last_step_flow_error)                                                                        \
    X(step_ext_withdrawal)                                                                         \
    X(qual_init_buildup)                                                                           \
    X(qual_final_buildup)                                                                          \
    X(qual_surface_buildup)                                                                        \
    X(qual_wet_deposition)                                                                         \
    X(qual_sweeping)                                                                               \
    X(qual_bmp_removal)                                                                            \
    X(qual_infil_loss)                                                                             \
    X(qual_runoff_load)                                                                            \
    X(qual_routing_wet)                                                                            \
    X(qual_routing_outflow)                                                                        \
    X(qual_routing_flood)                                                                          \
    X(qual_routing_init)                                                                           \
    X(qual_routing_final)                                                                          \
    X(qual_routing_reacted)                                                                        \
    X(qual_routing_ii_in)                                                                          \
    X(qual_routing_dw_in)                                                                          \
    X(qual_routing_gw_in)                                                                          \
    X(qual_routing_ex_in)                                                                          \
    X(qual_routing_seep)                                                                           \
    X(qual_routing_evap)                                                                           \
    X(qual_routing_final_dry)                                                                      \
    X(routing_report)                                                                              \
    X(qual_routing_report)                                                                         \
    X(qual_routing_report_ledger)                                                                  \
    X(qual_routing_report_rates)
#define STATS(X)                                                                                   \
    X(min_step)                                                                                    \
    X(max_step)                                                                                    \
    X(sum_step)                                                                                    \
    X(n_steps)                                                                                     \
    X(steady_pct)                                                                                  \
    X(steady_time)                                                                                 \
    X(report_steps)                                                                                \
    X(report_time)                                                                                 \
    X(max_outfall_flow)                                                                            \
    X(step_counts)                                                                                 \
    X(step_intervals)                                                                              \
    X(n_non_converged)                                                                             \
    X(sum_iterations)                                                                              \
    X(max_courant)                                                                                 \
    X(slot_peak_share)                                                                             \
    X(slot_time_above_s)                                                                           \
    X(fv_nsteps)                                                                                   \
    X(fv_nflux)                                                                                    \
    X(fv_avg_h)                                                                                    \
    X(fv_last_h)                                                                                   \
    X(fv_min_h)                                                                                    \
    X(fv_active_min)                                                                               \
    X(fv_active_mean)                                                                              \
    X(fv_active_max)                                                                               \
    X(fv_tier_cells)                                                                               \
    X(fv_n_tiers)                                                                                  \
    X(fv_dt_argmin_pressurized)                                                                    \
    X(fv_dt_argmin_band)                                                                           \
    X(fv_dt_argmin_free)                                                                           \
    X(fv_dt_argmin_node)                                                                           \
    X(fv_macro_cycles)                                                                             \
    X(fv_macro_rejected)                                                                           \
    X(lstep_mode)
#define CLIMATE(X)                                                                                 \
    X(temperature)                                                                                 \
    X(temp_range)                                                                                  \
    X(evap_rate)                                                                                   \
    X(wind_speed)                                                                                  \
    X(humidity)                                                                                    \
    X(temperature_src)                                                                             \
    X(file_tmin)                                                                                   \
    X(file_tmax)                                                                                   \
    X(wind_speed_src)                                                                              \
    X(gamma)                                                                                       \
    X(ea)                                                                                          \
    X(latitude)                                                                                    \
    X(elev)                                                                                        \
    X(snow_divt)                                                                                   \
    X(monthly_evap)                                                                                \
    X(evaprate_ucf)                                                                                \
    X(adjust_evap)                                                                                 \
    X(next_evap_date)                                                                              \
    X(next_evap_rate)                                                                              \
    X(evap_ts_pos)                                                                                 \
    X(adjust_temp)                                                                                 \
    X(adjust_rain)                                                                                 \
    X(adjust_hydcon)                                                                               \
    X(evap_method)                                                                                 \
    X(infil_factor)                                                                                \
    X(recovery_factor)                                                                             \
    X(temp_ts_index)                                                                               \
    X(evap_ts_index)                                                                               \
    X(humidity_ts_index)                                                                           \
    X(recovery_pat_index)                                                                          \
    X(tmin_daily)                                                                                  \
    X(tmax_daily)                                                                                  \
    X(prev_tmax)                                                                                   \
    X(hrsr)                                                                                        \
    X(hrss)                                                                                        \
    X(prev_hrss)                                                                                   \
    X(next_tmin)                                                                                   \
    X(next_hrsr)                                                                                   \
    X(dtlong)                                                                                      \
    X(has_minmax)                                                                                  \
    X(last_temp_doy)
#define OPTIONS(X)                                                                                 \
    X(start_date)                                                                                  \
    X(end_date)                                                                                    \
    X(total_duration_ms)                                                                           \
    X(report_start)                                                                                \
    X(routing_step)                                                                                \
    X(routing_step_authored)                                                                       \
    X(min_routing_step)                                                                            \
    X(dry_step)                                                                                    \
    X(wet_step)                                                                                    \
    X(report_step)                                                                                 \
    X(dry_days)                                                                                    \
    X(variable_step)                                                                               \
    X(lengthening_step)                                                                            \
    X(sweep_start)                                                                                 \
    X(sweep_end)                                                                                   \
    X(flow_units)                                                                                  \
    X(routing_model)                                                                               \
    X(quality_solver)                                                                              \
    X(quality_step)                                                                                \
    X(max_segments_per_link)                                                                       \
    X(lard_rwpt)                                                                                   \
    X(rwpt_seed)                                                                                   \
    X(water_age)                                                                                   \
    X(outfall_backflow_zero)                                                                       \
    X(heat_transport)                                                                              \
    X(humidity)                                                                                    \
    X(humidity_type)                                                                               \
    X(humidity_var)                                                                                \
    X(humidity_ts_name)                                                                            \
    X(water_density)                                                                               \
    X(water_specific_heat)                                                                         \
    X(wind_func_coeff_a)                                                                           \
    X(wind_func_coeff_b)                                                                           \
    X(pressure_ratio)                                                                              \
    X(infiltration)                                                                                \
    X(runoff_model)                                                                                \
    X(max_trials)                                                                                  \
    X(surcharge_method)                                                                            \
    X(tpa_celerity)                                                                                \
    X(dps_target_celerity)                                                                         \
    X(dps_alpha)                                                                                   \
    X(dps_decay_time)                                                                              \
    X(unsteady_friction)                                                                           \
    X(report_signed_heads)                                                                         \
    X(uf_k3)                                                                                       \
    X(node_continuity)                                                                             \
    X(virtual_junction_momentum)                                                                   \
    X(anderson_accel)                                                                              \
    X(normal_flow_ltd)                                                                             \
    X(force_main_eqn)                                                                              \
    X(inertial_damping)                                                                            \
    X(link_offsets)                                                                                \
    X(min_slope)                                                                                   \
    X(min_surf_area)                                                                               \
    X(head_tol)                                                                                    \
    X(sys_flow_tol)                                                                                \
    X(lat_flow_tol)                                                                                \
    X(skip_steady_state)                                                                           \
    X(write_absolute_paths)                                                                        \
    X(quality_routing)                                                                             \
    X(allow_ponding)                                                                               \
    X(ignore_rainfall)                                                                             \
    X(ignore_snow_melt)                                                                            \
    X(ignore_groundwater)                                                                          \
    X(ignore_rdii)                                                                                 \
    X(ignore_routing)                                                                              \
    X(ignore_quality)                                                                              \
    X(ignore_2d)                                                                                   \
    X(rule_step)                                                                                   \
    X(num_threads)                                                                                 \
    X(crs)                                                                                         \
    X(evap_type)                                                                                   \
    X(evap_values)                                                                                 \
    X(evap_ts_name)                                                                                \
    X(evap_recovery_pat)                                                                           \
    X(evap_dry_only)                                                                               \
    X(pan_coeff)                                                                                   \
    X(temp_source)                                                                                 \
    X(temp_ts_name)                                                                                \
    X(temp_file_start)                                                                             \
    X(temp_units)                                                                                  \
    X(wind_type)                                                                                   \
    X(wind_speed)                                                                                  \
    X(snow_divt)                                                                                   \
    X(snow_ati_wt)                                                                                 \
    X(snow_nrg_ratio)                                                                              \
    X(snow_lat)                                                                                    \
    X(snow_dtlong)                                                                                 \
    X(snow_elev)                                                                                   \
    X(snow_min_melt)                                                                               \
    X(snow_max_melt)                                                                               \
    X(adc_imperv)                                                                                  \
    X(adc_perv)                                                                                    \
    X(rpt_disabled)                                                                                \
    X(rpt_subcatchments)                                                                           \
    X(rpt_nodes)                                                                                   \
    X(rpt_links)                                                                                   \
    X(rpt_input)                                                                                   \
    X(rpt_continuity)                                                                              \
    X(rpt_flowstats)                                                                               \
    X(rpt_stats_count)                                                                             \
    X(rpt_controls)                                                                                \
    X(rpt_averages)                                                                                \
    X(rpt_link_steps)                                                                              \
    X(rpt_subcatch_names)                                                                          \
    X(rpt_node_names)                                                                              \
    X(rpt_link_names)
#define ENGINE(X)                                                                                  \
    X(old_runoff_time_)                                                                            \
    X(new_runoff_time_)                                                                            \
    X(old_runoff_ms_)                                                                              \
    X(new_runoff_ms_)                                                                              \
    X(prev_runoff_step_sec_)                                                                       \
    X(new_rule_time_ms_)                                                                           \
    X(next_event_)                                                                                 \
    X(between_events_)                                                                             \
    X(last_melt_doy_)                                                                              \
    X(prev_lid_infil_vol_)                                                                         \
    X(prev_lid_evap_vol_)                                                                          \
    X(has_runoff_)                                                                                 \
    X(has_snow_)                                                                                   \
    X(last_step_steady_)                                                                           \
    X(routing_prev_rates_)                                                                         \
    X(lid_drain_q_interp_)
// Only water runtime fields are decoded; authored data stays in the fresh model.
#define SUBCATCH_WATER(X)                                                                          \
    X(runoff)                                                                                      \
    X(rainfall)                                                                                    \
    X(evap_loss)                                                                                   \
    X(infil_loss)                                                                                  \
    X(ponded_depth)                                                                                \
    X(old_ponded_depth)                                                                            \
    X(washoff_vout1)                                                                               \
    X(gw_flow)                                                                                     \
    X(snow_depth)                                                                                  \
    X(lid_drain_flow)                                                                              \
    X(old_runoff)                                                                                  \
    X(old_gw_flow)                                                                                 \
    X(old_snow_depth)                                                                              \
    X(old_lid_drain_flow)                                                                          \
    X(runon_inflow)                                                                                \
    X(old_runon_inflow)                                                                            \
    X(runon_rate)                                                                                  \
    X(outfall_runon_vol)                                                                           \
    X(gw_sw_head)                                                                                  \
    X(gw_node_avail_flow)                                                                          \
    X(gw_max_infil_vol)                                                                            \
    X(subarea_runoff_rate)                                                                         \
    X(lid_return_to_perv_cfs)                                                                      \
    X(lid_drain_runon_cfs)                                                                         \
    X(stat_precip_vol)                                                                             \
    X(stat_runon_vol)                                                                              \
    X(stat_gw_time)                                                                                \
    X(stat_evap_vol)                                                                               \
    X(stat_infil_vol)                                                                              \
    X(stat_imperv_vol)                                                                             \
    X(stat_perv_vol)                                                                               \
    X(stat_runoff_vol)                                                                             \
    X(stat_max_runoff)                                                                             \
    X(stat_gw_infil_vol)                                                                           \
    X(stat_gw_upper_evap_vol)                                                                      \
    X(stat_gw_lower_evap_vol)                                                                      \
    X(stat_gw_deep_perc_vol)                                                                       \
    X(stat_gw_flow_vol)                                                                            \
    X(stat_gw_max_flow)                                                                            \
    X(stat_gw_sum_theta)                                                                           \
    X(stat_gw_sum_depth)                                                                           \
    X(stat_gw_final_theta)                                                                         \
    X(stat_gw_final_depth)                                                                         \
    X(stat_gw_steps)                                                                               \
    X(snow_net_imperv)                                                                             \
    X(snow_net_perv)                                                                               \
    X(snow_melt_imperv)                                                                            \
    X(snow_melt_perv)                                                                              \
    X(snow_melt_age_imperv)                                                                        \
    X(snow_melt_age_perv)
#define GAGE_WATER(X)                                                                              \
    X(rainfall)                                                                                    \
    X(next_rainfall)                                                                               \
    X(api_rainfall)                                                                                \
    X(next_rain_date)                                                                              \
    X(is_raining)                                                                                  \
    X(st_cur)                                                                                      \
    X(st_next)                                                                                     \
    X(st_rain)                                                                                     \
    X(st_init)                                                                                     \
    X(st_used)                                                                                     \
    X(past_rain)                                                                                   \
    X(past_rain_accum)                                                                             \
    X(past_rain_interval)                                                                          \
    X(cumul_rain_accum)
#define LID_USAGE_WATER(X)                                                                         \
    X(wb_inflow)                                                                                   \
    X(wb_evap)                                                                                     \
    X(wb_infil)                                                                                    \
    X(wb_surf_flow)                                                                                \
    X(wb_drain_flow)                                                                               \
    X(wb_init_vol)                                                                                 \
    X(wb_final_vol)
#define RUNOFF_ENGINE(X)                                                                           \
    X(wet_q_interp_)                                                                               \
    X(gw_q_interp_)                                                                                \
    X(gw_q_node_)                                                                                  \
    X(lid_vlidin_vol_)                                                                             \
    X(lid_qsurf_cfs_)                                                                              \
    X(old_gw_rate_)                                                                                \
    X(lid_drain_q_units_)
/**
 * @brief Visit climate interpolation cursors, rates and daily moving-average state.
 *
 * Uses checked fields for CLIMATE members and moving-average arrays/front/count. Retains native
 * climate units; does not reopen weather files or validate cursor/count ranges. Archive/allocation
 * exceptions propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] s Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void climateState(Archive& a, climate::ClimateState& s) {
#define F(v) field(a, s.v);
    CLIMATE(F)
#undef F
    fields(a, s.temp_ma.ta, s.temp_ma.tr, s.temp_ma.front, s.temp_ma.count);
}
/**
 * @brief Encode the climate configuration subset used for checkpoint model binding.
 *
 * Excludes transient temperatures, moving averages and most runtime cursors; not a full climate
 * snapshot or standalone versioned archive.
 *
 * @param[in] s Climate state copied by value; selected material/location/adjustment/source cursor
 *     indices retain native units.
 * @return Owned same-platform bytes of the finite-checked configuration subset.
 */
std::string climateModel(climate::ClimateState s) {
    Archive a;
    fields(a, s.latitude, s.elev, s.snow_divt, s.monthly_evap, s.evaprate_ucf, s.adjust_evap,
           s.adjust_temp, s.adjust_rain, s.adjust_hydcon, s.evap_method, s.temp_ts_index,
           s.evap_ts_index, s.humidity_ts_index, s.recovery_pat_index, s.dtlong);
    return a.bytes();
}
/**
 * @brief Visit Green-Ampt material parameters and transient infiltration inventory.
 *
 * Uses finite-checked fields, preserving native feet/time conventions and saturation flag. Does not
 * enforce material consistency or inventory bounds; checkGreenAmpt performs selected checks.
 * Archive/allocation exceptions propagate with partial mutation.
 *
 * @param[in,out] a Borrowed read/write same-platform archive; read direction mutates the supplied
 *     field and advances its cursor.
 * @param[in,out] g Borrowed native configuration/state; overwritten incrementally in archive read
 *     mode.
 */
void greenAmpt(Archive& a, GreenAmptState& g) {
    fields(a, g.S, g.Ks, g.IMDmax, g.IMD, g.F, g.Fu, g.Fumax, g.Lu, g.T, g.saturated);
}
/**
 * @brief Require saved exfiltration material identity and selected inventory bounds.
 *
 * Requires0<=IMD<=IMDmax and F/Fu>=0. Does not check every physical relation, upper inventory
 * limit, timer or saturation flag. Throws runtime_error without modifying either state.
 *
 * @param[in] g Borrowed saved state, already finite-checked by archive decoding.
 * @param[in] model Borrowed live material against which S/Ks/IMDmax/Fumax/Lu must compare exactly.
 */
void checkGreenAmpt(const GreenAmptState& g, const GreenAmptState& model) {
    require(g.S == model.S && g.Ks == model.Ks && g.IMDmax == model.IMDmax &&
                g.Fumax == model.Fumax && g.Lu == model.Lu,
            "Engine exfiltration material differs.");
    require(g.IMD >= 0 && g.IMD <= g.IMDmax && g.F >= 0 && g.Fu >= 0,
            "Invalid engine exfiltration inventory.");
}
}

std::string SWMMEngine::queueHotstartCheckpoint(std::string checkpoint) {
    try {
        require(ctx_.state == EngineState::INITIALIZED && !checkpoint.empty() &&
                    pending_hotstart_checkpoint_.empty(),
                "Queue a nonempty native engine hotstart after initialize and before start.");
        pending_hotstart_checkpoint_ = std::move(checkpoint);
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}

std::string SWMMEngine::saveNativeHotstart(const std::string& path) const {
    std::string snapshot;
    const auto error = checkpointBytes(snapshot, false);
    if (!error.empty())
        return error;
    std::unique_ptr<HotStartFile> saved(HotStartManager::save_with_engine_checkpoint(
        ctx_, &runoff_, &groundwater_, path, snapshot));
    return saved ? std::string{} : HotStartManager::last_io_error();
}

// Runtime forcing channels a checkpoint saves and restores, with climate evaporation: each entry's
// mode, value and persistence, so a run continued from it applies the persistent forcing and any
// one-step forcing not yet applied, as the run that saved it would. The other channels are refused
// by name (checkCheckpointProfile) until their restore is tested.
#define RESTORED_FORCING(X)                                                                        \
    X(node_lat_inflow)                                                                             \
    X(node_head_boundary)                                                                          \
    X(link_flow)                                                                                   \
    X(link_setting)                                                                                \
    X(subcatch_rainfall)                                                                           \
    X(subcatch_evap)                                                                               \
    X(gage_rainfall)

namespace {
constexpr uint32_t forcingVersion =
    10000; ///< Added to the checkpoint version when it holds forcing.

/** Whether any restored channel holds a forcing. */
bool restoredForcingActive(const ForcingData& f) {
    const auto any = [](const std::vector<ForcingMode>& modes) {
        return std::any_of(modes.begin(), modes.end(),
                           [](ForcingMode m) { return m != ForcingMode::NONE; });
    };
    bool active = f.climate_evap_mode != ForcingMode::NONE;
#define ACTIVE(c) active = active || any(f.c##_mode);
    RESTORED_FORCING(ACTIVE)
#undef ACTIVE
    return active;
}

/** Whether a saved channel has the live channel's length, known modes and finite values. */
template <class Modes, class Values, class Persist>
bool forcingChannelValid(const Modes& modes, const Values& values, const Persist& persist,
                         std::size_t n) {
    if (modes.size() != n || values.size() != n || persist.size() != n)
        return false;
    for (std::size_t i = 0; i < n; ++i) {
        const int m = static_cast<int>(modes[i]), k = static_cast<int>(persist[i]);
        if (m < 0 || m > 2 || k < 0 || k > 1 || !std::isfinite(values[i]))
            return false;
    }
    return true;
}
} // namespace

struct SWMMEngine::RestartState {
    SimulationContext::MassBalance balance;
    SimulationContext::RoutingStepStats stats;
    SimulationContext::NegativeSourceStats negsrc;
    std::array<SimulationContext::MaxStats, 4 * SimulationContext::MAX_STATS> tops;
    climate::ClimateState climate;
    exfil::ExfilSoA exfil;
    AvgAccumulator avg;
    runoff::RunoffSolver runoff;
    lid::LIDSolver lid;
    SubcatchData subcatch;
    GageData gages;
    LidUsageStore lid_usage;
    double runoff_interp;
    std::unique_ptr<SimulationContext> snow_context;
    snow::SnowSolver snow;
    HeatState heat;
    BedZoneState bed;
    bool heat_profile = false;
    bool layer_profile = false;
    LidLayerSpeciesState lid_layers;
    bool rk2_profile = false;
    bool reaction_profile = false;
    ReactionData reaction;
    std::string ard_bytes, lard_bytes;
    bool ard_attempted = false;
    std::unique_ptr<transport::ArdEngine> prepared_ard;
    std::unique_ptr<lard::LagrangianSolver> prepared_lard;
    std::vector<double> snow_rain, snow_snow;
    // Frozen-ground slab state; carried only when the model has a [FROZEN_GROUND] section.
    bool frost_profile = false;
    std::vector<double> frost_enthalpy, frost_initial, frost_surface, frost_deep, frost_water;
    std::array<double, 6> boundary;
    // Runtime forcing of the restored channels; carried only when one holds a forcing.
    bool forcing_profile = false;
    ForcingData forcing;
    double controls_remaining;
    std::vector<TableCursor> cursors;
    std::vector<controls::ControlEngine::PendingAction> pending;
    std::vector<int> slots;
    int action_count;
    std::array<double, 6> control_scratch;
    std::vector<controls::PIDState> pid;
    std::vector<double> orifice_area, weir_area;
#ifdef OPENSWMM_HAS_2D
    bool spatial = false;
    std::array<double, 6> source_totals{};
#endif
#define DECL(v) decltype(SWMMEngine::v) v;
    ENGINE(DECL)
    RUNOFF_ENGINE(DECL)
#undef DECL
    /**
     * @brief Copy the engine-owned restart inventories into an independent staging object.
     *
     * Captures clocks, source totals, runoff/LID/gage/climate/control/diagnostic state and active
     * heat/reaction/snow profiles. Reaction solver payloads and optional snow context may
     * allocate/copy; failure leaves the engine unchanged. Does not itself qualify the model, serialize
     * outputs or snapshot every coupled participant; outer checkpoint orchestration supplies those
     * stages.
     *
     * @param[in] e Borrowed qualified initialized/running engine with aligned solver/context state;
     *     caller holds exclusive session access.
     */
    explicit RestartState(const SWMMEngine& e)
        : balance(e.ctx_.mass_balance), stats(e.ctx_.routing_stats), negsrc(e.ctx_.negsrc),
          climate(e.ctx_.climate_state), exfil(e.exfil_.state()), avg(e.avg_), runoff(e.runoff_),
          lid(e.lid_.waterTrial()), subcatch(e.ctx_.subcatches), gages(e.ctx_.gages),
          lid_usage(e.ctx_.lid_usage), runoff_interp(e.ctx_.runoff_interp_f),
          boundary{e.ctx_.current_time,   e.ctx_.current_date,   e.ctx_.elapsed_ms,
                   e.ctx_.old_elapsed_ms, e.ctx_.next_report_ms, e.ctx_.climate_state.evap_rate},
          controls_remaining(e.ctx_.dt_controls_remaining), pending(e.controls_.pending_actions_),
          slots(e.controls_.action_slots_), action_count(e.controls_.last_action_count_),
          control_scratch{e.controls_.control_value_, e.controls_.set_point_,
                          e.controls_.eval_date_,     e.controls_.cur_date_,
                          e.controls_.cur_time_,      e.controls_.elapsed_days_},
          pid(e.controls_.pid_states_), orifice_area(e.hydstruct_.orifices_.surf_area),
          weir_area(e.hydstruct_.weirs_.surf_area) {
#define COPY(v) v = e.v;
        ENGINE(COPY)
        RUNOFF_ENGINE(COPY)
#undef COPY
        heat_profile = e.ctx_.options.heat_transport;
        layer_profile = heat_profile || e.ctx_.options.water_age;
        if (layer_profile)
            lid_layers = e.ctx_.lid_layer_state;
#ifdef OPENSWMM_HAS_2D
        rk2_profile = e.surface_router_.standaloneRk2Checkpointing();
#endif
        reaction_profile = e.ctx_.reactions.configured;
        if (reaction_profile) {
            reaction = e.ctx_.reactions;
            ard_attempted = e.ard_init_attempted_;
            ard_bytes = e.ard_.checkpointState();
            lard_bytes = e.lard_.checkpointState();
        }
        if (heat_profile) {
            heat = e.ctx_.heat_state;
            bed = e.ctx_.bed_state;
        }
#ifdef OPENSWMM_HAS_2D
        spatial = bool(e.source_delivery_);
        source_totals = e.source_totals_;
#endif
        if (std::any_of(e.ctx_.subcatches.snowpack.begin(), e.ctx_.subcatches.snowpack.end(),
                        [](int p) { return p >= 0; })) {
            snow_context = std::make_unique<SimulationContext>(e.ctx_);
            snow = e.snow_;
            snow_rain = e.snow_rain_;
            snow_snow = e.snow_snow_;
        }
        forcing_profile = restoredForcingActive(e.ctx_.forcing);
        if (forcing_profile)
            forcing = e.ctx_.forcing;
        frost_profile = e.ctx_.frozen_ground.enabled();
        if (frost_profile) {
            const auto& f = e.ctx_.frozen_ground;
            frost_enthalpy = f.enthalpy;
            frost_initial = f.initial_j;
            frost_surface = f.surface_j;
            frost_deep = f.deep_j;
            frost_water = f.water_j;
        }
        int at = 0;
        for (const auto* row : {e.ctx_.max_courant_crit, e.ctx_.max_flow_turns,
                                e.ctx_.max_non_converged, e.ctx_.max_mass_bal_errs})
            for (int i = 0; i < SimulationContext::MAX_STATS; ++i)
                tops[at++] = row[i];
        for (const auto& t : e.ctx_.tables.tables)
            cursors.push_back(t.cursor);
    }
    /**
     * @brief Archive the staged engine restart inventories in their fixed native field order.
     *
     * Conditional heat/reaction/spatial fields follow the staging profiles chosen from the target
     * model. Nested runoff/LID/snow archives participate. No whole-stage rollback or final
     * compatibility validation on read; caller invokes validate and coupled/source validation before
     * install. Values retain native engine units and clocks (seconds, milliseconds and OADate as
     * defined by fields).
     *
     * @param[in,out] a State archive; write emits staging values, read replaces them incrementally.
     */
    void archive(Archive& a) {
        fields(a, boundary, controls_remaining);
#define F(v) field(a, v);
        ENGINE(F)
#undef F
#define F(v) stateField(a, balance.v);
        BALANCE(F)
#undef F
#define F(v) field(a, stats.v);
        STATS(F)
#undef F
        fields(a, negsrc.clamp_events, negsrc.shortfall_mass, negsrc.age_clamp_events,
               negsrc.first_node, negsrc.first_clamp_recorded, negsrc.api_warned);
        for (auto& x : tops)
            fields(a, x.obj_type, x.index, x.value);
        climateState(a, climate);
        if (rk2_profile) {
            std::string profile = "managed RK2 native radiation state v1";
            a(profile);
            require(profile == "managed RK2 native radiation state v1",
                    "Unsupported managed RK2 radiation record.");
            auto& r = climate.radiation;
            a(r.shortwave, r.longwave, r.cosine, r.horizontal, r.transmittance, r.cloud,
              r.temperature, r.humidity, r.wind, r.pressure, r.declination, r.hour_angle,
              r.latitude, r.date, r.seconds, r.shortwave_source, r.longwave_source,
              r.shared_heat_forcing);
        }
        a.sequence(cursors, [&](auto& c) { a(c.index, c.direction); }, true);
        a.sequence(exfil.btm_ga, [&](auto& g) { greenAmpt(a, g); }, true);
        a.sequence(exfil.bank_ga, [&](auto& g) { greenAmpt(a, g); }, true);
        fields(a, avg.n_steps);
        a.fixed(avg.node_depth, avg.node_head, avg.node_volume, avg.node_lat_inflow,
                avg.node_total_inflow, avg.node_overflow, avg.link_flow, avg.link_depth,
                avg.link_velocity, avg.link_volume, avg.link_capacity);
        for (const auto* row :
             {&avg.node_depth, &avg.node_head, &avg.node_volume, &avg.node_lat_inflow,
              &avg.node_total_inflow, &avg.node_overflow, &avg.link_flow, &avg.link_depth,
              &avg.link_velocity, &avg.link_volume, &avg.link_capacity})
            finite(*row);
        a.sequence(pending, [&](auto& p) {
            fields(a, p.link_idx, p.value, p.priority, p.rule_idx, p.type);
        });
        fields(a, slots, action_count, control_scratch);
        std::string marker = "engine runoff/rainfall boundary v4";
        a(marker);
        require(marker == "engine runoff/rainfall boundary v4", "Invalid engine hydrology record.");
        std::string water, units;
        if (!a.reading()) {
            Archive r, l;
            runoff.checkpoint(r, false);
            lid.checkpoint(l, false, true);
            water = r.bytes();
            units = l.bytes();
        }
        a(water, units);
        if (a.reading()) {
            Archive r(std::move(water)), l(std::move(units));
            runoff.checkpoint(r, false);
            r.finish();
            lid.checkpoint(l, false, true);
            l.finish();
        }
#define F(v) stateField(a, subcatch.v);
        SUBCATCH_WATER(F)
#undef F
#define F(v) stateField(a, gages.v);
        GAGE_WATER(F)
#undef F
#define F(v) stateField(a, lid_usage.v);
        LID_USAGE_WATER(F)
#undef F
        field(a, runoff_interp);
        if (snow_context) {
            auto bytes = a.reading() ? std::string{}
                                     : surface::saveSnowCheckpoint(*snow_context, snow.state());
            a(bytes);
            if (a.reading()) {
                auto error = surface::restoreSnowCheckpoint(*snow_context, snow.state(), bytes);
                require(error.empty(), error.c_str());
            }
            a(snow_rain, snow_snow);
        }
        if (frost_profile) {
            std::string profile = "frozen ground slab state v1";
            a(profile);
            require(profile == "frozen ground slab state v1", "Unsupported frozen-ground record.");
            a(frost_enthalpy, frost_initial, frost_surface, frost_deep, frost_water);
        }
#define F(v) a(v);
        RUNOFF_ENGINE(F)
#undef F
        if (heat_profile) {
            // Thermal sessions may materialize control and structure state
            // after the target's initial boundary. Preserve its accepted
            // runtime shape and validate it against the compiled model below.
            a.sequence(pid, [&](auto& p) { fields(a, p.setpoint, p.e1, p.e2); });
            a(orifice_area, weir_area);
        } else {
            // Preserve the established water-only checkpoint layout.
            a.sequence(pid, [&](auto& p) { fields(a, p.setpoint, p.e1, p.e2); }, true);
            a.fixed(orifice_area, weir_area);
        }
        finite(orifice_area);
        finite(weir_area);
        if (heat_profile) {
            bool thermal = true;
            a(thermal);
            require(thermal, "Engine checkpoint thermal profile differs.");
            heatState(a, heat);
            bedZoneState(a, bed);
        }
        if (layer_profile)
            a(lid_layers.n_units, lid_layers.n_species, lid_layers.group_offset, lid_layers.value,
              lid_layers.vol_prev, lid_layers.drain_value, lid_layers.inflow_value);
        if (reaction_profile) {
            detail::reactionState(a, reaction);
            a(ard_attempted, ard_bytes, lard_bytes);
            a(subcatch.sweep_last_swept, subcatch.sweep_now, subcatch.sweep_last_date);
        }
#ifdef OPENSWMM_HAS_2D
        if (spatial)
            fields(a, source_totals);
#endif
        if (forcing_profile) {
            std::string marker = "engine runtime forcing v1";
            a(marker);
            require(marker == "engine runtime forcing v1",
                    "Unsupported engine runtime forcing record.");
#define CHANNEL(c) a(forcing.c##_mode, forcing.c##_value, forcing.c##_persist);
            RESTORED_FORCING(CHANNEL)
#undef CHANNEL
            a(forcing.climate_evap_mode, forcing.climate_evap_value, forcing.climate_evap_persist);
        }
    }
    /**
     * @brief Validate staged engine inventories against a matching initialized model.
     *
     * Throws on failed require checks for routing/runoff/report/event/control clocks, climate identity,
     * heat/reaction/LID/snow/state shapes, finite/range constraints and compiled action references.
     * Does not install into e or replace the archive/model fingerprint checks. Source participant
     * continuity is validated separately by validateSource; callers preserve staged and target
     * invariants through installation.
     *
     * @param[in] e Borrowed target engine defining expected counts, compiled controls, geometry and
     *     profile configuration.
     */
    void validate(const SWMMEngine& e) const {
        if (forcing_profile) {
            const auto& live = e.ctx_.forcing;
#define SHAPE(c)                                                                                   \
    require(forcingChannelValid(forcing.c##_mode, forcing.c##_value, forcing.c##_persist,          \
                                live.c##_mode.size()),                                             \
            "Engine checkpoint runtime forcing " #c " differs from the model.");
            RESTORED_FORCING(SHAPE)
#undef SHAPE
            const std::array<ForcingMode, 1> mode{forcing.climate_evap_mode};
            const std::array<double, 1> value{forcing.climate_evap_value};
            const std::array<ForcingPersist, 1> persist{forcing.climate_evap_persist};
            require(forcingChannelValid(mode, value, persist, 1),
                    "Engine checkpoint runtime forcing climate_evap is invalid.");
        }
        const double time = boundary[0], elapsed = boundary[2],
                     duration = e.ctx_.options.totalDurationMs();
        require(time >= 0 && elapsed >= 0 && elapsed <= duration &&
                    std::abs(1000 * time - elapsed) <= 1.e-7 * std::max(1., elapsed),
                "Engine checkpoint routing clocks differ.");
        require(old_runoff_time_ >= 0 && new_runoff_time_ >= old_runoff_time_ &&
                    old_runoff_ms_ >= 0 && new_runoff_ms_ >= old_runoff_ms_ &&
                    new_runoff_ms_ >= elapsed && new_runoff_ms_ <= duration &&
                    prev_runoff_step_sec_ >= 0 &&
                    std::abs(1000 * new_runoff_time_ - new_runoff_ms_) <=
                        1.e-7 * std::max(1., new_runoff_ms_),
                "Invalid engine runoff interpolation clocks.");
        require(next_event_ >= 0 && next_event_ <= static_cast<int>(e.ctx_.events.size()),
                "Invalid engine event position.");
        require(new_rule_time_ms_ >= 0 && new_rule_time_ms_ <= elapsed + 1 &&
                    controls_remaining >= 0,
                "Invalid engine rule scheduling clock.");
        require(climate.evap_rate == boundary[5] && climate.evap_rate >= 0 &&
                    climate.temp_ma.front >= 0 && climate.temp_ma.front < 7 &&
                    climate.temp_ma.count >= 0 && climate.temp_ma.count <= 7,
                "Invalid engine climate checkpoint.");
        require(climateModel(climate) == climateModel(e.ctx_.climate_state),
                "Engine climate parameters differ.");
        require(heat_profile == e.ctx_.options.heat_transport,
                "Engine thermal checkpoint profile differs.");
        if (rk2_profile) {
            const auto& r = climate.radiation;
            for (double value : {r.shortwave, r.longwave, r.cosine, r.horizontal, r.transmittance,
                                 r.cloud, r.temperature, r.humidity, r.wind, r.pressure,
                                 r.declination, r.hour_angle, r.latitude, r.date, r.seconds})
                require(std::isfinite(value), "Nonfinite managed RK2 radiation state.");
            require(int(r.shortwave_source) >= 0 && int(r.shortwave_source) <= 3 &&
                        int(r.longwave_source) >= 0 && int(r.longwave_source) <= 3,
                    "Invalid managed RK2 radiation provenance.");
        }
        if (reaction_profile) {
            detail::validateReactionState(reaction, e.ctx_);
            require(subcatch.sweep_last_swept.size() == e.ctx_.subcatches.sweep_last_swept.size(),
                    "Reaction sweeping-clock shape differs.");
            finite(subcatch.sweep_last_swept);
            finite(subcatch.sweep_last_date);
        }
        if (layer_profile) {
            const auto offsets = transport::buildOffsets(e.lid_);
            const int units = offsets.empty() ? 0 : offsets.back();
            require(
                lid_layers.n_units == units &&
                    (units == 0 || (lid_layers.n_species == static_cast<int>(LidSpecies::COUNT_) &&
                                    lid_layers.group_offset == offsets)),
                "Engine LID-layer checkpoint layout differs.");
            const auto rows = std::size_t(lid_layers.n_units) * LidLayerSpeciesState::kLayerCount;
            const auto scalars =
                std::size_t(lid_layers.n_units) * std::size_t(lid_layers.n_species);
            require(lid_layers.value.size() == rows * lid_layers.n_species &&
                        lid_layers.vol_prev.size() == rows &&
                        lid_layers.drain_value.size() == scalars &&
                        lid_layers.inflow_value.size() == scalars,
                    "Engine LID-layer checkpoint shape differs.");
            finite(lid_layers.value);
            finite(lid_layers.vol_prev);
            finite(lid_layers.drain_value);
            finite(lid_layers.inflow_value);
            for (double water : lid_layers.vol_prev)
                require(water >= 0, "Negative LID-layer checkpoint water.");
        }
        if (heat_profile) {
            const auto same_size = [&](const auto& saved, std::size_t model, const char* message) {
                require(saved.size() == model || (boundary[0] == 0 && saved.empty()), message);
            };
            require(heat.mesh_contact_link == e.ctx_.heat_state.mesh_contact_link,
                    "Engine thermal checkpoint mesh-contact ownership differs.");
            const auto nn = std::size_t(e.ctx_.n_nodes()), nl = std::size_t(e.ctx_.n_links()),
                       ns = std::size_t(e.ctx_.n_subcatches());
            same_size(heat.node_temp_vol_in, nn, "Engine node heat receipt shape differs.");
            same_size(heat.node_lid_drain_temp_vol_in, nn,
                      "Engine LID heat receipt shape differs.");
            same_size(heat.node_temp, nn, "Engine node temperature shape differs.");
            same_size(heat.link_temp, nl, "Engine link temperature shape differs.");
            same_size(heat.subarea_temp, ns * std::size_t(HeatState::kNSubArea),
                      "Engine subarea temperature shape differs.");
            same_size(heat.subarea_vol_prev, ns * std::size_t(HeatState::kNSubArea),
                      "Engine subarea heat-volume shape differs.");
            same_size(heat.subcatch_runoff_temp, ns, "Engine runoff temperature shape differs.");
            same_size(heat.subcatch_runon_temp_vol_in, ns,
                      "Engine runon heat receipt shape differs.");
            same_size(heat.subcatch_runon_temp_rate, ns, "Engine runon heat-rate shape differs.");
            same_size(heat.subcatch_outfall_temp_vol, ns,
                      "Engine outfall heat receipt shape differs.");
            same_size(heat.subcatch_lid_drain_temp_cfs, ns,
                      "Engine LID heat receipt shape differs.");
            require(std::isfinite(heat.shortwave_now) && std::isfinite(heat.cloud_now) &&
                        heat.cloud_now >= 0 && heat.cloud_now <= 1,
                    "Invalid engine thermal forcing state.");
            for (const auto* row :
                 {&heat.node_temp_vol_in, &heat.node_lid_drain_temp_vol_in, &heat.node_temp,
                  &heat.link_temp, &heat.subarea_temp, &heat.subarea_vol_prev,
                  &heat.subcatch_runoff_temp, &heat.subcatch_runon_temp_vol_in,
                  &heat.subcatch_runon_temp_rate, &heat.subcatch_outfall_temp_vol,
                  &heat.subcatch_lid_drain_temp_cfs})
                finite(*row);
            for (auto owned : heat.mesh_contact_link)
                require(owned <= 1, "Invalid engine thermal contact ownership flag.");
            const auto& expected_bed = e.ctx_.bed_state;
            require(bed.n_species == expected_bed.n_species &&
                        bed.cell_n_species == expected_bed.cell_n_species &&
                        (bed.link_temp.size() == expected_bed.link_temp.size() ||
                         (expected_bed.link_temp.empty() &&
                          bed.link_temp.size() == std::size_t(e.ctx_.n_links()))) &&
                        (bed.cell_temp.size() == expected_bed.cell_temp.size() ||
                         expected_bed.cell_temp.empty()) &&
                        bed.link_conc.size() == bed.link_temp.size() * std::size_t(bed.n_species) &&
                        bed.cell_conc.size() ==
                            bed.cell_temp.size() * std::size_t(bed.cell_n_species),
                    "Engine bed checkpoint array shape differs.");
            for (const auto* row : {&bed.link_temp, &bed.link_conc, &bed.cell_temp, &bed.cell_conc})
                finite(*row);
            for (double mass : bed.link_conc)
                require(mass >= 0, "Negative engine bed species inventory.");
            for (double mass : bed.cell_conc)
                require(mass >= 0, "Negative engine bed-cell species inventory.");
        }
        require(avg.n_steps >= 0 && stats.n_steps >= 0 && stats.report_steps >= 0 &&
                    stats.n_non_converged >= 0 && stats.sum_step >= 0 && stats.report_time >= 0 &&
                    stats.steady_time >= 0 && stats.sum_iterations >= 0 &&
                    (stats.n_steps == 0 || stats.sum_iterations > 0) &&
                    stats.lstep_mode == e.ctx_.routing_stats.lstep_mode,
                "Invalid engine routing statistics.");
        for (long count : stats.step_counts)
            require(count >= 0, "Invalid engine step histogram.");
        require(negsrc.clamp_events >= 0 && negsrc.age_clamp_events >= 0 &&
                    negsrc.shortfall_mass >= 0,
                "Invalid engine source diagnostic.");
        require(balance.routing_init_storage >= 0 && balance.routing_final_storage >= 0,
                "Negative engine continuity storage.");
        require(balance.routing_init_storage == e.ctx_.mass_balance.routing_init_storage,
                "Engine initial continuity storage differs.");
        require(lid_drain_q_interp_.empty() ||
                    lid_drain_q_interp_.size() == std::size_t(e.ctx_.n_nodes()),
                "Invalid engine LID-drain interpolation shape.");
        for (double q : lid_drain_q_interp_)
            require(q >= 0, "Negative engine LID drain interpolation.");
        runoff.validateCheckpoint(e.runoff_);
        lid.validateCheckpoint(e.lid_, std::size_t(e.ctx_.n_subcatches()));
        require(runoff_interp >= 0 && runoff_interp <= 1 && std::isfinite(runoff_interp),
                "Invalid engine runoff interpolation.");
        const auto ns = std::size_t(e.ctx_.n_subcatches());
        if (frost_profile)
            for (const auto* row :
                 {&frost_enthalpy, &frost_initial, &frost_surface, &frost_deep, &frost_water}) {
                require(row->size() == ns, "Invalid frozen-ground state shape.");
                finite(*row);
            }
        if (snow_context) {
            for (const auto* row : {&snow_rain, &snow_snow}) {
                require(row->empty() || row->size() == ns, "Invalid snow forcing buffer shape.");
                for (double v : *row)
                    require(std::isfinite(v) && v >= 0, "Invalid snow forcing buffer.");
            }
            const auto& state = snow.state();
            for (std::size_t sc = 0; sc < ns; ++sc) {
                if (!state.enabled[sc])
                    continue;
                double water = 0;
                for (int k = 0; k < 3; ++k) {
                    const auto i = sc * 3 + k;
                    water += state.wsnow[i] * state.fArea[i];
                }
                require(std::abs(water - subcatch.snow_depth[sc]) <= 1e-10,
                        "Snow and subcatchment checkpoint inventories differ.");
            }
        }
        for (const auto* row :
             {&wet_q_interp_, &gw_q_interp_, &lid_vlidin_vol_, &lid_qsurf_cfs_, &old_gw_rate_}) {
            require(row->empty() || row->size() == ns, "Invalid engine runoff buffer shape.");
            for (double v : *row)
                require(std::isfinite(v) && v >= 0, "Invalid engine runoff interpolation water.");
        }
        require(gw_q_node_.empty() || gw_q_node_.size() == ns,
                "Invalid engine groundwater receiver shape.");
        for (int node : gw_q_node_)
            require(node == -1, "Unqualified engine groundwater receiver.");
        for (const auto* row : {&gw_q_interp_, &old_gw_rate_})
            for (double v : *row)
                require(v == 0, "Unqualified engine groundwater flow.");
        std::size_t max_units = 0;
        for (int n : e.ctx_.lid_usage.number)
            max_units += std::size_t(n);
        require(lid_drain_q_units_.size() <= max_units, "Invalid engine LID drain unit count.");
        for (const auto& [node, q] : lid_drain_q_units_)
            require(node >= 0 && node < e.ctx_.n_nodes() && std::isfinite(q) && q >= 0,
                    "Invalid engine LID drain receiver/flow.");
        for (const auto* row : {&subcatch.runoff,
                                &subcatch.rainfall,
                                &subcatch.evap_loss,
                                &subcatch.infil_loss,
                                &subcatch.ponded_depth,
                                &subcatch.old_ponded_depth,
                                &subcatch.old_runoff,
                                &subcatch.lid_drain_flow,
                                &subcatch.old_lid_drain_flow,
                                &subcatch.runon_inflow,
                                &subcatch.old_runon_inflow,
                                &subcatch.runon_rate,
                                &subcatch.outfall_runon_vol,
                                &subcatch.lid_return_to_perv_cfs,
                                &subcatch.lid_drain_runon_cfs,
                                &subcatch.stat_precip_vol,
                                &subcatch.stat_evap_vol,
                                &subcatch.stat_infil_vol,
                                &subcatch.stat_imperv_vol,
                                &subcatch.stat_perv_vol,
                                &subcatch.stat_runoff_vol,
                                &subcatch.stat_max_runoff})
            for (double v : *row)
                require(v >= 0, "Negative engine subcatchment water.");
        for (const auto* row : {&gages.rainfall, &gages.next_rainfall, &gages.st_rain,
                                &gages.past_rain, &gages.past_rain_accum, &gages.cumul_rain_accum})
            for (double v : *row)
                require(v >= 0, "Negative engine rainfall history.");
        for (double v : gages.past_rain_interval)
            require(v >= 0 && v <= 3600 && std::floor(v) == v,
                    "Invalid rainfall partial-hour duration.");
        for (std::size_t i = 0; i < gages.st_cur.size(); ++i) {
            auto count = e.ctx_.tables.tables[gages.ts_index[i]].size();
            require(gages.st_cur[i] >= -2 &&
                        (gages.st_cur[i] < 0 || std::size_t(gages.st_cur[i]) < count) &&
                        gages.st_next[i] >= -1 &&
                        (gages.st_next[i] < 0 || std::size_t(gages.st_next[i]) < count) &&
                        gages.st_init[i] <= 1 && gages.st_used[i] <= 1 &&
                        gages.api_rainfall[i] == -1 &&
                        (!gages.st_init[i] ||
                         bool(gages.st_used[i]) == gage::gageIsUsed(e.ctx_, int(i))) &&
                        (gages.st_init[i] || (gages.st_cur[i] == -2 && gages.st_next[i] == -1 &&
                                              gages.st_used[i] == 0)) &&
                        (gages.st_next[i] < 0 || gages.st_next[i] > gages.st_cur[i]),
                    "Invalid engine rainfall cursor/override.");
        }
        if (time > 0 && ns > 0) {
            require(wet_q_interp_.size() == ns && gw_q_interp_.size() == ns &&
                        old_gw_rate_.size() == ns && gw_q_node_.size() == ns,
                    "Missing engine runoff interpolation state.");
            for (std::size_t i = 0; i < ns; ++i) {
                const int out = subcatch.outlet_node[i];
                const double q = subcatch.area[i] > 0 && out >= 0 && out < e.ctx_.n_nodes()
                                     ? (1 - runoff_interp) * subcatch.old_runoff[i] +
                                           runoff_interp * subcatch.runoff[i]
                                     : 0;
                require(wet_q_interp_[i] == q,
                        "Engine runoff interpolation differs from staged water.");
            }
            std::vector<std::pair<int, double>> drains;
            std::vector<double> totals(e.ctx_.n_nodes(), 0);
            for (const auto& [type, u] : lid.usageOrder()) {
                const auto& g = lid.group(type);
                const int sc = g.subcatch_idx[u];
                if (sc < 0 || std::size_t(sc) >= ns || e.ownsSpatialSource(sc) ||
                    subcatch.area[sc] <= 0 || subcatch.total_lid_area_ft2[sc] <= 0)
                    continue;
                int node = g.drain_node[u];
                const int dsc = g.drain_subcatch[u];
                if (node < 0 && (dsc < 0 || dsc == sc))
                    node = subcatch.outlet_node[sc];
                if (node < 0 || node >= e.ctx_.n_nodes())
                    continue;
                const double q = (1 - runoff_interp) * (g.old_drain_flow[u] * g.area[u]) +
                                 runoff_interp * (g.drain_flow[u] * g.area[u]);
                drains.emplace_back(node, q);
                totals[node] += q;
            }
            require(drains == lid_drain_q_units_ && totals == lid_drain_q_interp_,
                    "Engine ordered LID drain interpolation differs.");
        }
        require(balance.runoff_init_store == e.ctx_.mass_balance.runoff_init_store,
                "Engine initial runoff storage differs.");
        if (time > 0) {
            const auto& s = runoff.soa();
            double stored = 0;
            for (std::size_t i = 0; i < ns; ++i)
                if (!e.ownsSpatialSource(int(i)))
                    stored += (s.depth_imperv0[i] * s.frac_imperv0[i] +
                               s.depth_imperv1[i] * s.frac_imperv1[i] +
                               s.depth_perv[i] * (1 - s.imperv_pct[i])) *
                              s.area[i];
            stored += lid.storedVolume(e.ordinarySourceOwners());
            require(std::isfinite(stored) &&
                        (spatialProfile(e) || std::abs(stored - balance.runoff_final_store) <=
                                                  1e-10 * std::max(1., std::abs(stored))),
                    "Engine runoff final storage differs from staged water.");
        }
        for (std::size_t i = 0; i < cursors.size(); ++i)
            require(cursors[i].index >= 0 &&
                        cursors[i].index < static_cast<int>(std::max(
                                               std::size_t(1), e.ctx_.tables.tables[i].size())) &&
                        (cursors[i].direction == 1 || cursors[i].direction == -1),
                    "Invalid engine table cursor.");
        for (std::size_t i = 0; i < exfil.btm_ga.size(); ++i) {
            checkGreenAmpt(exfil.btm_ga[i], e.exfil_.state().btm_ga[i]);
            checkGreenAmpt(exfil.bank_ga[i], e.exfil_.state().bank_ga[i]);
        }
        std::size_t actions = 0;
        for (const auto& r : e.controls_.rules_)
            actions += r.then_actions.size() + r.else_actions.size();
        require(action_count >= 0 && action_count <= e.ctx_.n_links() && pending.size() <= actions,
                "Invalid engine control action count.");
        if (heat_profile) {
            std::size_t expected_pid_count = 0;
            for (const auto& rule : e.controls_.rules_)
                for (const auto* list : {&rule.then_actions, &rule.else_actions})
                    for (const auto& action : *list)
                        if (action.type == controls::ActionType::PID) {
                            require(action.pid_idx >= 0, "Invalid compiled PID action index.");
                            expected_pid_count =
                                std::max(expected_pid_count, std::size_t(action.pid_idx) + 1);
                        }
            require(pid.size() == expected_pid_count,
                    "Engine PID state shape differs from compiled actions.");
            for (std::size_t i = 0; i < pid.size(); ++i)
                require(pid[i].action_idx == static_cast<int>(i) && std::isfinite(pid[i].kp) &&
                            std::isfinite(pid[i].ki) && std::isfinite(pid[i].kd) &&
                            std::isfinite(pid[i].setpoint) && std::isfinite(pid[i].e1) &&
                            std::isfinite(pid[i].e2),
                        "Invalid engine PID state.");
        }
        for (const auto& p : pending)
            require(p.link_idx >= 0 && p.link_idx < e.ctx_.n_links() && p.rule_idx >= 0 &&
                        p.rule_idx < static_cast<int>(e.controls_.rules_.size()) &&
                        p.type >= controls::ActionType::NUMERIC &&
                        p.type <= controls::ActionType::PID,
                    "Invalid engine pending control action.");
        require(slots.size() <= e.ctx_.links.setting.size(), "Invalid engine control slot shape.");
        for (int slot : slots)
            require(slot >= -1 && slot < static_cast<int>(pending.size()),
                    "Invalid engine control slot index.");
        for (const auto* row : {&orifice_area, &weir_area})
            for (double area : *row)
                require(area >= 0, "Negative engine structure surface area.");
        if (heat_profile)
            require(orifice_area.size() == std::size_t(e.hydstruct_.orifices_.count) &&
                        weir_area.size() == std::size_t(e.hydstruct_.weirs_.count),
                    "Engine structure surface-area shape differs.");
    }
    /**
     * @brief Test whether the engine has explicit spatial-source delivery ownership.
     *
     * Does not check surface activity, checkpoint readiness or stage lifetime.
     *
     * @param[in] e Borrowed engine whose source bridge attachment is inspected in a 2D build.
     * @return True when source_delivery_ exists in a 2D build; false otherwise, including every non-2D
     *     build.
     */
    static bool spatialProfile(const SWMMEngine& e) {
#ifdef OPENSWMM_HAS_2D
        return bool(e.source_delivery_);
#else
        return false;
#endif
    }
#ifdef OPENSWMM_HAS_2D
    /**
     * @brief Cross-check staged engine clocks/storage against completed spatial-source state.
     *
     * Throws on receiving/return clock mismatch, unequal/nonfinite/negative ledgers, final
     * runoff-storage discrepancy or ordinary transfers on exclusively spatial-owned catchments. Uses
     * internal volumes and seconds with explicit millisecond-clock comparisons. Does not mutate
     * participants or install state; model/state shapes must already be validated.
     *
     * @param[in] e Borrowed matching engine used for ownership, conversion and ledger calculations.
     * @param[in] source Borrowed restored source driver with valid source-owner state and receipts.
     * @param[in] bridge Borrowed restored delivery bridge with matching receiver clock and completed
     *     intervals.
     */
    void validateSource(const SWMMEngine& e, const runoff::SourceWaterDriver& source,
                        const runoff::SourceWaterDeliveryBridge& bridge) const {
        require(bridge.receiverEnd() == boundary[0], "Engine/source receiving clocks differ.");
        if (source.acceptsOutfallReturns())
            require(source.outfallReturnEnd() == boundary[0],
                    "Engine/source outfall receipt clocks differ.");
        require(source_totals == e.sourceTotals(source, bridge),
                "Engine/source completed ledgers differ.");
        for (double v : source_totals)
            require(std::isfinite(v) && v >= 0, "Invalid engine completed-source ledger.");
        const auto& s = runoff.soa();
        double stored = e.spatialSourceStorage(source) + lid.storedVolume(e.ordinarySourceOwners());
        for (int i = 0; i < e.ctx_.n_subcatches(); ++i)
            if (!e.ownsSpatialSource(i))
                stored += (s.depth_imperv0[i] * s.frac_imperv0[i] +
                           s.depth_imperv1[i] * s.frac_imperv1[i] +
                           s.depth_perv[i] * (1 - s.imperv_pct[i])) *
                          s.area[i];
        require(std::isfinite(stored) &&
                    std::abs(stored - balance.runoff_final_store) <= 1e-10 * std::max(1., stored),
                "Engine/source final runoff storage differs.");
        if (boundary[0] > 0)
            require(std::abs(bridge.lastStart() * 1000 - boundary[3]) <=
                        1e-7 * std::max(1., boundary[3]),
                    "Engine/source last receiving interval differs.");
        for (int i = 0; i < e.ctx_.n_subcatches(); ++i)
            if (e.ownsSpatialSource(i)) {
                require(subcatch.runoff[i] == 0 && subcatch.old_runoff[i] == 0 &&
                            subcatch.runon_inflow[i] == 0 && subcatch.runon_rate[i] == 0 &&
                            subcatch.outfall_runon_vol[i] == 0 &&
                            subcatch.lid_return_to_perv_cfs[i] == 0 &&
                            subcatch.lid_drain_runon_cfs[i] == 0 &&
                            subcatch.lid_drain_flow[i] == 0 && subcatch.old_lid_drain_flow[i] == 0,
                        "Owned catchment has duplicate ordinary transfers.");
            }
    }
#endif
    /**
     * @brief Consume validated staged inventories into the target engine without allocation.
     *
     * Moves owned water/heat/reaction/solver state, restores clocks/control/cursors/diagnostics,
     * invalidates cross-section cache generation and marks checkpoint_ready=true. Does not read files,
     * attach participants or perform rollback/validation. Assumes target table/cursor and solver shapes
     * match; moved staging members must not be reused as a second checkpoint installation. noexcept
     * relies on validated bounds and nothrow ownership transfers.
     *
     * @param[in,out] e Exclusive matching engine; caller has already checked all archive, model, source
     *     and output compatibility and prepared any reaction solvers.
     */
    void install(SWMMEngine& e) noexcept {
        static_assert(std::is_nothrow_move_assignable_v<SimulationContext::MassBalance> &&
                      std::is_nothrow_move_assignable_v<exfil::ExfilSoA> &&
                      std::is_nothrow_move_assignable_v<AvgAccumulator> &&
                      std::is_nothrow_move_assignable_v<runoff::RunoffSolver> &&
                      std::is_nothrow_move_assignable_v<lid::LIDSolver>);
#define COPY(v) e.v = std::move(v);
        ENGINE(COPY)
        RUNOFF_ENGINE(COPY)
#undef COPY
        // The forcing the saved run held, and none when it held none.
        if (forcing_profile) {
#define MOVE(c)                                                                                    \
    e.ctx_.forcing.c##_mode = std::move(forcing.c##_mode);                                         \
    e.ctx_.forcing.c##_value = std::move(forcing.c##_value);                                       \
    e.ctx_.forcing.c##_persist = std::move(forcing.c##_persist);
            RESTORED_FORCING(MOVE)
#undef MOVE
            e.ctx_.forcing.climate_evap_mode = forcing.climate_evap_mode;
            e.ctx_.forcing.climate_evap_value = forcing.climate_evap_value;
            e.ctx_.forcing.climate_evap_persist = forcing.climate_evap_persist;
        } else
            e.ctx_.forcing.clear_all();
        if (snow_context) {
            e.snow_ = std::move(snow);
            e.ctx_.snowpacks.runtime = std::move(snow_context->snowpacks.runtime);
            e.snow_rain_ = std::move(snow_rain);
            e.snow_snow_ = std::move(snow_snow);
        }
        if (frost_profile) {
            auto& f = e.ctx_.frozen_ground;
            f.enthalpy = std::move(frost_enthalpy);
            f.initial_j = std::move(frost_initial);
            f.surface_j = std::move(frost_surface);
            f.deep_j = std::move(frost_deep);
            f.water_j = std::move(frost_water);
            for (std::size_t i = 0; i < f.enthalpy.size(); ++i)
                if (f.active[i])
                    f.derive(i);
        }
        e.runoff_ = std::move(runoff);
        e.lid_ = std::move(lid);
        e.ctx_.runoff_interp_f = runoff_interp;
#define COPY(v) e.ctx_.subcatches.v = std::move(subcatch.v);
        SUBCATCH_WATER(COPY)
#undef COPY
#define COPY(v) e.ctx_.gages.v = std::move(gages.v);
        GAGE_WATER(COPY)
#undef COPY
#define COPY(v) e.ctx_.lid_usage.v = std::move(lid_usage.v);
        LID_USAGE_WATER(COPY)
#undef COPY
        e.ctx_.mass_balance = std::move(balance);
        e.ctx_.routing_stats = stats;
        e.ctx_.negsrc = negsrc;
        int at = 0;
        for (auto* row : {e.ctx_.max_courant_crit, e.ctx_.max_flow_turns, e.ctx_.max_non_converged,
                          e.ctx_.max_mass_bal_errs})
            for (int i = 0; i < SimulationContext::MAX_STATS; ++i)
                row[i] = tops[at++];
        e.ctx_.climate_state = climate;
        e.ctx_.dt_controls_remaining = controls_remaining;
        if (layer_profile)
            e.ctx_.lid_layer_state = std::move(lid_layers);
        if (heat_profile) {
            e.ctx_.heat_state = std::move(heat);
            e.ctx_.bed_state = std::move(bed);
        }
        if (reaction_profile) {
            e.ctx_.reactions = std::move(reaction);
            if (prepared_ard)
                e.ard_ = std::move(*prepared_ard);
            if (prepared_lard)
                e.lard_ = std::move(*prepared_lard);
            e.ard_init_attempted_ = ard_attempted;
            e.ctx_.subcatches.sweep_last_swept = std::move(subcatch.sweep_last_swept);
            e.ctx_.subcatches.sweep_now = std::move(subcatch.sweep_now);
            e.ctx_.subcatches.sweep_last_date = std::move(subcatch.sweep_last_date);
        }
        e.exfil_.state() = std::move(exfil);
        e.avg_ = std::move(avg);
        for (std::size_t i = 0; i < cursors.size(); ++i)
            e.ctx_.tables.tables[i].cursor = cursors[i];
        e.controls_.pending_actions_ = std::move(pending);
        e.controls_.action_slots_ = std::move(slots);
        e.controls_.last_action_count_ = action_count;
        e.controls_.control_value_ = control_scratch[0];
        e.controls_.set_point_ = control_scratch[1];
        e.controls_.eval_date_ = control_scratch[2];
        e.controls_.cur_date_ = control_scratch[3];
        e.controls_.cur_time_ = control_scratch[4];
        e.controls_.elapsed_days_ = control_scratch[5];
        e.controls_.pid_states_ = std::move(pid);
        e.hydstruct_.orifices_.surf_area = std::move(orifice_area);
        e.hydstruct_.weirs_.surf_area = std::move(weir_area);
#ifdef OPENSWMM_HAS_2D
        if (spatial)
            e.source_totals_ = source_totals;
#endif
        e.xsp_cache_gen_ = ~uint64_t(0);
        e.checkpoint_ready_ = true;
    }
};

void SWMMEngine::checkCheckpointProfile(bool attaching_surface) const {
#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_ || surface_router_.paired_water_checkpoint_) {
        if (live_passive_exchange_)
            checkLivePassiveExchange();
        if (surface_router_.paired_water_checkpoint_) {
            require(
                !split_ && !process_component_host_ && !runtime_water_driver_ &&
                    !runtime_pipeline_ && !source_delivery_ && !source_stage_ &&
                    !engine_source_stream_ && !engine_source_history_ && exchange_target_ < 0 &&
                    pending_hotstart_checkpoint_.empty() && ctx_.files.hotstart_saves.empty(),
                "Coupled water checkpoint excludes split, process, source and runtime owners and public hotstarts.");
            const auto error = surface_router_.coupledWaterProfile(ctx_, surface_router_.state_);
            require(error.empty(), error.c_str());
        }
        require(
            !save_results_ && !checkpoint_output_ && !checkpoint_surface_output_ &&
                !surface_output_plugin_,
            "Live checkpoint currently supports native physical state without output continuation.");
    }
#endif
    bool advancing_catchments = false;
#ifdef OPENSWMM_HAS_2D
    advancing_catchments =
        step_active_ && source_stage_ && source_stage_->runtimeCatchmentForcingEnabled();
#endif
    bool advancing_rk2 = false;
#ifdef OPENSWMM_HAS_2D
    advancing_rk2 = surface_router_.standaloneRk2Checkpointing();
#endif
    require(exchange_target_ < 0 || advancing_catchments || advancing_rk2,
            "Engine session checkpoint does not yet support runtime advance/coupling targets.");
    require(
        ctx_.state == EngineState::RUNNING && ctx_.error_code == 0 && do_routing_ &&
            checkpoint_output_ ==
                (save_results_ != 0 && !out_path_.empty()), // binary results written
        "Engine checkpoint requires a running qualified session with its prepared output mode.");
    if (checkpoint_output_)
        require(binary_output_plugin_ && binary_output_plugin_->checkpoint_fresh_ &&
                    binary_output_plugin_->out_file_ && ctx_.plugin_specs.empty() &&
                    plugins_.output_plugins().size() ==
#ifdef OPENSWMM_HAS_2D
                        (checkpoint_surface_output_ ? 2u : 1u) &&
#else
                        1u &&
#endif
                    std::find(plugins_.output_plugins().begin(), plugins_.output_plugins().end(),
                              binary_output_plugin_) != plugins_.output_plugins().end() &&
                    plugins_.input_plugins().size() == 1 &&
                    plugins_.state_io_plugins().size() == 1 &&
                    dynamic_cast<DefaultStateIOPlugin*>(plugins_.state_io_plugins().front()) &&
                    plugins_.report_plugins().size() == (rpt_path_.empty() ? 0u : 1u) &&
                    (rpt_path_.empty() ||
                     dynamic_cast<DefaultReportPlugin*>(plugins_.report_plugins().front())),
                "Binary output checkpoint supports only the built-in binary writer.");
    require(
        ctx_.rdii_assigns.count() == 0 && ctx_.files.rainfall_mode == FileMode::NONE &&
            ctx_.files.runoff_mode == FileMode::NONE && ctx_.files.rdii_mode == FileMode::NONE &&
            ctx_.files.inflows_path.empty() && ctx_.files.outflows_path.empty() &&
            !runoff_iface_file_ && detail::checkpointReactionComponents(ctx_),
        "Engine checkpoint does not recover RDII, interface files, providers or process components.");
    // Uncertainty sidecar (1D/2D ROMs, water-quality bands): its ensemble
    // state is not part of the checkpoint, so a resumed run would restart
    // every band from zero. Refuse rather than resume silently wrong.
    require(!rom1d_ && !wq_unc_active_
#ifdef OPENSWMM_HAS_2D
            && !surface_router_.rom()
#endif
            , "Engine checkpoint does not yet recover uncertainty-sidecar state "
              "([UNCERTAINTY], [2D_ROM], [SOFT_RAINGAGES]).");
#ifdef OPENSWMM_HAS_2D
    require(!ctx_.runtime_coupling_used || surface_router_.runtimeWaterCheckpointing(),
            "Engine checkpoint runtime providers require their initial mesh water profile.");
    if (runtime_water_driver_) {
        require(surface_router_.runtimeWaterCheckpointing() && surface_router_.common_stage_ &&
                    runtime_water_driver_->identity() ==
                        surface_router_.common_stage_->runtimeWaterIdentity() &&
                    !runtime_water_driver_->identity().empty() &&
                    runtime_water_driver_->identity().size() <= 4096,
                "Water driver requires its matching immutable mesh water identity.");
        const auto next = runtime_water_driver_->nextUpdateSeconds();
        require(std::isfinite(next) && (next == -1 || next >= ctx_.current_time),
                "Water driver cursor is behind the engine.");
    }
    if (surface_router_.isActive()) {
        if (surface_router_.options().rk2Stages())
            require(ctx_.snowpacks.config.met_file.empty() || !ctx_.snowpacks.meteorology.empty(),
                    "Managed RK2 requires its initialized immutable hourly meteorology cache.");
        require(ctx_.events.empty(),
                "Surface session checkpoint does not yet recover skipped routing events.");
        require(surface_router_.options_.output_file.empty() || checkpoint_surface_output_,
                "Surface session checkpoint requires its prepared mesh output mode.");
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        if (checkpoint_surface_output_)
            require(surface_output_plugin_ && surface_output_plugin_->checkpoint_fresh_ &&
                        ctx_.plugin_specs.empty() &&
                        plugins_.output_plugins().size() == (checkpoint_output_ ? 2u : 1u) &&
                        std::find(plugins_.output_plugins().begin(),
                                  plugins_.output_plugins().end(),
                                  surface_output_plugin_) != plugins_.output_plugins().end() &&
                        plugins_.input_plugins().size() == 1 &&
                        plugins_.state_io_plugins().size() == 1 &&
                        dynamic_cast<DefaultStateIOPlugin*>(plugins_.state_io_plugins().front()) &&
                        plugins_.report_plugins().size() == (rpt_path_.empty() ? 0u : 1u) &&
                        (rpt_path_.empty() ||
                         dynamic_cast<DefaultReportPlugin*>(plugins_.report_plugins().front())),
                    "Mesh output checkpoint supports only the built-in mesh writer.");
#else
        require(!checkpoint_surface_output_, "Mesh output checkpoint support is unavailable.");
#endif
        require(
            attaching_surface ||
                ((live_passive_exchange_ || surface_router_.paired_water_checkpoint_) &&
                 surface_router_.joint_hydraulic_ == &router_ &&
                 surface_router_.source_context_ == &ctx_) ||
                surface_router_.standaloneRk2Checkpointing() ||
                (surface_router_.joint_hydraulic_ == &router_ && surface_router_.common_stage_ &&
                 (surface_router_.common_stage_->meshOnly() ||
                  (source_delivery_ && source_stage_ == surface_router_.common_stage_))),
            "Surface session checkpoint requires its explicitly attached common stage and engine-owned hydraulic router.");
    } else
        require(!attaching_surface,
                "Surface checkpoint attachment requires an active surface router.");
#else
    (void)attaching_surface;
    require(!ctx_.runtime_coupling_used, "Engine checkpoint runtime providers are not qualified.");
#endif
    require(!callbacks_.on_progress && !callbacks_.on_warning && !callbacks_.on_step_begin &&
                !callbacks_.on_step_end,
            "Engine checkpoint does not recover external callbacks.");
    require(
        ctx_.options.temp_source <= 1 && ctx_.options.wind_type != 2 &&
            (ctx_.options.evap_type == 0 || ctx_.options.evap_type == 1) &&
            ctx_.options.temp_file.empty() && !ctx_.options.rpt_controls,
        "Engine checkpoint requires in-memory climate sources and no control-report continuation.");
    for (const auto& t : ctx_.tables.tables)
        require(!t.is_file_based && !t.file_handle,
                "Engine checkpoint cannot recover file-backed tables.");
    // Runtime forcing of the RESTORED_FORCING channels and climate evaporation is saved; the
    // others are refused by name until their restore is tested.
    const auto& f = ctx_.forcing;
    for (const auto& [row, message] :
         {std::pair{&f.node_temperature_mode,
                    "Engine checkpoint cannot recover runtime node temperature forcing."},
          std::pair{&f.node_age_mode, "Engine checkpoint cannot recover runtime node age forcing."},
          std::pair{&f.node_quality_mode,
                    "Engine checkpoint cannot recover runtime node quality forcing."},
          std::pair{&f.link_quality_mode,
                    "Engine checkpoint cannot recover runtime link quality forcing."},
          std::pair{&f.link_seepage_mode,
                    "Engine checkpoint cannot recover runtime link seepage forcing."},
          std::pair{&f.subcatch_snowfall_mode,
                    "Engine checkpoint cannot recover runtime subcatchment snowfall forcing."}})
        for (auto mode : *row)
            require(mode == ForcingMode::NONE, message);
    require(f.climate_temperature_mode == ForcingMode::NONE &&
                f.climate_wind_mode == ForcingMode::NONE,
            "Engine checkpoint cannot recover runtime climate temperature or wind forcing.");
    // Per-element air temperature, humidity, wind and shortwave forcing is no more recoverable:
    // without this a persistent one passed the check and was gone after a restore.
    for (const auto* channels : {f.elem_air_temp, f.elem_humidity, f.elem_wind, f.elem_shortwave})
        for (int kind = 0; kind < 2; ++kind)
            for (auto mode : channels[kind].mode)
                require(mode == ForcingMode::NONE,
                        "Engine checkpoint cannot recover runtime element climate forcing.");
    require(ctx_.n_subcatches() == 0 || ctx_.options.ignore_groundwater,
            "Runoff session checkpoint currently requires IGNORE_GROUNDWATER.");
    for (int aquifer : ctx_.subcatches.gw_aquifer)
        require(aquifer < 0, "Engine checkpoint does not recover assigned groundwater.");
    for (const auto& path : ctx_.lid_usage.rpt_file)
        require(path.empty(), "Engine checkpoint cannot append detailed LID reports.");
    require(gage_states_.size() == std::size_t(ctx_.n_gages()),
            "Engine rainfall state shape differs.");
    for (std::size_t i = 0; i < ctx_.gages.source.size(); ++i)
        require(ctx_.gages.source[i] == RainSource::TIMESERIES && ctx_.gages.ts_index[i] >= 0 &&
                    ctx_.gages.ts_index[i] < ctx_.n_tables() && ctx_.gages.file_path[i].empty() &&
                    ctx_.gages.rain_series[i].empty() && ctx_.gages.api_rainfall[i] == -1,
                "Engine checkpoint supports inline rainfall without API overrides.");
    for (const auto* row : {&gw_frac_perv_, &gw_perv_evap_, &gw_2d_recharge_vol_,
                            &gw_infil_with_2d_, &gw_infil_rate_})
        require(row->empty(), "Engine checkpoint has unqualified hydrology interpolation state.");
    require(lid_drain_q_interp_.empty() ||
                lid_drain_q_interp_.size() == std::size_t(ctx_.n_nodes()),
            "Engine checkpoint LID-drain shape differs.");
    require(router_.structures_ == &hydstruct_,
            "Engine checkpoint structure solver ownership differs.");
    if (ctx_.reactions.configured) {
        bool mesh_reactions = false;
#ifdef OPENSWMM_HAS_2D
        mesh_reactions = surface_router_.isActive() && ctx_.n_nodes() == 0 && ctx_.n_links() == 0 &&
                         ctx_.n_subcatches() == 0 && surface_router_.state().transport.n_msx > 0 &&
                         (twoD::CommonSourceStage::supportsMeshGroundQuality(
                              ctx_, surface_router_.state(), surface_router_.subsurface()) ||
                          (surface_router_.options().rk2Stages() &&
                           (attaching_surface || surface_router_.standaloneRk2Checkpointing())));
        require(
            !surface_router_.isActive() || mesh_reactions,
            "Reaction mesh checkpoints require the matched mesh-only ground quality profile without live network or catchment owners.");
#endif
        require(
            ctx_.ard_config.detailed_output_path.empty() &&
                (mesh_reactions || (!ctx_.options.water_age && !ctx_.options.heat_transport &&
                                    ctx_.reactions.subsurface_laws.empty())),
            "Reaction checkpoints require the qualified 1D profile or mesh-only ground-quality profile; other heat, age, subsurface and ARD detailed-output combinations remain guarded.");
    }
    if (ctx_.routing_stats.sum_iterations > 0)
        for (const auto& lid : ctx_.node_subtypes.storages.lid_state)
            require(lid.quality_old_water.size() == lid.cells.size(),
                    "Engine routed LID previous-water shape differs.");
    router_.checkCheckpointProfile(ctx_);
}
std::string SWMMEngine::checkpointModel() const {
    return continuationModel(-1.0, nullptr);
}
std::string
SWMMEngine::continuationModel(double record_time,
                              std::vector<std::pair<std::string, std::string>>* parts) const {
    // A negative record time is checkpointModel(): the whole identity, end date and all points.
    const bool cut = record_time >= 0.0;
    Archive a;
    auto o = ctx_.options;
    if (cut) {
        o.end_date = 0.0;
        o.total_duration_ms = 0.0;
    }
#define F(v) field(a, o.v);
    OPTIONS(F)
#undef F
    if (parts) {
        Archive part;
#define F(v) field(part, o.v);
        OPTIONS(F)
#undef F
        parts->emplace_back("its [OPTIONS]", part.bytes());
    }
    if (o.heat_transport) {
        auto heat = ctx_.heat_config;
        heatConfig(a, heat);
        auto mesh_contact_link = ctx_.heat_state.mesh_contact_link;
        a(mesh_contact_link);
    }
    detail::reactionModel(a, ctx_);
    detail::networkPollutantModel(a, ctx_);
    auto cm = climateModel(ctx_.climate_state);
    a(cm);
    auto ext = ctx_.ext_inflows;
    auto dwf = ctx_.dwf_inflows;
    auto pat = ctx_.patterns;
    auto rules = ctx_.control_rules.rule_text;
    auto events = ctx_.events;
    a(ext.node_idx, ext.node_name, ext.constituent, ext.ts_name, ext.inflow_type, ext.m_factor,
      ext.s_factor, ext.baseline, ext.pattern_name, dwf.node_idx, dwf.node_name, dwf.constituent,
      dwf.avg_value, dwf.pat1, dwf.pat2, dwf.pat3, dwf.pat4, pat.names, pat.types, pat.factors,
      rules);
    a.sequence(events, [&](auto& event) { fields(a, event.start, event.end); });
    auto ei = inflow_.ext_inflows_;
    auto di = inflow_.dwf_inflows_;
    auto patterns = inflow_.patterns_;
    a(ei.count, ei.node_idx, ei.ts_idx, ei.base_pat_idx, ei.baseline, ei.scale_factor,
      ei.conv_factor, ei.kind, ei.pollut_idx, di.count, di.node_idx, di.avg_value, di.pat_monthly,
      di.pat_daily, di.pat_hourly, di.pat_weekend, di.is_flow, di.pollut_idx, di.msx_idx);
    a.sequence(patterns, [&](auto& p) { fields(a, p.type, p.factors); });
    auto count = ctx_.n_tables();
    a(count);
    // A series only rain gages read (INTENSITY or VOLUME: each point holds for its own interval)
    // is not read before a record by its points after it. Any other series is interpolated
    // towards its first point at or after the record, so that point is kept too.
    std::vector<char> rain_only(ctx_.tables.tables.size(), 0);
    if (cut) {
        const auto& g = ctx_.gages;
        std::vector<char> cumulative(rain_only.size(), 0);
        for (std::size_t j = 0; j < g.ts_index.size(); ++j) {
            const int k = g.ts_index[j];
            if (k < 0 || k >= static_cast<int>(rain_only.size()) || j >= g.source.size() ||
                g.source[j] != RainSource::TIMESERIES || j >= g.rain_type.size())
                continue;
            if (g.rain_type[j] == 0 || g.rain_type[j] == 1)
                rain_only[static_cast<std::size_t>(k)] = 1;
            else
                cumulative[static_cast<std::size_t>(k)] = 1; // a rate from the next point
        }
        for (std::size_t k = 0; k < rain_only.size(); ++k)
            if (cumulative[k])
                rain_only[k] = 0;
        const auto read_elsewhere = [&](const std::string& name) {
            return name == o.humidity_ts_name || name == ctx_.options.evap_ts_name ||
                   name == ctx_.options.temp_ts_name ||
                   std::find(ctx_.ext_inflows.ts_name.begin(), ctx_.ext_inflows.ts_name.end(),
                             name) != ctx_.ext_inflows.ts_name.end();
        };
        for (std::size_t k = 0; k < rain_only.size(); ++k)
            if (rain_only[k] && read_elsewhere(ctx_.tables.tables[k].id))
                rain_only[k] = 0;
    }
    constexpr double half_ms = 0.5 / constants::MSEC_PER_DAY;
    for (std::size_t k = 0; k < ctx_.tables.tables.size(); ++k) {
        auto t = ctx_.tables.tables[k];
        if (cut && t.type == TableType::TIMESERIES && t.num_cols <= 1) {
            std::size_t keep = 0;
            while (keep < t.x.size() && t.x[keep] < record_time - half_ms)
                ++keep;
            if (!rain_only[k] && keep < t.x.size())
                ++keep;
            t.x.resize(keep);
            t.y.resize(std::min(keep, t.y.size()));
        }
        a(t.id, t.type, t.x, t.y, t.n_relative, t.rel_anchor, t.num_cols, t.column_ids);
        if (parts) {
            Archive part;
            part(t.id, t.type, t.x, t.y, t.n_relative, t.rel_anchor, t.num_cols, t.column_ids);
            parts->emplace_back(
                (t.type == TableType::TIMESERIES ? "time series " : "curve ") + t.id, part.bytes());
        }
    }
    auto cr = controls_.rules_;
    auto named = controls_.named_vars_;
    a.sequence(cr, [&](auto& r) {
        a(r.name, r.priority);
        a.sequence(r.premises, [&](auto& p) {
            a(p.logic, p.is_expression, p.expr_idx, p.lhs_var, p.lhs_idx, p.lhs_param, p.op,
              p.rhs_is_variable, p.rhs_var, p.rhs_idx, p.rhs_param, p.rhs_value);
        });
        for (auto* list : {&r.then_actions, &r.else_actions})
            a.sequence(*list, [&](auto& v) {
                a(v.link_idx, v.rule_idx, v.type, v.curve_idx, v.tseries_idx, v.pid_idx, v.value);
            });
    });
    a.sequence(named, [&](auto& n) { a(n.name, n.var, n.idx, n.param); });
    auto pid = controls_.pid_states_;
    a.sequence(pid, [&](auto& p) { fields(a, p.kp, p.ki, p.kd, p.action_idx); });
    auto pumps = ctx_.link_subtypes.pumps;
    auto orifices = ctx_.link_subtypes.orifices;
    auto weirs = ctx_.link_subtypes.weirs;
    auto outlets = ctx_.link_subtypes.outlets;
    a(pumps.link_idx, pumps.curve, pumps.init_state, pumps.startup, pumps.shutoff, pumps.curve_type,
      orifices.link_idx, orifices.orifice_type, orifices.cd, orifices.orate, weirs.link_idx,
      weirs.weir_type, weirs.cd, weirs.end_contractions, weirs.crest_height, weirs.cd2,
      weirs.can_surcharge, weirs.road_width, weirs.road_surface, weirs.cd_curve, outlets.link_idx,
      outlets.outlet_type, outlets.crest_height, outlets.coeff, outlets.expon, outlets.curve);
    // Frozen compiled groups/iteration order; only the held surface areas are mutable.
    auto h = hydstruct_;
    auto& p = h.pumps_;
    auto& ori = h.orifices_;
    auto& w = h.weirs_;
    auto& q = h.outlets_;
    a(h.nc_indices_, h.nc_group_k_, p.count, p.link_idx, p.curve_idx, p.curve_type, p.speed, p.y_on,
      p.y_off, ori.count, ori.link_idx, ori.shape, ori.length_eff, w.count, w.link_idx, w.weir_type,
      w.c_disch1, w.c_disch2, w.end_con, w.slope, w.cd_curve, w.road_width, w.road_surface,
      w.length_eff, w.can_surcharge, q.count, q.link_idx, q.curve_idx, q.q_coeff, q.q_expon);
    auto x = exfil_.state();
    a(x.count, x.node_idx, x.btm_area, x.bank_min_depth, x.bank_max_depth, x.bank_max_area);
    for (auto* row : {&x.btm_ga, &x.bank_ga})
        a.sequence(*row, [&](auto& g) { a(g.S, g.Ks, g.IMDmax, g.Fumax, g.Lu); });
    for (auto* row : {ctx_.adjust_temp, ctx_.adjust_evap, ctx_.adjust_rain, ctx_.adjust_hydcon})
        for (int i = 0; i < 12; ++i) {
            auto v = row[i];
            a(v);
        }
    auto sub = ctx_.subcatches;
    auto g = ctx_.gages;
    auto lc = ctx_.lid_controls;
    auto lu = ctx_.lid_usage;
    auto sn = ctx_.subcatch_names.names();
    auto gn = ctx_.gage_names.names();
    a(sn, gn);
    a(sub.outlet_node, sub.outlet_subcatch, sub.outlet_name, sub.gage_name, sub.gage, sub.area,
      sub.width, sub.slope, sub.curb_length, sub.rain_scale_factor, sub.snow_scale_factor,
      sub.frac_imperv, sub.frac_imperv_no_store, sub.pct_zero, sub.n_imperv, sub.n_perv,
      sub.ds_imperv, sub.ds_perv, sub.subarea_routing, sub.pct_routed, sub.infil_model,
      sub.infil_p1, sub.infil_p2, sub.infil_p3, sub.infil_p4, sub.infil_p5, sub.snowpack,
      sub.snowpack_name, sub.gw_aquifer, sub.gw_node, sub.total_lid_area_ft2, sub.comments,
      sub.tags, sub.rpt_flag);
    auto adj = ctx_.subcatch_infil_pattern, np = ctx_.subcatch_n_perv_pattern,
         ds = ctx_.subcatch_d_store_pattern;
    auto has = ctx_.has_subcatch_adj_patterns;
    a(adj, np, ds, has);
    a(g.rain_type, g.source, g.ts_index, g.ts_name, g.interval_sec, g.snow_factor, g.scale_factor,
      g.co_gage_index, g.comments);
    if (std::any_of(ctx_.subcatches.snowpack.begin(), ctx_.subcatches.snowpack.end(),
                    [](int p) { return p >= 0; })) {
        auto snow = surface::snowModelIdentity(ctx_, snow_.state());
        a(snow);
    }
    for (int i = 0; i < ctx_.n_gages(); ++i) {
        auto used = gage::gageIsUsed(ctx_, i);
        a(used);
    }
    a(lc.names, lc.lid_type, lc.surface, lc.soil);
    // Keep the model identity of older checkpoints when all degrees are zero.
    if (std::any_of(lc.pavement.begin(), lc.pavement.end(),
                    [](const auto& p) { return p[6] != 0.0; }))
        a(lc.pavement);
    else
        a.sequence(lc.pavement, [&](auto& p) { a(p[0], p[1], p[2], p[3], p[4], p[5]); });
    // Keep the model identity of older checkpoints when there is no [2D_RAINFALL] row.
    if (!ctx_.rainfall_2d.empty()) {
        std::string profile = "2D rainfall by region v1";
        a(profile);
        for (auto row : ctx_.rainfall_2d)
            a(row.tag, row.gage, row.factor);
    }
    // Keep the model identity of older checkpoints when no rain barrel is covered.
    if (std::any_of(lc.storage.begin(), lc.storage.end(),
                    [](const auto& s) { return s[4] != 0.0; }))
        a(lc.storage);
    else
        a.sequence(lc.storage, [&](auto& s) { a(s[0], s[1], s[2], s[3]); });
    a(lc.drain, lc.drainmat, lc.removals, lu.subcatch_index, lu.lid_index, lu.number, lu.area,
      lu.width, lu.init_sat, lu.from_imperv, lu.to_perv, lu.drain_to, lu.from_perv);
    auto runoff = runoff_;
    auto lid = lid_.waterTrial();
    runoff.checkpoint(a, true);
    lid.checkpoint(a, true);
    auto hydraulic = router_.checkpointModel(ctx_, cut);
    a(hydraulic);
    if (parts)
        parts->emplace_back("its network", hydraulic);
#ifdef OPENSWMM_HAS_2D
    if (live_passive_exchange_ || surface_router_.paired_water_checkpoint_) {
        std::string profile = surface_router_.paired_water_checkpoint_
                                  ? "paired native water transfer owner v1"
                                  : "paired native passive transfer owner v1";
        auto live = surface_router_.liveCheckpointModel(ctx_);
        a(profile, live);
    }
    if (source_delivery_) {
        auto bridge = *source_delivery_;
        bridge.checkpoint(a, true, source_stage_->sources());
    }
    if (surface_router_.isActive() && surface_router_.options().rk2Stages() &&
        (ctx_.options.heat_transport || !ctx_.snowpacks.meteorology.empty())) {
        std::string profile = "managed RK2 shared radiation model v1";
        auto identity = surface::snowModelIdentity(ctx_, snow_.state());
        a(profile, identity);
    }
    if (runtime_water_driver_) {
        auto identity = runtime_water_driver_->identity();
        a(identity);
    }
#endif
    require(a.bytes().size() <= maxBytes, "Engine checkpoint model exceeds its size limit.");
    return a.bytes();
}
double SWMMEngine::nextContinuationRecordMs() const noexcept {
    if (!restart_store_ || !ctx_.restart.record_continuation ||
        restart_next_ >= restart_due_.size())
        return std::numeric_limits<double>::infinity();
    // Whole milliseconds, as the end of a run is (its total duration is exact whole-second ms
    // from the date and time parts; a dated record's combined serials miss by a fraction).
    return std::round(restart_due_[restart_next_].first);
}
std::string SWMMEngine::wrapContinuationRecord(std::string checkpoint, double record_time) const {
    std::vector<std::pair<std::string, std::string>> parts;
    auto model = continuationModel(record_time, &parts);
    std::string magic = continuationMagic;
    auto count = static_cast<uint32_t>(parts.size());
    Archive out;
    out(magic, record_time, model, count);
    for (auto& [label, bytes] : parts)
        out(label, bytes);
    out(checkpoint);
    return out.bytes();
}
void SWMMEngine::checkCheckpointBoundary() const {
    require(checkpoint_enabled_ && checkpoint_ready_,
            "Engine checkpoint requires a completed accepted session boundary.");
    checkCheckpointProfile();
    require(checkpoint_model_ == checkpointModel(),
            "Engine checkpoint model changed after attachment.");
    RestartState state(*this);
    Archive out;
    state.archive(out);
    state.validate(*this);
#ifdef OPENSWMM_HAS_2D
    if (surface_router_.isActive()) {
        auto error = surface_router_.sourceBoundary(ctx_);
        require(error.empty(), error.c_str());
    }
    if (source_delivery_) {
        auto bridge = *source_delivery_;
        Archive out;
        bridge.checkpoint(out, false, source_stage_->sources());
        state.validateSource(*this, source_stage_->sources(), bridge);
        auto error = bridge.validateReceiver(ctx_);
        require(error.empty(), error.c_str());
    }
#endif
}
std::string SWMMEngine::enableCheckpointing() {
    return enableCheckpointingImpl(
#ifdef OPENSWMM_HAS_2D
        nullptr
#endif
    );
}
#ifdef OPENSWMM_HAS_2D
std::string SWMMEngine::enableCoupledWaterCheckpointing() {
    if (ctx_.state != EngineState::RUNNING || step_active_ || runtime_pipeline_ ||
        checkpoint_enabled_ || live_passive_exchange_ || surface_router_.source_context_ ||
        surface_router_.joint_hydraulic_ || ctx_.current_time != 0)
        return "Attach coupled water checkpoints at a fresh running native boundary.";
    surface_router_.paired_water_checkpoint_ = true;
    const auto error = enableCheckpointing();
    if (!error.empty()) {
        surface_router_.paired_water_checkpoint_ = false;
        surface_router_.source_context_ = nullptr;
        surface_router_.joint_hydraulic_ = nullptr;
        surface_router_.source_router_model_.clear();
        surface_router_.source_boundary_ready_ = false;
    }
    return error;
}
#endif
std::string SWMMEngine::prepareOutputCheckpointing() {
    try {
        require(ctx_.state == EngineState::INITIALIZED && !step_active_ && !runtime_pipeline_ &&
                    !checkpoint_enabled_ && !checkpoint_output_ && ctx_.current_time == 0 &&
                    binary_output_plugin_,
                "Prepare binary output checkpointing after initialize and before start(1).");
        require(ctx_.plugin_specs.empty() && plugins_.output_plugins().size() == 1 &&
                    plugins_.output_plugins().front() == binary_output_plugin_ &&
                    plugins_.input_plugins().size() == 1 &&
                    plugins_.state_io_plugins().size() == 1 &&
                    dynamic_cast<DefaultStateIOPlugin*>(plugins_.state_io_plugins().front()) &&
                    plugins_.report_plugins().size() == (rpt_path_.empty() ? 0u : 1u) &&
                    (rpt_path_.empty() ||
                     dynamic_cast<DefaultReportPlugin*>(plugins_.report_plugins().front())),
                "Binary output checkpoint supports only the built-in binary writer.");
#ifdef OPENSWMM_HAS_2D
        require(surface_router_.options_.output_file.empty(),
                "Surface output continuation is not yet qualified.");
#endif
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(io::utf8_path(out_path_), ec);
        require((!ec || ec == std::errc::no_such_file_or_directory) &&
                    !std::filesystem::exists(status),
                "Binary output checkpoint requires a new output destination.");
        checkpoint_output_ = true;
        binary_output_plugin_->checkpoint_fresh_ = true;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
#ifdef OPENSWMM_HAS_2D
std::string SWMMEngine::prepareSurfaceOutputCheckpointing() {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    try {
        require(
            ctx_.state == EngineState::INITIALIZED && !step_active_ && !runtime_pipeline_ &&
                !checkpoint_enabled_ && !checkpoint_output_ && !checkpoint_surface_output_ &&
                ctx_.current_time == 0 && surface_output_plugin_ && !binary_output_plugin_,
            "Prepare mesh output checkpointing after initialize and before start(0), without a binary writer.");
        require(ctx_.plugin_specs.empty() && plugins_.output_plugins().size() == 1 &&
                    plugins_.output_plugins().front() == surface_output_plugin_ &&
                    plugins_.input_plugins().size() == 1 &&
                    plugins_.state_io_plugins().size() == 1 &&
                    dynamic_cast<DefaultStateIOPlugin*>(plugins_.state_io_plugins().front()) &&
                    plugins_.report_plugins().size() == (rpt_path_.empty() ? 0u : 1u) &&
                    (rpt_path_.empty() ||
                     dynamic_cast<DefaultReportPlugin*>(plugins_.report_plugins().front())),
                "Mesh checkpoint requires the built-in mesh writer alone.");
        std::error_code ec;
        const auto status =
            std::filesystem::symlink_status(io::utf8_path(surface_output_plugin_->h5_path_), ec);
        require((!ec || ec == std::errc::no_such_file_or_directory) &&
                    !std::filesystem::exists(status),
                "Mesh output checkpoint requires a new output destination.");
        checkpoint_surface_output_ = true;
        surface_output_plugin_->checkpoint_fresh_ = true;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
#else
    return "Mesh output checkpoint support is unavailable in this build.";
#endif
}
std::string SWMMEngine::prepareCombinedOutputCheckpointing() {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    try {
        require(ctx_.state == EngineState::INITIALIZED && !step_active_ && !runtime_pipeline_ &&
                    !checkpoint_enabled_ && !checkpoint_output_ && !checkpoint_surface_output_ &&
                    ctx_.current_time == 0 && surface_router_.isActive() &&
                    surface_output_plugin_ && binary_output_plugin_,
                "Prepare combined output checkpointing after initialize and before start(1).");
        const auto& outputs = plugins_.output_plugins();
        require(
            ctx_.plugin_specs.empty() && outputs.size() == 2 &&
                std::find(outputs.begin(), outputs.end(), binary_output_plugin_) != outputs.end() &&
                std::find(outputs.begin(), outputs.end(), surface_output_plugin_) !=
                    outputs.end() &&
                plugins_.input_plugins().size() == 1 && plugins_.state_io_plugins().size() == 1 &&
                dynamic_cast<DefaultStateIOPlugin*>(plugins_.state_io_plugins().front()) &&
                plugins_.report_plugins().size() == (rpt_path_.empty() ? 0u : 1u) &&
                (rpt_path_.empty() ||
                 dynamic_cast<DefaultReportPlugin*>(plugins_.report_plugins().front())),
            "Combined checkpoints require the two built-in output writers.");
        const auto binary = io::utf8_path(out_path_),
                   mesh = io::utf8_path(surface_output_plugin_->h5_path_);
        require(std::filesystem::weakly_canonical(binary) !=
                    std::filesystem::weakly_canonical(mesh),
                "Combined checkpoint destinations must differ.");
        for (const auto& path : {binary, mesh}) {
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(path, ec);
            require((!ec || ec == std::errc::no_such_file_or_directory) &&
                        !std::filesystem::exists(status),
                    "Combined checkpoint output requires two new destinations.");
        }
        checkpoint_output_ = checkpoint_surface_output_ = true;
        binary_output_plugin_->checkpoint_fresh_ = surface_output_plugin_->checkpoint_fresh_ = true;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
#else
    return "Combined output checkpoint support is unavailable in this build.";
#endif
}
std::string SWMMEngine::enableCheckpointing(twoD::CommonSourceStage& stage) {
    return enableCheckpointingImpl(&stage);
}
std::string SWMMEngine::enableSpatialSourceCheckpointing(twoD::CommonSourceStage& stage) {
    return enableCheckpointingImpl(&stage, true);
}
std::string
SWMMEngine::attachRuntimeWaterDriverCheckpoint(twoD::RuntimeWaterDriverCheckpoint& driver) {
    try {
        require(!step_active_ && !runtime_pipeline_ && !runtime_water_driver_ &&
                    !engine_source_history_ && !engine_source_stream_ && ctx_.current_time == 0 &&
                    checkpoint_enabled_ && surface_router_.runtimeWaterCheckpointing(),
                "Attach a water driver at the initial mesh water checkpoint boundary.");
        checkCheckpointBoundary();
        const auto identity = driver.identity();
        require(!identity.empty() && identity.size() <= 4096 &&
                    identity == surface_router_.common_stage_->runtimeWaterIdentity(),
                "Water driver immutable replay identity differs from the mesh water profile.");
        std::string hydraulic;
        const auto error = surface_router_.checkpointBytes(ctx_, hydraulic);
        require(error.empty(), error.c_str());
        captureDriver(driver, 0, hydraulic);
        Archive extra;
        auto id = identity;
        extra(id);
        auto model = checkpoint_model_ + extra.bytes();
        checkpoint_model_ = std::move(model);
        runtime_water_driver_ = &driver;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
#endif
#ifdef OPENSWMM_HAS_2D
void SWMMEngine::flushRuntimeCouplingBoundary(bool changing_prescription) {
    // The qualification recorder has only accepted-step frames. Until explicit
    // barrier events are supported, reject before closing work or changing its
    // checkpoint anchor between those frames.
    if (engine_source_history_ && !step_active_ &&
        (changing_prescription || surface_router_.pending_dt_ > 0))
        throw std::invalid_argument(
            "Engine source history does not yet support completed coupling barriers.");
    if (engine_source_stream_) {
        require(!engine_source_stream_->pending_capture_,
                "Settle the missing stream capture before changing the coupling boundary.");
        engine_source_stream_->preflight();
    }
    const bool pending = surface_router_.pending_dt_ > 0;
    surface_router_.flushPendingBatch(ctx_);
    if (source_delivery_) {
        const auto error = source_delivery_->capture(source_stage_->sources(), ctx_.current_time);
        if (!error.empty())
            throw std::runtime_error(error);
        const auto totals = sourceTotals(source_stage_->sources(), *source_delivery_);
        auto& mb = ctx_.mass_balance;
        double* fields[]{&mb.runoff_rainfall, &mb.runoff_evap,   &mb.runoff_infil,
                         &mb.runoff_runon,    &mb.runoff_runoff, &mb.runoff_lid_drain};
        for (int k = 0; k < 6; ++k)
            *fields[k] += totals[k] - source_totals_[k];
        source_totals_ = totals;
        computeFinalStorage();
    }
    if (engine_source_stream_ && !step_active_ && (pending || changing_prescription)) {
        const auto error = engine_source_stream_->capture(
            *this, twoD::EngineSourceResultStream::Kind::CouplingBarrier, ctx_.current_time);
        if (!error.empty())
            throw std::runtime_error(error);
    }
}
void SWMMEngine::recordRuntimeCouplingPrescription() {
    if (engine_source_stream_) {
        const auto error = engine_source_stream_->capture(
            *this, twoD::EngineSourceResultStream::Kind::PrescriptionUpdate, ctx_.current_time);
        if (!error.empty())
            throw std::runtime_error(error);
    }
}
#endif
std::string SWMMEngine::enableCheckpointingImpl(
#ifdef OPENSWMM_HAS_2D
    twoD::CommonSourceStage* stage, bool own_sources
#endif
) {
    const bool owned = router_.checkpoint_owned_session_;
    const bool aquifer_owned = router_.checkpoint_aquifer_session_;
    const bool fresh_router = router_.checkpoint_context_ == nullptr;
    try {
#ifdef OPENSWMM_HAS_2D
        require(!live_passive_exchange_ || !stage,
                "Live checkpoint cannot also attach a source stage.");
        require(!surface_router_.amrDynamic(),
                "Checkpoints are not available while AMR DYNAMIC coarsens the 2D mesh.");
#endif
        require(
            !split_,
            "Split participants require coordinated graph recovery; native checkpoint attachment is unavailable.");
        require(!step_active_ && !runtime_pipeline_ && exchange_target_ < 0 &&
                    !checkpoint_enabled_ && ctx_.current_time == 0,
                "Enable engine checkpointing at start's initial session boundary.");
        router_.checkpoint_owned_session_ = true;
#ifdef OPENSWMM_HAS_2D
        const bool rk2_attachment =
            !stage && surface_router_.isActive() && surface_router_.options_.rk2Stages();
        router_.checkpoint_aquifer_session_ =
            stage && !surface_router_.subsurface_.nodeBeds().empty();
        require(!stage || own_sources || stage->meshOnly(),
                "Private catchment ownership requires explicit spatial-source attachment.");
        std::unique_ptr<runoff::SourceWaterDeliveryBridge> bridge;
        if (own_sources) {
            require(stage && stage->matches(&surface_router_.mesh_, &surface_router_.state_,
                                            &surface_router_.subsurface_),
                    "Spatial sources require the matching attached surface state.");
            const auto& source = stage->sources();
            require(!source.clocks().groups().empty(),
                    "Spatial source attachment requires selected catchment graphs.");
            bridge = std::make_unique<runoff::SourceWaterDeliveryBridge>();
            auto error = bridge->initialize(source);
            require(error.empty(), error.c_str());
            error = bridge->validateReceiver(ctx_);
            require(error.empty(), error.c_str());
            for (int sc : ctx_.node_subtypes.outfalls.route_to)
                require(
                    !bridge->ownsSubcatch(sc) || source.acceptsOutfallReturns(),
                    "Outfall returns into owned catchments need an explicit conservative source receipt.");
            for (const auto& point : surface_router_.coupling_points_)
                if (point.is_outfall) {
                    const int row = ctx_.node_subtypes.outfall_row(point.node_idx);
                    require(
                        row < 0 || !bridge->ownsSubcatch(ctx_.node_subtypes.outfalls.route_to[row]),
                        "Owned source return cannot also receive a mapped outfall's surface discharge.");
                }
            std::vector<int> seeds;
            for (int sc = 0; sc < ctx_.n_subcatches(); ++sc)
                if (bridge->ownsSubcatch(sc))
                    seeds.push_back(sc);
            runoff::SourceWaterDriver expected;
            error = expected.initialize(ctx_, seeds, source.runoff().reviewedAreas(), &lid_,
                                        source.acceptsOutfallReturns());
            require(error.empty(), error.c_str());
            error = expected.configureSpatialCoverage(source.spatialFractions());
            require(error.empty(), error.c_str());
            auto authored = source.waterTrial();
            Archive a, b;
            authored.checkpoint(a, true);
            expected.checkpoint(b, true);
            require(
                a.bytes() == b.bytes(),
                "Spatial source material, forcing or compiled catchment model differs from the live engine.");
            Archive initial, matching;
            authored.checkpoint(initial, false);
            expected.checkpoint(matching, false);
            require(initial.bytes() == matching.bytes(),
                    "Spatial source initial water differs from the live engine.");
        }
        checkCheckpointProfile(stage != nullptr || rk2_attachment ||
                               live_passive_exchange_ != nullptr ||
                               surface_router_.paired_water_checkpoint_);
#else
        checkCheckpointProfile();
#endif
        auto model = checkpointModel();
#ifdef OPENSWMM_HAS_2D
        if (bridge) {
            Archive extra;
            bridge->checkpoint(extra, true, stage->sources());
            model += extra.bytes();
        }
#endif
        RestartState state(*this);
        Archive out;
        state.archive(out);
        state.validate(*this);
        router_.enableCheckpointing(ctx_);
#ifdef OPENSWMM_HAS_2D
        if (stage)
            surface_router_.setJointSourceStage(ctx_, *stage, router_);
        else if (live_passive_exchange_ || surface_router_.paired_water_checkpoint_)
            surface_router_.attachLiveCheckpoint(ctx_, router_);
        else if (rk2_attachment) {
            // The hydraulic router owns its accepted calendar and any disjoint
            // water-only network stores; the mesh has no shared exchanges.
            surface_router_.joint_hydraulic_ = &router_;
            try {
                surface_router_.attachStandaloneRk2Checkpoint(ctx_);
            } catch (...) {
                surface_router_.joint_hydraulic_ = nullptr;
                throw;
            }
        }
#endif
#ifdef OPENSWMM_HAS_2D
        if (bridge) {
            source_stage_ = stage;
            source_delivery_ = std::move(bridge);
            if (stage->sources().snow().active()) {
                double initial = 0;
                // The engine's snow arrays are empty when no subcatchment has a
                // snowpack (a pack-less source holds no snow volume either).
                for (int sc = 0; sc < snow_.state().n_subcatch; ++sc) {
                    snow_.state().enabled[sc] = !ownsSpatialSource(sc);
                    if (!ownsSpatialSource(sc)) {
                        const double area =
                            ctx_.subcatches.area[sc] / ucf::UCF(ucf::LANDAREA, ctx_.options) -
                            ctx_.subcatches.total_lid_area_ft2[sc];
                        initial += surface::nativeSnowVolume(snow_.state(), sc, std::max(0., area));
                    }
                }
                for (const auto& b : stage->sources().snow().ledgers())
                    initial += b.initial;
                ctx_.mass_balance.runoff_init_snow = ctx_.mass_balance.runoff_final_snow = initial;
            }

            double ordinary = 0;
            const auto& s = runoff_.soa();
            for (int i = 0; i < ctx_.n_subcatches(); ++i)
                if (!ownsSpatialSource(i))
                    ordinary += (s.depth_imperv0[i] * s.frac_imperv0[i] +
                                 s.depth_imperv1[i] * s.frac_imperv1[i] +
                                 s.depth_perv[i] * (1 - s.imperv_pct[i])) *
                                s.area[i];
            ordinary += lid_.storedVolume(ordinarySourceOwners());
            ctx_.mass_balance.runoff_init_store = ctx_.mass_balance.runoff_final_store =
                ordinary + spatialSourceStorage(stage->sources());
        }
#endif
        // A new manual attachment must not inherit a previous managed-session
        // lifetime/status. The managed builder holds its local owner and
        // reinstalls it immediately after this attachment succeeds.
        checkpoint_session_resources_.reset();
        checkpoint_model_ = std::move(model);
        checkpoint_enabled_ = checkpoint_ready_ = true;
        return {};
    } catch (const std::exception& e) {
        router_.checkpoint_owned_session_ = owned;
        router_.checkpoint_aquifer_session_ = aquifer_owned;
        if (fresh_router) {
            router_.checkpoint_context_ = nullptr;
            router_.checkpoint_model_.clear();
            router_.checkpoint_time_ = router_.checkpoint_step_end_ = 0;
            router_.checkpoint_ready_ = router_.checkpoint_prepared_ =
                router_.checkpoint_step_finished_ = false;
        }
        return e.what();
    }
}
std::string SWMMEngine::checkpointBytes(std::string& result, bool include_outputs) const {
    try {
        checkCheckpointBoundary();
        RestartState state(*this);
        Archive payload;
        state.archive(payload);
        std::string hydraulic;
        // New report-statistics schema; keep profile/output offsets distinct from old files.
        uint32_t version = state.forcing_profile ? 103 + forcingVersion : 103;
        std::string error;
#ifdef OPENSWMM_HAS_2D
        if (surface_router_.isActive()) {
            version = source_delivery_ ? 105 : 104;
            error = surface_router_.checkpointBytes(ctx_, hydraulic);
            if (live_passive_exchange_)
                version = live_passive_exchange_->receipts().changingVolume() ? 3005 : 3003;
            if (surface_router_.paired_water_checkpoint_)
                version = 3004;
        } else
#endif
            error = router_.checkpointBytes(ctx_, hydraulic);
#ifdef OPENSWMM_HAS_2D
        if (surface_router_.runtimeWaterCheckpointing())
            version += 20;
        if (runtime_water_driver_)
            version += 40;
#endif
        if (ctx_.options.heat_transport)
            version += 180;
        else if (ctx_.options.water_age)
            version += 100;
        if (ctx_.reactions.configured)
            version += 1000;
        require(error.empty(), error.c_str());
        payload(hydraulic);
#ifdef OPENSWMM_HAS_2D
        if (source_delivery_) {
            auto bridge = *source_delivery_;
            Archive a;
            bridge.checkpoint(a, false, source_stage_->sources());
            auto bytes = a.bytes();
            payload(bytes);
        }
        if (runtime_water_driver_) {
            auto driver = captureDriver(*runtime_water_driver_, ctx_.current_time, hydraulic);
            payload(driver);
        }
#endif
        if (checkpoint_output_ && include_outputs) {
            require(io_thread_.flush() == 0, "Cannot checkpoint failed output writes.");
            auto output = binary_output_plugin_->checkpointBytes(ctx_, ctx_.next_report_ms);
            payload(output);
            version += 3;
        }
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        if (checkpoint_surface_output_ && include_outputs) {
            require(io_thread_.flush() == 0, "Cannot checkpoint failed mesh writes.");
            SimulationSnapshot snap;
            fillSurfaceSnapshot(snap);
            auto output = surface_output_plugin_->checkpointBytes(ctx_, ctx_.next_report_ms, snap);
            payload(output);
            version += 6;
        }
#endif
        auto bytes = payload.bytes(), model = checkpoint_model_;
        auto crc = checksum(bytes);
        std::string magic = magicName;
        Archive out;
        out(magic, version, model, crc, bytes);
        require(out.bytes().size() <= maxBytes, "Engine checkpoint exceeds its size limit.");
        result = out.bytes();
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
std::string SWMMEngine::saveCheckpoint(const std::string& path) const {
    return saveCheckpointImpl(path, false);
}
std::string SWMMEngine::saveCheckpointNew(const std::string& path) const {
    return saveCheckpointImpl(path, true);
}
unsigned long SWMMEngine::checkpointSessionStatus() const noexcept {
    unsigned long flags = checkpoint_enabled_ ? SWMM_CHECKPOINT_SESSION_ATTACHED : 0;
    if (checkpoint_enabled_ && checkpoint_session_resources_)
        flags |= SWMM_CHECKPOINT_SESSION_MANAGED;
    if (checkpoint_enabled_ && checkpoint_ready_ && !step_active_ && !runtime_pipeline_ &&
        exchange_target_ < 0 && ctx_.state == EngineState::RUNNING && ctx_.error_code == 0 &&
        do_routing_) {
        flags |= SWMM_CHECKPOINT_SESSION_BOUNDARY;
        if (ctx_.current_time == 0)
            flags |= SWMM_CHECKPOINT_SESSION_FRESH;
    }
    return flags;
}
std::string SWMMEngine::saveCheckpointImpl(const std::string& path, bool exclusive) const {
    try {
        if (exclusive) {
            require(!path.empty() && path.find('\0') == std::string::npos,
                    "Invalid checkpoint destination.");
            require(io::checkpointNoReplaceAvailable(),
                    "Exclusive checkpoint publication unavailable in this build.");
            require(!std::filesystem::exists(std::filesystem::symlink_status(io::utf8_path(path))),
                    "Checkpoint destination already exists.");
        }
        require(!step_active_ && !runtime_pipeline_ && exchange_target_ < 0,
                "Cannot save an active engine pipeline.");
#ifdef OPENSWMM_HAS_2D
        if (checkpoint_file_outputs_)
            return saveFileOutputCheckpoint(path, exclusive);
#endif
        std::string bytes;
        const auto error = checkpointBytes(bytes);
        require(error.empty(), error.c_str());
#ifdef OPENSWMM_HAS_2D
        require(!engine_source_history_ || engine_source_history_->boundary_ == bytes,
                "Engine source history is not at the accepted checkpoint.");
        if (engine_source_stream_) {
            using Stream = twoD::EngineSourceResultStream;
            std::string physical;
            const auto snapshot = checkpointBytes(physical, false);
            require(snapshot.empty(), snapshot.c_str());
            const auto hash = Stream::fingerprint(physical);
            if (engine_source_stream_->latest_.kind == Stream::Kind::SourceInterval ||
                engine_source_stream_->latest_.boundary_fingerprint != hash) {
                const bool missing_step = engine_source_stream_->engine_end_ < ctx_.current_time;
                const auto captured = engine_source_stream_->capture(
                    *this,
                    engine_source_stream_->pending_capture_
                        ? engine_source_stream_->pending_kind_
                        : (missing_step ? Stream::Kind::EngineStep : Stream::Kind::Checkpoint),
                    engine_source_stream_->pending_capture_
                        ? engine_source_stream_->pending_start_
                        : (missing_step ? engine_source_stream_->engine_end_ : ctx_.current_time),
                    hash);
                require(captured.empty(), captured.c_str());
            }
            auto contract =
                engine_source_stream_->checkpointContract(hash, Stream::fingerprint(bytes));
            Archive data;
            data(bytes, contract);
            auto crc = checksum(data.bytes());
            std::string magic = streamMagic;
            uint32_t version = 1;
            Archive wrapped;
            wrapped(magic, version, crc, bytes, contract);
            bytes = wrapped.bytes();
            require(bytes.size() <= maxBytes,
                    "Stream-bound engine checkpoint exceeds its size limit.");
        }
#endif
        publish(path, bytes, exclusive);
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
#ifdef OPENSWMM_HAS_2D
void SWMMEngine::detachEngineSourceHistory() noexcept {
    if (auto* cpu = dynamic_cast<twoD::ExplicitInertialSolver*>(surface_router_.solver_.get())) {
        cpu->engine_source_history_ = nullptr;
        cpu->engine_source_stream_ = nullptr;
    }
    if (engine_source_stream_)
        engine_source_stream_->engine_ = nullptr;
    engine_source_stream_ = nullptr;
    engine_source_history_ = nullptr;
    checkpoint_file_outputs_ = false;
}
std::string SWMMEngine::setEngineSourceResultHistory(twoD::EngineSourceResultHistory& history,
                                                     bool detailed_source_intervals) {
    try {
        require(!step_active_ && !runtime_pipeline_ && !engine_source_history_ &&
                    !engine_source_stream_ && ctx_.current_time == 0 && history.tables().empty(),
                "Attach an empty engine source recorder at the initial accepted boundary.");
        auto* cpu = dynamic_cast<twoD::ExplicitInertialSolver*>(surface_router_.solver_.get());
        require(cpu && !cpu->source_history_ && !cpu->engine_source_history_ &&
                    !cpu->engine_source_stream_,
                "Engine source history requires its unbound CPU marcher.");
        auto trial = history;
        trial.detailed_ = detailed_source_intervals;
        const auto error = trial.append(*this, 0);
        require(error.empty(), error.c_str());
        history = std::move(trial);
        engine_source_history_ = &history;
        if (detailed_source_intervals)
            cpu->engine_source_history_ = &history;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
std::string SWMMEngine::resumeEngineSourceResultHistory(twoD::EngineSourceResultHistory& history) {
    try {
        require(!step_active_ && !runtime_pipeline_ && !engine_source_history_ &&
                    !engine_source_stream_,
                "Resume engine source history after restoring the engine checkpoint.");
        auto* cpu = dynamic_cast<twoD::ExplicitInertialSolver*>(surface_router_.solver_.get());
        require(cpu && !cpu->source_history_ && !cpu->engine_source_history_ &&
                    !cpu->engine_source_stream_,
                "Engine source history requires its unbound CPU marcher.");
        const auto error = history.resume(*this);
        require(error.empty(), error.c_str());
        engine_source_history_ = &history;
        if (history.detailed_)
            cpu->engine_source_history_ = &history;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
std::string SWMMEngine::setEngineSourceResultStream(twoD::EngineSourceResultStream& stream,
                                                    const std::string& path, bool detailed) {
    try {
        require(!step_active_ && !runtime_pipeline_ && !engine_source_history_ &&
                    !engine_source_stream_ && ctx_.current_time == 0,
                "Attach a stream at the initial accepted boundary.");
        auto* cpu = dynamic_cast<twoD::ExplicitInertialSolver*>(surface_router_.solver_.get());
        require(cpu && !cpu->source_history_ && !cpu->engine_source_history_ &&
                    !cpu->engine_source_stream_,
                "Stream requires its unbound CPU marcher.");
        const auto error = stream.initialize(*this, path, detailed);
        require(error.empty(), error.c_str());
        engine_source_stream_ = &stream;
        cpu->engine_source_stream_ = &stream;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}

std::string SWMMEngine::enableFileOutputCheckpointing() {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    try {
        require(!step_active_ && !runtime_pipeline_ && ctx_.current_time == 0 &&
                    engine_source_stream_ && checkpoint_output_ && checkpoint_surface_output_ &&
                    !checkpoint_file_outputs_,
                "Select file companions at the initial combined-output source-stream boundary.");
        checkCheckpointBoundary();
        checkpoint_file_outputs_ = true;
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
#else
    return "File-backed combined output checkpoints unavailable in this build.";
#endif
}
std::string SWMMEngine::saveFileOutputCheckpoint(const std::string& path, bool exclusive) const {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    try {
        require(checkpoint_file_outputs_ && engine_source_stream_ && checkpoint_output_ &&
                    checkpoint_surface_output_,
                "File checkpoint profile differs.");
        require(io_thread_.flush() == 0, "Cannot checkpoint failed output writes.");
        std::string physical;
        const auto error = checkpointBytes(physical, false);
        require(error.empty(), error.c_str());
        using Stream = twoD::EngineSourceResultStream;
        const auto hash = Stream::fingerprint(physical);
        if (engine_source_stream_->pending_capture_ ||
            engine_source_stream_->latest_.kind == Stream::Kind::SourceInterval ||
            engine_source_stream_->latest_.boundary_fingerprint != hash) {
            const bool missing = engine_source_stream_->engine_end_ < ctx_.current_time;
            const auto captured = engine_source_stream_->capture(
                *this,
                engine_source_stream_->pending_capture_
                    ? engine_source_stream_->pending_kind_
                    : (missing ? Stream::Kind::EngineStep : Stream::Kind::Checkpoint),
                engine_source_stream_->pending_capture_
                    ? engine_source_stream_->pending_start_
                    : (missing ? engine_source_stream_->engine_end_ : ctx_.current_time),
                hash);
            require(captured.empty(), captured.c_str());
        }
        std::shared_ptr<io::OwnedCheckpointFile> binary_copy, mesh_copy;
        auto binary = binary_output_plugin_->captureFileCheckpoint(
            ctx_, ctx_.next_report_ms, io::utf8_path(path + ".binary"), binary_copy);
        SimulationSnapshot snap;
        fillSurfaceSnapshot(snap);
        auto mesh = surface_output_plugin_->captureFileCheckpoint(
            ctx_, ctx_.next_report_ms, snap, io::utf8_path(path + ".mesh"), mesh_copy);
        Archive binding;
        binding(physical, binary, mesh);
        auto source =
            engine_source_stream_->checkpointContract(hash, Stream::fingerprint(binding.bytes()));
        Archive data;
        data(physical, binary, mesh, source);
        auto crc = checksum(data.bytes());
        std::string magic = fileMagic;
        uint32_t version = 1;
        Archive out;
        out(magic, version, crc, physical, binary, mesh, source);
        require(out.bytes().size() <= maxBytes,
                "File-backed physical checkpoint exceeds its model-state limit.");
        publish(path, out.bytes(), exclusive);
        binary_copy->retain();
        mesh_copy->retain();
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
#else
    return "File-backed combined output checkpoints unavailable in this build.";
#endif
}

#endif
std::string SWMMEngine::loadCheckpoint(const std::string& path) {
    return loadCheckpointPath(path, nullptr);
}
std::string SWMMEngine::inspectCheckpoint(const std::string& path,
                                          CheckpointInspection& inspection) {
    CheckpointInspection candidate;
    const auto error = loadCheckpointPath(path, &candidate);
    if (error.empty())
        inspection = std::move(candidate);
    return error;
}
std::string SWMMEngine::loadCheckpointPath(const std::string& path,
                                           CheckpointInspection* inspection) {
    try {
        auto bytes = readFile(path);
        Archive peek(bytes);
        std::string magic;
        peek(magic);
        const auto size = bytes.size();
        auto inspected = [&](std::string error, bool bundle = false) {
            if (error.empty() && inspection) {
                inspection->checkpoint_bytes = size;
                inspection->relocatable_bundle = bundle;
            }
            return error;
        };
        if (magic == fileMagic) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
            require(checkpoint_file_outputs_,
                    "Select the file-backed output profile before restore.");
            FileCheckpointEnvelope saved(std::move(bytes));
            const auto binding = twoD::EngineSourceResultStream::fingerprint(saved.binding());
            resolveBundle(saved, path);
            if (saved.version == 2) {
                StreamContract source(saved.source);
                const auto cursor = twoD::EngineSourceResultStream::decodeCursor(source.cursor);
                require(io::checkpointFileSize(io::utf8_path(source.path)) == cursor.bytes,
                        "Bundle source prefix size changed.");
            }
            return inspected(loadCheckpointBytes(std::move(saved.physical), saved.source,
                                                 saved.binary, saved.mesh, binding, inspection),
                             saved.version == 2);
#else
            return "File-backed output checkpoints unavailable in this build.";
#endif
        }
        if (magic != streamMagic)
            return inspected(loadCheckpointBytes(std::move(bytes), {}, {}, {}, 0, inspection));
#ifdef OPENSWMM_HAS_2D
        Archive in(std::move(bytes));
        uint32_t version, crc;
        std::string physical, contract;
        in(magic, version, crc, physical, contract);
        in.finish();
        Archive payload;
        payload(physical, contract);
        require(version == 1 && crc == checksum(payload.bytes()),
                "Stream-bound checkpoint checksum or version differs.");
        return inspected(loadCheckpointBytes(std::move(physical), contract, {}, {}, 0, inspection));
#else
        return "Source stream checkpoint support unavailable in this build.";
#endif
    } catch (const std::exception& e) {
        return e.what();
    }
}
std::string SWMMEngine::packageCheckpointBundle(const std::string& checkpoint,
                                                const std::string& directory) {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    try {
        require(!checkpoint.empty() && checkpoint.find('\0') == std::string::npos &&
                    !directory.empty() && directory.find('\0') == std::string::npos,
                "Invalid checkpoint bundle path.");
        FileCheckpointEnvelope saved(readFile(checkpoint));
        using Stream = twoD::EngineSourceResultStream;
        const auto binding = Stream::fingerprint(saved.binding());
        resolveBundle(saved, checkpoint);
        FileOutputContract binary(saved.binary, false), mesh(saved.mesh, true);
        StreamContract source(saved.source);
        require(source.whole == binding && source.anchor == Stream::fingerprint(saved.physical),
                "Bundle physical/source binding differs.");
        Archive physical(saved.physical);
        std::string magic, model, state;
        uint32_t version, crc;
        physical(magic, version, model, crc, state);
        physical.finish();
        require(magic == magicName && crc == checksum(state),
                "Bundle physical envelope checksum differs.");
        const auto cursor = Stream::decodeCursor(source.cursor);
        const auto size = io::checkpointFileSize(io::utf8_path(source.path));
        require(saved.version == 2 ? size == cursor.bytes : size >= cursor.bytes,
                "Bundle source prefix size differs.");
        auto validate_source = [&](const std::string& path) {
            uint64_t anchor = 0;
            Stream::Kind kind = Stream::Kind::SourceInterval;
            const auto error = Stream::visit(path, cursor, [&](const auto& frame) {
                anchor = frame.boundary_fingerprint;
                kind = frame.kind;
            });
            require(error.empty(), error.c_str());
            require(kind != Stream::Kind::SourceInterval && anchor == source.anchor,
                    "Bundle source prefix does not match its physical state.");
        };
        validate_source(source.path);
        binary.file.verify();
        mesh.file.verify();
        io::CheckpointDirectory bundle(std::filesystem::absolute(io::utf8_path(directory)));
        auto copy = [&](const std::filesystem::path& path, uint64_t bytes, const char* name) {
            const auto target = bundle.staging() / name;
            auto owned = io::copyCheckpointFile(path, bytes, target);
            std::filesystem::rename(owned->file.path, target);
            owned->file.path = target;
            owned->retain();
            return owned->file;
        };
        const auto binary_copy = copy(binary.file.path, binary.file.bytes, "binary.out");
        const auto mesh_copy = copy(mesh.file.path, mesh.file.bytes, "mesh.h5");
        require(binary_copy.fingerprint == binary.file.fingerprint &&
                    mesh_copy.fingerprint == mesh.file.fingerprint,
                "Bundle companion changed while copying.");
        const auto source_copy = copy(io::utf8_path(source.path), cursor.bytes, "source.history");
        validate_source(io::path_utf8(source_copy.path));
        binary.file.path = io::utf8_path("binary.out");
        mesh.file.path = io::utf8_path("mesh.h5");
        saved.binary = binary.encode(false);
        saved.mesh = mesh.encode(true);
        source.path = "source.history";
        source.whole = Stream::fingerprint(saved.binding());
        saved.source = source.encode();
        saved.version = 2;
        const auto bytes = saved.encode(),
                   manifest = io::path_utf8(bundle.staging() / "session.chk");
        publish(manifest, bytes);
        require(readFile(manifest) == bytes, "Cannot verify staged bundle manifest.");
        bundle.publish();
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
#else
    return "Checkpoint bundle packaging unavailable in this build.";
#endif
}
std::string SWMMEngine::loadCheckpointBytes(std::string checkpoint,
                                            const std::string& stream_contract,
                                            const std::string& binary_file,
                                            const std::string& mesh_file, uint64_t whole_binding,
                                            CheckpointInspection* inspection) {
    continuation_restore_ = router_.accept_continuation_model_ = false;
    try {
        CheckpointInspection summary;
        require(!step_active_ && !runtime_pipeline_ && exchange_target_ < 0 &&
                    ctx_.current_time == 0,
                "Engine restore requires an identically initialized fresh session.");
        {
            // A continuation record may continue into a model with a later end and the time
            // series' points after the record; anything else must be the saved model.
            std::string first;
            Archive probe(checkpoint);
            probe(first);
            if (first == continuationMagic) {
                Archive in(std::move(checkpoint));
                std::string magic, saved;
                double record_time = 0.0;
                uint32_t count = 0;
                in(magic, record_time, saved, count);
                std::vector<std::pair<std::string, std::string>> saved_parts(count);
                for (auto& [label, bytes] : saved_parts)
                    in(label, bytes);
                in(checkpoint);
                in.finish();
                std::vector<std::pair<std::string, std::string>> parts;
                if (continuationModel(record_time, &parts) != saved) {
                    std::string where = "its network or another part of the model";
                    for (std::size_t k = 0; k < std::max(parts.size(), saved_parts.size()); ++k)
                        if (k >= parts.size() || k >= saved_parts.size() ||
                            parts[k] != saved_parts[k]) {
                            where = k < parts.size() ? parts[k].first : saved_parts[k].first;
                            break;
                        }
                    const std::string message =
                        "[RESTART] the record was saved from a model that differs from this one "
                        "in " +
                        where +
                        "; a continued run may change only its end date and the "
                        "time series after the record";
                    require(false, message.c_str());
                }
                continuation_restore_ = router_.accept_continuation_model_ = true;
            }
        }
#ifdef OPENSWMM_HAS_2D
        require(!engine_source_history_,
                "Restore the engine checkpoint before attaching its source history.");
#endif
        checkCheckpointBoundary();
#ifdef OPENSWMM_HAS_2D
        require(checkpoint_file_outputs_ == (!binary_file.empty() && !mesh_file.empty()),
                "Checkpoint file-output profile differs.");
        require(
            bool(engine_source_stream_) == !stream_contract.empty(),
            "Stream checkpoints require their fresh stream destination; old checkpoints require no stream.");
        std::unique_ptr<twoD::EngineSourceResultStream::PreparedRestore> prepared_stream;
        if (engine_source_stream_)
            prepared_stream = engine_source_stream_->prepareRestore(
                stream_contract, !binary_file.empty()
                                     ? whole_binding
                                     : twoD::EngineSourceResultStream::fingerprint(checkpoint));
#else
        require(stream_contract.empty() && binary_file.empty() && mesh_file.empty(),
                "Source stream/file checkpoint support unavailable.");
#endif
        Archive in(std::move(checkpoint));
        std::string magic, model, bytes;
        uint32_t version = 0, crc = 0;
        in(magic, version, model, crc, bytes);
        in.finish();
        const bool files = !binary_file.empty();
        uint32_t expected_version = 103;
#ifdef OPENSWMM_HAS_2D
        if (surface_router_.isActive())
            expected_version =
                surface_router_.paired_water_checkpoint_ ? 3004
                : live_passive_exchange_
                    ? (live_passive_exchange_->receipts().changingVolume() ? 3005 : 3003)
                : source_delivery_ ? 105
                                   : 104;
        if (surface_router_.runtimeWaterCheckpointing())
            expected_version += 20;
        if (runtime_water_driver_)
            expected_version += 40;
#endif
        if (checkpoint_output_ && !files)
            expected_version += 3;
#ifdef OPENSWMM_HAS_2D
        if (checkpoint_surface_output_ && !files)
            expected_version += 6;
#endif
        if (ctx_.options.heat_transport)
            expected_version += 180;
        else if (ctx_.options.water_age)
            expected_version += 100;
        if (ctx_.reactions.configured)
            expected_version += 1000;
        const bool forced = version == expected_version + forcingVersion;
        if (forced)
            expected_version += forcingVersion;
        require(magic == magicName && version == expected_version &&
                    (model == checkpoint_model_ || continuation_restore_) && crc == checksum(bytes),
                "Engine checkpoint format/model/checksum differs.");
        RestartState state(*this);
        state.forcing_profile = forced;
        Archive payload(std::move(bytes));
        state.archive(payload);
        std::string hydraulic;
        payload(hydraulic);
#ifdef OPENSWMM_HAS_2D
        std::string delivery;
        if (source_delivery_)
            payload(delivery);
        std::string driver;
        if (runtime_water_driver_)
            payload(driver);
#endif
        std::string output;
        if (checkpoint_output_ && !files)
            payload(output);
        std::string mesh_output;
#ifdef OPENSWMM_HAS_2D
        if (checkpoint_surface_output_ && !files)
            payload(mesh_output);
#endif
        payload.finish();
        state.validate(*this);
        if (state.reaction_profile) {
            auto staging_context = ctx_;
            state.prepared_ard = std::make_unique<transport::ArdEngine>();
            state.prepared_lard = std::make_unique<lard::LagrangianSolver>();
            state.prepared_ard->restoreCheckpointState(state.ard_bytes, staging_context);
            state.prepared_lard->restoreCheckpointState(state.lard_bytes, staging_context);
        }
        if (inspection) {
            summary.engine_seconds = state.boundary[0];
            summary.engine_date = state.boundary[1];
            summary.start_date = ctx_.options.start_date;
            summary.report_start_date = ctx_.options.report_start;
            summary.next_report_seconds = state.boundary[4] / 1000;
            summary.file_outputs = !binary_file.empty();
            if (checkpoint_output_)
                summary.binary = inspectReports(binary_file.empty() ? output : binary_file, false,
                                                ctx_, state.boundary[4]);
#ifdef OPENSWMM_HAS_2D
            if (checkpoint_surface_output_)
                summary.mesh = inspectReports(mesh_file.empty() ? mesh_output : mesh_file, true,
                                              ctx_, state.boundary[4]);
            if (prepared_stream) {
                summary.detailed_sources = engine_source_stream_->detailed();
                summary.source_prefix_bytes = prepared_stream->cursor.bytes;
                summary.source_frames = prepared_stream->cursor.frames;
                Archive a(stream_contract);
                std::string path, cursor;
                uint64_t anchor, whole;
                a(path, cursor, anchor, whole);
                a.finish();
                summary.companions.push_back({CheckpointInspection::Companion::Role::Source, path,
                                              summary.source_prefix_bytes});
            }
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
            if (summary.file_outputs)
                for (const auto& item : std::array<std::pair<std::string, bool>, 2>{
                         {{binary_file, false}, {mesh_file, true}}}) {
                    FileOutputContract contract(item.first, item.second);
                    summary.companions.push_back(
                        {item.second ? CheckpointInspection::Companion::Role::Mesh
                                     : CheckpointInspection::Companion::Role::Binary,
                         io::path_utf8(contract.file.path), contract.file.bytes});
                }
#endif
#endif
        }
#ifdef OPENSWMM_HAS_2D
        std::unique_ptr<WaterDriver::PreparedRestore> prepared_driver;
        if (runtime_water_driver_) {
            if (inspection)
                summary.driver = CheckpointInspection::Driver{};
            prepared_driver =
                prepareDriver(*runtime_water_driver_, state.boundary[0], hydraulic,
                              std::move(driver), inspection ? &*summary.driver : nullptr);
        }
#endif
        std::shared_ptr<DefaultOutputPlugin::PreparedCheckpoint> prepared_output;
        std::function<void()> publish_output;
        // The report the saving run wrote at the record's own time read the rain that starts then,
        // which its series did not hold; the continued model's does (refreshGageLookahead), so the
        // report gets the rainfall the uninterrupted run wrote. Everything else in it is the same.
        const auto rewrite_report_rain = [&] {
            const double last_ms = ctx_.next_report_ms - 1000.0 * ctx_.options.report_step;
            if (!continuation_restore_ || !checkpoint_output_ || files ||
                ctx_.n_subcatches() == 0 || std::abs(last_ms - ctx_.elapsed_ms) >= 0.5)
                return;
            const double date =
                datetime::addSeconds(ctx_.options.start_date, (last_ms + 1.0) / 1000.0);
            if (date < ctx_.options.report_start)
                return;
            // As postOutputSnapshot: the gage's report rainfall in its own units, and the
            // float32 area-weighted system sum over the round-tripped areas.
            std::vector<double> rain(static_cast<std::size_t>(ctx_.n_subcatches()), 0.0);
            const double ucf_land = ucf::UCF(ucf::LANDAREA, ctx_.options);
            float total_area = 0.0f, a_rain = 0.0f;
            for (int i = 0; i < ctx_.n_subcatches(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                const int g = ctx_.subcatches.gage[ui];
                rain[ui] =
                    g >= 0 && g < ctx_.n_gages() ? gage::getReportRainfall(ctx_, g, date) : 0.0;
                const double area = (ctx_.subcatches.area[ui] / ucf_land) * ucf_land;
                total_area += static_cast<float>(area);
                a_rain += static_cast<float>(static_cast<float>(rain[ui]) * area);
            }
            if (total_area > 0.0)
                a_rain /= total_area;
            require(io_thread_.flush() == 0, "Cannot rewrite the report after failed writes.");
            binary_output_plugin_->rewriteLastReportRain(rain, a_rain);
        };
        if (checkpoint_output_) {
            require(io_thread_.flush() == 0, "Cannot restore failed output writes.");
            // A continued run writes the report at the record's own time itself: it reads the
            // rain that starts then, which the saving run's series did not hold.
            prepared_output = files ? binary_output_plugin_->prepareFileCheckpoint(
                                          ctx_, state.boundary[4], binary_file)
                                    : binary_output_plugin_->prepareCheckpoint(
                                          ctx_, state.boundary[4], std::move(output));
            publish_output = [&] { binary_output_plugin_->installCheckpoint(*prepared_output); };
        }
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        std::shared_ptr<twoD::Default2DOutputPlugin::PreparedCheckpoint> prepared_mesh;
        if (checkpoint_surface_output_) {
            require(io_thread_.flush() == 0, "Cannot restore failed mesh writes.");
            SimulationSnapshot snap;
            fillSurfaceSnapshot(snap);
            snap.sim_time = state.boundary[0];
            twoD::SourceResultHistory initial;
            if (source_stage_) {
                const auto error = initial.append(*source_stage_);
                require(error.empty(), error.c_str());
            }
            prepared_mesh = files ? surface_output_plugin_->prepareFileCheckpoint(
                                        ctx_, state.boundary[4], snap, mesh_file)
                                  : surface_output_plugin_->prepareCheckpoint(
                                        ctx_, state.boundary[4], snap,
                                        source_stage_ ? &initial : nullptr, std::move(mesh_output));
            publish_output = [&] {
                if (!prepared_output) {
                    surface_output_plugin_->installCheckpoint(*prepared_mesh);
                    return;
                }
                std::lock_guard<std::recursive_mutex> lock(io::resultHdf5Mutex());
                io::CheckpointOutputPublication publication(
                    {binary_output_plugin_->checkpointPublication(*prepared_output),
                     surface_output_plugin_->checkpointPublication(*prepared_mesh)});
                publication.publish();
                binary_output_plugin_->adoptCheckpoint(*prepared_output);
                surface_output_plugin_->adoptCheckpoint(*prepared_mesh);
            };
        }
#endif
#ifdef OPENSWMM_HAS_2D
        if (prepared_stream && !inspection) {
            std::vector<io::CheckpointOutputPublication::Output> outputs;
            if (prepared_output)
                outputs.push_back(binary_output_plugin_->checkpointPublication(*prepared_output));
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
            if (prepared_mesh)
                outputs.push_back(surface_output_plugin_->checkpointPublication(*prepared_mesh));
#endif
            outputs.push_back(prepared_stream->publication);
            publish_output = [&, outputs = std::move(outputs)] {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
                std::lock_guard<std::recursive_mutex> lock(io::resultHdf5Mutex());
#endif
                io::CheckpointOutputPublication publication(outputs);
                publication.publish();
                if (prepared_output)
                    binary_output_plugin_->adoptCheckpoint(*prepared_output);
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
                if (prepared_mesh)
                    surface_output_plugin_->adoptCheckpoint(*prepared_mesh);
#endif
                engine_source_stream_->adopt(*prepared_stream);
            };
        }
        if (surface_router_.isActive()) {
            std::function<void()> before_install;
            if (publish_output || prepared_driver)
                before_install = [&] {
                    if (publish_output)
                        publish_output();
                    if (prepared_driver)
                        prepared_driver->install();
                };
            std::optional<runoff::SourceWaterDeliveryBridge> bridge;
            std::function<void(const runoff::SourceWaterDriver&)> validate_source;
            if (source_delivery_) {
                bridge = *source_delivery_;
                validate_source = [&](const auto& source) {
                    Archive a(std::move(delivery));
                    bridge->checkpoint(a, false, source);
                    a.finish();
                    state.validateSource(*this, source, *bridge);
                };
            }
            auto error = surface_router_.loadCheckpointBytes(
                ctx_, std::move(hydraulic), &state.boundary, &state.gages.rainfall,
                &state.balance.routing_final_storage, state.stats.sum_iterations > 0,
                bridge ? &validate_source : nullptr,
                before_install && !inspection ? &before_install : nullptr,
                inspection ? &summary.completed_source_seconds.emplace() : nullptr, &state.climate,
                &state.heat);
            require(error.empty(), error.c_str());
            if (inspection) {
                if (prepared_stream)
                    require(*summary.completed_source_seconds == prepared_stream->latest.source_end,
                            "Inspected source clocks differ.");
                *inspection = std::move(summary);
                return {};
            }
            if (bridge) {
                static_assert(std::is_nothrow_move_assignable_v<runoff::SourceWaterDeliveryBridge>);
                *source_delivery_ = std::move(*bridge);
            }
            state.install(*this);
            if (continuation_restore_)
                gage::refreshGageLookahead(ctx_);
            rewrite_report_rain();
            return {};
        }
#endif
        auto routing = router_.prepareCheckpointBytes(ctx_, std::move(hydraulic), &state.boundary);
        if (state.boundary[0] > 0)
            Router::validateSessionStorage(routing, ctx_, state.balance.routing_final_storage,
                                           state.stats.sum_iterations > 0);
        if (inspection) {
            *inspection = std::move(summary);
            return {};
        }
        // All throwing parse/model/shape/ledger checks precede installation.
        if (prepared_output)
            publish_output();
        router_.installCheckpoint(ctx_, std::move(routing));
        state.install(*this);
        if (continuation_restore_)
            gage::refreshGageLookahead(ctx_);
        rewrite_report_rain();
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}

#ifdef OPENSWMM_HAS_2D
namespace {
struct MaterialPairArchive {
    std::uint32_t version;
    std::string model, body;
};
MaterialPairArchive materialPairArchive(const std::string& bytes) {
    require(!bytes.empty() && bytes.size() <= maxBytes,
            "Material pair archive exceeds its size bound.");
    Archive envelope(bytes);
    std::string magic;
    std::uint32_t endian, word, crc;
    MaterialPairArchive out;
    envelope(magic, out.version, endian, word, out.model, crc, out.body);
    envelope.finish();
    require(magic == "OpenSWMM material network/surface numerical checkpoint" &&
                (out.version == 1 || out.version == 2) && endian == 0x01020304 &&
                word == sizeof(long) && !out.model.empty() && !out.body.empty() &&
                crc == checksum(out.body),
            "Material pair format/platform/checksum differs.");
    return out;
}
struct MaterialSplitState {
    std::uint64_t sequence;
    bool report_flush;
    double output_start, output_dt, prepared_dt, requested_dt, weather_since;
    std::vector<SplitGageSample> weather;
    explicit MaterialSplitState(const SplitExecution& s)
        : sequence(s.sequence), report_flush(s.report_flush), output_start(s.output_start),
          output_dt(s.output_dt), prepared_dt(s.prepared_dt), requested_dt(s.requested_dt),
          weather_since(s.weather_since), weather(s.weather) {}
    void archive(Archive& a) {
        a(sequence, report_flush, output_start, output_dt, prepared_dt, requested_dt,
          weather_since);
        a.sequence(weather, [&](auto& w) {
            a(w.start);
            a.fixed(w.rates);
        });
        require(weather.size() <= 4096, "Material weather history exceeds its bound.");
    }
    void validate(double time) const {
        require(sequence < std::numeric_limits<std::uint64_t>::max() / 2 &&
                    ((time == 0) == (sequence == 0)),
                "Material checkpoint phase sequence differs.");
        for (double value : {output_start, output_dt, prepared_dt, requested_dt})
            require(std::isfinite(value) && value >= 0 && value <= time,
                    "Material checkpoint split clock differs.");
        require(std::isfinite(weather_since) && weather_since >= -1 && weather_since <= time,
                "Material weather cursor differs.");
        double previous = -1;
        for (const auto& w : weather) {
            require(w.rates.empty() && w.start >= 0 && w.start <= time && w.start >= previous,
                    "Material weather journal differs.");
            previous = w.start;
        }
    }
    void install(SplitExecution& s) noexcept {
        s.sequence = sequence;
        s.report_flush = report_flush;
        s.output_start = output_start;
        s.output_dt = output_dt;
        s.prepared_dt = prepared_dt;
        s.requested_dt = requested_dt;
        s.weather_since = weather_since;
        s.weather = std::move(weather);
    }
};
void materialContext(const SimulationContext& model, SimulationContext& c,
                     const std::array<double, 6>& clocks) {
    for (const auto& n : model.node_names.names())
        c.node_names.add(n);
    for (const auto& n : model.pollutant_names.names())
        c.pollutant_names.add(n);
    c.allocate_objects();
    c.options = model.options;
    c.pollutants = model.pollutants;
    c.nodes = model.nodes;
    c.node_subtypes = model.node_subtypes;
    c.coupled_node = model.coupled_node;
    c.mass_balance_2d = model.mass_balance_2d;
    c.current_time = clocks[0];
    c.current_date = clocks[1];
    c.elapsed_ms = clocks[2];
    c.old_elapsed_ms = clocks[3];
    c.next_report_ms = clocks[4];
    c.climate_state.evap_rate = clocks[5];
}
void materialMirrors(const SimulationContext& n, const SimulationContext& s) {
#define MIRROR(v)                                                                                  \
    require(n.nodes.v == s.nodes.v, "Material mirrored native node columns differ: " #v);
    MIRROR(head)
    MIRROR(depth)
    MIRROR(volume)
    MIRROR(full_volume)
    MIRROR(rpt_full_volume)
    MIRROR(ponded_area)
    MIRROR(inflow)
    MIRROR(outflow)
    MIRROR(coupling_inflow)
    MIRROR(lat_flow)
    MIRROR(coupling_queue)
    MIRROR(coupling_volume)
    MIRROR(conc)
#undef MIRROR
}
void materialWaterHistory(const quality::PeerPassiveStorageFunding& owner,
                          const SimulationContext& surface, double to_native, double to_si) {
    double incoming = 0, outgoing = 0;
    for (const auto& receipt : owner.receipts().receipts()) {
        std::vector<double> booked(surface.n_nodes(), 0);
        std::vector<unsigned char> seen(booked.size(), 0);
        for (const auto& p : receipt.proof.points)
            booked.at(p.node) += p.exchange_si * to_native;
        // Native updateMassBalance deduplicates in physical point order and
        // converts the already accumulated native per-node booking back to SI.
        for (const auto& p : receipt.proof.points)
            if (!seen.at(p.node)) {
                seen[p.node] = 1;
                const double volume = booked[p.node] * to_si;
                if (volume > 0)
                    outgoing += volume;
                else
                    incoming += -volume;
            }
    }
    require(incoming == surface.mass_balance_2d.coupling_1d_to_2d_in &&
                outgoing == surface.mass_balance_2d.coupling_2d_to_1d_out,
            "Material surface directional water history differs from native bookings.");
}
}
#endif
std::string SWMMEngine::validateMaterialPairCheckpointEnvelope(const std::string& bytes) {
#ifdef OPENSWMM_HAS_2D
    try {
        materialPairArchive(bytes);
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
#else
    return "Material pair checkpoint requires the surface build.";
#endif
}
bool SWMMEngine::materialPairCheckpointAccessReady(bool attached) const noexcept {
    if (!split_ || !split_->material || split_->role != SWMM_SPLIT_NETWORK ||
        !split_->material_pair)
        return false;
    const auto& p = *split_->material_pair;
    const auto* peer = p.surface;
    if (p.network != this || !peer || !peer->split_ ||
        peer->split_->material_pair != split_->material_pair || p.active || p.transporting)
        return false;
    if (attached && (!p.checkpoint_enabled || !p.checkpoint_accepted))
        return false;
    for (const auto* e : {this, peer})
        if (e->ctx_.state != EngineState::RUNNING || e->ctx_.error_code || e->step_active_ ||
            e->runtime_pipeline_ || e->split_->reporting || e->split_->awaiting_report ||
            e->split_->material_acceptance_pending || e->split_->failed || e->split_->finished ||
            e->split_->material_finalized)
            return false;
    return true;
}
std::string SWMMEngine::prepareMaterialPairOutputCheckpointing() {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    if (!split_ || !split_->material ||
        (split_->role != SWMM_SPLIT_NETWORK && split_->role != SWMM_SPLIT_SURFACE) ||
        split_->material_pair || ctx_.state != EngineState::INITIALIZED || step_active_ ||
        runtime_pipeline_ || checkpoint_output_ || checkpoint_surface_output_ ||
        checkpoint_enabled_)
        return "Prepare each configured material output role once before start.";
    return split_->role == SWMM_SPLIT_NETWORK ? prepareOutputCheckpointing()
                                              : prepareSurfaceOutputCheckpointing();
#else
    return "Material output checkpoint requires HDF5 output support.";
#endif
}
std::string SWMMEngine::materialPairModel() const {
#ifndef OPENSWMM_HAS_2D
    throw std::invalid_argument("Material pair checkpoint requires the surface build.");
#else
    const auto& peer = *split_->material_pair->surface;
    Archive a;
    std::string marker = "closed material network/surface numerical pair v1";
    auto network = checkpointModel(), surface = peer.checkpointModel(),
         mesh = peer.surface_router_.liveCheckpointModel(peer.ctx_);
    auto input = split_->model;
    auto footprint = peer.ctx_.nodes.ponded_area;
    auto depth = peer.ctx_.nodes.full_depth;
    auto initial_water = peer.ctx_.mass_balance_2d.init_storage;
    if (split_->material_pair->checkpoint_outputs)
        marker = "closed material network/surface numerical pair with outputs v2";
    a(marker, input, network, surface, mesh, footprint, depth, initial_water);
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
    if (split_->material_pair->checkpoint_outputs) {
        std::lock_guard<std::recursive_mutex> lock(io::resultHdf5Mutex());
        const auto& w = *peer.surface_output_plugin_;
        auto compressed = w.compression_;
        auto vars = w.report_vars_;
        auto filter = w.species_filter_;
        auto cadence = w.report_2d_step_days_;
        const auto equal = H5Tequal(w.storage_type_, H5T_IEEE_F32LE);
        require(equal >= 0, "Cannot inspect material mesh precision.");
        bool single = equal > 0;
        a(compressed, vars, filter, cadence, single);
    }
#endif
    return a.bytes();
#endif
}
void SWMMEngine::checkMaterialPairBoundary() const {
#ifndef OPENSWMM_HAS_2D
    throw std::invalid_argument("Material pair checkpoint requires the surface build.");
#else
    require(split_ && split_->role == SWMM_SPLIT_NETWORK && split_->material &&
                split_->material_pair,
            "Material checkpoint requires its bound network role.");
    const auto& pair = *split_->material_pair;
    auto* surface = pair.surface;
    require(pair.checkpoint_enabled && pair.checkpoint_accepted && pair.network == this &&
                surface && surface->split_ &&
                surface->split_->material_pair == split_->material_pair && !pair.active &&
                !pair.transporting,
            "Material checkpoint requires an acknowledged inactive pair.");
    for (const auto* e : {this, static_cast<const SWMMEngine*>(surface)}) {
        const auto& s = *e->split_;
        require(
            e->ctx_.state == EngineState::RUNNING && !e->ctx_.error_code && !e->step_active_ &&
                !e->runtime_pipeline_ && e->exchange_target_ < 0 && !e->checkpoint_enabled_ &&
                !e->process_component_host_ && !e->live_passive_exchange_ && !e->source_delivery_ &&
                !e->source_stage_ && !e->runtime_water_driver_ && !e->engine_source_stream_ &&
                !e->engine_source_history_ && e->ctx_.plugin_specs.empty() && !s.failed &&
                s.geometry && s.material && s.settled_reports && !s.finished &&
                !s.material_finalized && !s.material_acceptance_pending && !s.awaiting_report &&
                !s.reporting && !s.routing_prepared && !s.source_prepared && !s.lid_prepared &&
                !s.lid_trial && !s.source_count && !s.aquifer && !s.spatial_sources &&
                s.lid_nodes.empty() && s.mapped_outfalls.empty(),
            "Material checkpoint has unsupported outputs, providers or unfinished native work.");
        if (!pair.checkpoint_outputs)
            require(!e->save_results_ && !e->surface_output_plugin_ &&
                        e->surface_router_.options_.output_file.empty(),
                    "Material outputs-off checkpoint has an output writer.");
        else {
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
            require(
                !e->ctx_.options.rpt_averages && e->rpt_path_.empty() &&
                    e->plugins_.output_plugins().size() == 1,
                "Material output checkpoint excludes averaging, text reports and extra writers.");
            if (e == this)
                require(
                    e->save_results_ && e->checkpoint_output_ && !e->checkpoint_surface_output_ &&
                        e->binary_output_plugin_ && e->binary_output_plugin_->checkpoint_fresh_ &&
                        e->binary_output_plugin_->out_file_ &&
                        e->plugins_.output_plugins().front() == e->binary_output_plugin_ &&
                        !e->surface_output_plugin_,
                    "Material network checkpoint requires its prepared built-in binary writer.");
            else
                require(!e->save_results_ && !e->checkpoint_output_ &&
                            e->checkpoint_surface_output_ && e->surface_output_plugin_ &&
                            e->surface_output_plugin_->checkpoint_fresh_ &&
                            e->surface_output_plugin_->checkpoint_material_ &&
                            e->plugins_.output_plugins().front() == e->surface_output_plugin_,
                        "Material surface checkpoint requires its prepared pollutant mesh writer.");
#else
            require(false, "Material output checkpoint requires HDF5 output support.");
#endif
        }
        RestartState state(*e);
        state.validate(*e);
    }
    require(surface->split_->role == SWMM_SPLIT_SURFACE &&
                split_->sequence == surface->split_->sequence &&
                ctx_.current_time == surface->ctx_.current_time &&
                ctx_.elapsed_ms == surface->ctx_.elapsed_ms &&
                ctx_.current_date == surface->ctx_.current_date &&
                ctx_.next_report_ms == surface->ctx_.next_report_ms &&
                ctx_.nodes.conc == surface->ctx_.nodes.conc &&
                ctx_.coupling_delivery_remaining == surface->ctx_.coupling_delivery_remaining &&
                pair.checkpoint_model == materialPairModel(),
            "Material pair model or accepted role boundary differs.");
    std::string routing;
    auto error = router_.checkpointBytes(ctx_, routing);
    require(error.empty(), error.c_str());
    materialMirrors(ctx_, surface->ctx_);
    if (ctx_.current_time > 0) {
        SimulationContext a, b;
        a.mass_balance_2d = ctx_.mass_balance_2d;
        b.mass_balance_2d = surface->ctx_.mass_balance_2d;
        Archive first, second;
        twoD::SurfaceRouter2D::checkpointMaterialBalance(first, a);
        twoD::SurfaceRouter2D::checkpointMaterialBalance(second, b);
        require(first.bytes() == second.bytes(), "Material role surface balances differ.");
    }
    quality::PeerPassiveStorageCheckpoint::save(*split_->material_issuer,
                                                *surface->split_->material_producer);
    materialWaterHistory(*split_->material_issuer, surface->ctx_,
                         surface->surface_router_.options_.flow_2d_to_1d,
                         surface->surface_router_.options_.vol_1d_to_2d);
    surface->surface_router_.validateMaterialCheckpoint(
        surface->ctx_, *surface->split_->material_producer, pair.initial_material,
        pair.initial_loss, pair.initial_gain, split_->material_issuer->lastWindow(),
        pair.checkpoint_outputs, split_->material_issuer->reportPublishedAt(ctx_.elapsed_ms));
#endif
}
std::string SWMMEngine::enableMaterialPairCheckpoint(bool outputs) {
#ifndef OPENSWMM_HAS_2D
    return "Material pair checkpoint requires the surface build.";
#else
    bool attached = false;
    bool old_owned = router_.checkpoint_owned_session_;
    try {
        require(materialPairCheckpointAccessReady(false) && split_->role == SWMM_SPLIT_NETWORK &&
                    split_->material_pair && split_->material_pair->surface &&
                    !split_->material_pair->checkpoint_enabled && !router_.checkpoint_context_ &&
                    ctx_.current_time == 0 &&
                    split_->material_pair->surface->ctx_.current_time == 0,
                "Attach material checkpoints to a fresh bound pair only.");
        require(ctx_.coupled_lid_nodes.empty(),
                "Material pair checkpoints do not carry sealed-lid state (2D-coupled nodes with "
                "SurDepth > 0).");
        auto& pair = *split_->material_pair;
        auto& peer = *pair.surface;
#ifndef OPENSWMM_HAS_2D_HDF5_OUTPUT
        require(!outputs, "Material output checkpoint requires HDF5 output support.");
#else
        require(!outputs || (checkpoint_output_ && peer.checkpoint_surface_output_ &&
                             peer.surface_output_plugin_),
                "Prepare both material output writers before start.");
#endif
        router_.checkpoint_owned_session_ = true;
        router_.enableCheckpointing(ctx_);
        attached = true;
        pair.checkpoint_outputs = outputs;
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        if (outputs)
            peer.surface_output_plugin_->checkpoint_material_ = true;
#endif
        const auto& tr = peer.surface_router_.state_.transport;
        pair.initial_material = tr.totalIncludingLedgers(0);
        pair.initial_loss = tr.lost_coupling.at(0);
        pair.initial_gain = tr.gained_coupling.at(0);
        pair.checkpoint_model = materialPairModel();
        pair.checkpoint_enabled = pair.checkpoint_accepted = true;
        checkMaterialPairBoundary();
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        if (outputs) {
            require(io_thread_.flush() == 0 && peer.io_thread_.flush() == 0,
                    "Cannot attach failed material writers.");
            binary_output_plugin_->checkpointBytes(ctx_, ctx_.next_report_ms);
            SimulationSnapshot snap;
            peer.fillSurfaceSnapshot(snap);
            snap.sim_time = peer.ctx_.current_time;
            peer.surface_output_plugin_->checkpointBytes(peer.ctx_, peer.ctx_.next_report_ms, snap);
        }
#endif
        material_checkpoint_network_ = true;
        return {};
    } catch (const std::exception& e) {
        if (attached && split_ && split_->material_pair) {
            auto& p = *split_->material_pair;
            p.checkpoint_enabled = false;
            p.checkpoint_accepted = false;
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
            if (p.checkpoint_outputs && p.surface && p.surface->surface_output_plugin_)
                p.surface->surface_output_plugin_->checkpoint_material_ = false;
#endif
            p.checkpoint_outputs = false;
        }
        if (attached) {
            router_.checkpoint_context_ = nullptr;
            router_.checkpoint_model_.clear();
            router_.checkpoint_ready_ = false;
            material_checkpoint_network_ = false;
        }
        router_.checkpoint_owned_session_ = old_owned;
        return e.what();
    }
#endif
}
std::string SWMMEngine::materialPairCheckpointBytes(std::string& result) const {
    try {
        checkMaterialPairBoundary();
#ifdef OPENSWMM_HAS_2D
        const auto& pair = *split_->material_pair;
        auto& peer = *pair.surface;
        RestartState network(*this), surface(peer);
        Archive payload;
        std::string role = "network";
        payload(role);
        network.archive(payload);
        role = "surface";
        payload(role);
        surface.archive(payload);
        std::string routing;
        auto error = router_.checkpointBytes(ctx_, routing);
        require(error.empty(), error.c_str());
        payload(routing);
        auto nodes = peer.ctx_.nodes;
        // Same absent no-LID history canonicalization as the native Router.
        if (nodes.lid_drain_qual_load_old.empty())
            nodes.lid_drain_qual_load_old.assign(std::size_t(peer.ctx_.n_nodes()), 0.);
        Router::checkpointNodeColumns(payload, nodes, true);
        auto footprint = nodes.ponded_area;
        double delivery = ctx_.coupling_delivery_remaining,
               peer_delivery = peer.ctx_.coupling_delivery_remaining;
        auto balance = ctx_.mass_balance_2d;
        SimulationContext balance_context;
        balance_context.mass_balance_2d = balance;
        twoD::SurfaceRouter2D::checkpointMaterialBalance(payload, balance_context);
        balance_context.mass_balance_2d = peer.ctx_.mass_balance_2d;
        twoD::SurfaceRouter2D::checkpointMaterialBalance(payload, balance_context);
        payload(footprint, delivery, peer_delivery);
        auto mesh =
            peer.surface_router_.materialCheckpointBytes(peer.ctx_, pair.checkpoint_outputs);
        auto owners = quality::PeerPassiveStorageCheckpoint::save(*split_->material_issuer,
                                                                  *peer.split_->material_producer);
        payload(mesh, owners);
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        if (pair.checkpoint_outputs) {
            require(io_thread_.flush() == 0 && peer.io_thread_.flush() == 0,
                    "Cannot checkpoint failed material output writes.");
            auto binary = binary_output_plugin_->checkpointBytes(ctx_, ctx_.next_report_ms);
            SimulationSnapshot snap;
            peer.fillSurfaceSnapshot(snap);
            snap.sim_time = peer.ctx_.current_time;
            auto surface_output = peer.surface_output_plugin_->checkpointBytes(
                peer.ctx_, peer.ctx_.next_report_ms, snap);
            Archive output;
            std::string label = "OpenSWMM material pair output prefixes v1";
            output(label, binary, surface_output);
            auto output_bytes = output.bytes();
            payload(output_bytes);
        }
#endif
        MaterialSplitState n(*split_), s(*peer.split_);
        n.archive(payload);
        s.archive(payload);
        auto first = split_->identity, second = peer.split_->identity;
        payload(first, second);
        auto bytes = payload.bytes(), model = pair.checkpoint_model;
        std::string magic = "OpenSWMM material network/surface numerical checkpoint";
        std::uint32_t version = pair.checkpoint_outputs ? 2 : 1, endian = 0x01020304,
                      word = sizeof(long), crc = checksum(bytes);
        Archive out;
        out(magic, version, endian, word, model, crc, bytes);
        require(out.bytes().size() <= maxBytes, "Material pair checkpoint exceeds its size bound.");
        result = out.bytes();
        return {};
#else
        return "Material pair checkpoint requires the surface build.";
#endif
    } catch (const std::exception& e) {
        return e.what();
    }
}
std::string SWMMEngine::restoreMaterialPairCheckpoint(const std::string& bytes,
                                                      double expected_seconds) {
    try {
        checkMaterialPairBoundary();
#ifdef OPENSWMM_HAS_2D
        auto& pair = *split_->material_pair;
        auto& peer = *pair.surface;
        require(ctx_.current_time == 0 && peer.ctx_.current_time == 0 && split_->sequence == 0 &&
                    peer.split_->sequence == 0,
                "Material pair restore requires two fresh bound targets.");
        auto envelope = materialPairArchive(bytes);
        require(envelope.version == (pair.checkpoint_outputs ? 2u : 1u) &&
                    envelope.model == pair.checkpoint_model,
                "Material pair model/output mode differs.");
        RestartState n(*this), s(peer);
        Archive in(std::move(envelope.body));
        std::string role;
        in(role);
        require(role == "network", "Material checkpoint network role differs.");
        n.archive(in);
        in(role);
        require(role == "surface", "Material checkpoint surface role differs.");
        s.archive(in);
        n.validate(*this);
        s.validate(peer);
        require(n.boundary == s.boundary, "Material incoming role clocks differ.");
        require(expected_seconds == -1 ||
                    (std::isfinite(expected_seconds) && expected_seconds >= 0 &&
                     expected_seconds == n.boundary[2] / 1000.0),
                "Material component/native accepted seconds differ.");
        std::string routing;
        in(routing);
        auto prepared_router =
            router_.prepareCheckpointBytes(ctx_, std::move(routing), &n.boundary);
        SimulationContext incoming, source;
        materialContext(ctx_, incoming, n.boundary);
        materialContext(peer.ctx_, source, s.boundary);
        Router::copyCheckpointContext(prepared_router, incoming);
        if (source.nodes.lid_drain_qual_load_old.empty())
            source.nodes.lid_drain_qual_load_old.assign(std::size_t(source.n_nodes()), 0.);
        Router::checkpointNodeColumns(in, source.nodes, true);
        for (double value : source.nodes.lid_drain_qual_load_old)
            require(value == 0, "Material source contains unowned old LID quality load.");
        twoD::SurfaceRouter2D::checkpointMaterialBalance(in, incoming);
        twoD::SurfaceRouter2D::checkpointMaterialBalance(in, source);
        require(source.mass_balance_2d.init_storage == peer.ctx_.mass_balance_2d.init_storage,
                "Material surface initial water differs from its fresh model anchor.");
        std::vector<double> footprint;
        in(footprint, incoming.coupling_delivery_remaining, source.coupling_delivery_remaining);
        require(footprint == peer.ctx_.nodes.ponded_area &&
                    incoming.coupling_delivery_remaining == source.coupling_delivery_remaining,
                "Material decoded footprint/delivery differs.");
        for (int node = 0; node < source.n_nodes(); ++node)
            require(source.nodes.volume[node] > 0 && source.nodes.old_volume[node] >= 0 &&
                        source.nodes.depth[node] > 0 && source.nodes.conc[node] >= 0 &&
                        source.nodes.conc_old[node] >= 0 &&
                        source.nodes.full_volume[node] == peer.ctx_.nodes.full_volume[node] &&
                        source.nodes.rpt_full_volume[node] ==
                            peer.ctx_.nodes.rpt_full_volume[node] &&
                        std::abs(source.nodes.head[node] - source.nodes.invert_elev[node] -
                                 source.nodes.depth[node]) <=
                            1e-11 * std::max(1., std::abs(source.nodes.head[node])),
                    "Invalid material source native node inventory.");
        materialMirrors(incoming, source);
        SimulationContext balances;
        Archive first_balance, second_balance;
        balances.mass_balance_2d = incoming.mass_balance_2d;
        twoD::SurfaceRouter2D::checkpointMaterialBalance(first_balance, balances);
        balances.mass_balance_2d =
            n.boundary[0] > 0 ? source.mass_balance_2d : ctx_.mass_balance_2d;
        twoD::SurfaceRouter2D::checkpointMaterialBalance(second_balance, balances);
        require(first_balance.bytes() == second_balance.bytes(),
                "Material decoded role surface balance differs.");
        if (n.boundary[0] > 0)
            Router::validateSessionStorage(prepared_router, ctx_, n.balance.routing_final_storage,
                                           n.stats.sum_iterations > 0);
        Router::validateJointDelivery(incoming.nodes, ctx_.coupled_node,
                                      incoming.coupling_delivery_remaining);
        std::string mesh, owners;
        in(mesh, owners);
        auto prepared_surface = peer.surface_router_.prepareMaterialCheckpoint(
            source, std::move(mesh), pair.checkpoint_outputs);
        auto prepared_owners = quality::PeerPassiveStorageCheckpoint::prepare(
            split_->material_issuer, peer.split_->material_producer, incoming, source,
            peer.surface_router_.materialCheckpointState(prepared_surface), owners);
        materialWaterHistory(prepared_owners.funding(), source,
                             peer.surface_router_.options_.flow_2d_to_1d,
                             peer.surface_router_.options_.vol_1d_to_2d);
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        std::shared_ptr<DefaultOutputPlugin::PreparedCheckpoint> prepared_binary;
        std::shared_ptr<twoD::Default2DOutputPlugin::PreparedCheckpoint> prepared_mesh_output;
        if (pair.checkpoint_outputs) {
            std::string binary, mesh_output, output_bytes, label;
            in(output_bytes);
            Archive output(std::move(output_bytes));
            output(label, binary, mesh_output);
            output.finish();
            require(label == "OpenSWMM material pair output prefixes v1",
                    "Material output role envelope differs.");
            require(io_thread_.flush() == 0 && peer.io_thread_.flush() == 0,
                    "Cannot restore failed material output writes.");
            prepared_binary =
                binary_output_plugin_->prepareCheckpoint(ctx_, n.boundary[4], std::move(binary));
            SimulationSnapshot snap;
            peer.fillSurfaceSnapshot(snap);
            snap.sim_time = s.boundary[0];
            prepared_mesh_output = peer.surface_output_plugin_->prepareCheckpoint(
                peer.ctx_, s.boundary[4], snap, nullptr, std::move(mesh_output));
        }
#endif
        MaterialSplitState ns(*split_), ss(*peer.split_);
        ns.archive(in);
        ss.archive(in);
        std::uint64_t old_first, old_second;
        in(old_first, old_second);
        in.finish();
        ns.validate(n.boundary[0]);
        ss.validate(s.boundary[0]);
        require(ns.sequence == ss.sequence && old_first && old_second && old_first != old_second,
                "Material archived role sequence/identity differs.");
        auto fresh = [&]() {
            std::uint64_t value;
            do {
                value = quality::PeerPassiveStorageCheckpoint::recoveryIdentity();
            } while (value == old_first || value == old_second || value == split_->identity ||
                     value == peer.split_->identity);
            return value;
        };
        auto first = fresh(), second = fresh();
        while (second == first)
            second = fresh();
        prepared_owners.rekey(first, second, old_first, old_second);
        peer.surface_router_.validateMaterialCheckpoint(
            source, prepared_owners.producer(), pair.initial_material, pair.initial_loss,
            pair.initial_gain, prepared_owners.funding().lastWindow(), pair.checkpoint_outputs,
            prepared_owners.funding().reportPublishedAt(source.elapsed_ms), prepared_surface);
        checkMaterialPairBoundary();
        prepared_owners.validateTarget();
        // Complete validation precedes all publication. Stable target objects,
        // native channels and callbacks survive; only owned runtime is replaced.
        static_assert(std::is_nothrow_move_assignable_v<NodeData> &&
                      std::is_nothrow_copy_assignable_v<SimulationContext::MassBalance2D>);
#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
        std::unique_lock<std::recursive_mutex> output_lock(io::resultHdf5Mutex(), std::defer_lock);
        if (pair.checkpoint_outputs) {
            output_lock.lock();
            io::CheckpointOutputPublication publication(
                {binary_output_plugin_->checkpointPublication(*prepared_binary),
                 peer.surface_output_plugin_->checkpointPublication(*prepared_mesh_output)});
            publication.publish();
            binary_output_plugin_->adoptCheckpoint(*prepared_binary);
            peer.surface_output_plugin_->adoptCheckpoint(*prepared_mesh_output);
        }
#endif
        router_.installCheckpoint(ctx_, std::move(prepared_router));
        n.install(*this);
        peer.ctx_.nodes = std::move(source.nodes);
        s.install(peer);
        peer.surface_router_.installMaterialCheckpoint(peer.ctx_, std::move(prepared_surface));
        ctx_.coupling_delivery_remaining = incoming.coupling_delivery_remaining;
        peer.ctx_.coupling_delivery_remaining = source.coupling_delivery_remaining;
        ctx_.mass_balance_2d = incoming.mass_balance_2d;
        ns.install(*split_);
        ss.install(*peer.split_);
        split_->identity = first;
        split_->peer = second;
        peer.split_->identity = second;
        peer.split_->peer = first;
        prepared_owners.install();
        peer.surface_router_.peer_passive_exchange_ = peer.split_->material_producer.get();
        checkpoint_ready_ = peer.checkpoint_ready_ = false;
        pair.checkpoint_accepted = true;
        return {};
#else
        return "Material pair checkpoint requires the surface build.";
#endif
    } catch (const std::exception& e) {
        return e.what();
    }
}
} // namespace openswmm
