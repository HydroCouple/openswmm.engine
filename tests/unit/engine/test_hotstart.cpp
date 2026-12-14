/**
 * @file      test_hotstart.cpp
 * @brief     Unit tests for the hot start file API.
 *
 * @details Tests:
 *          - HotStartManager::save() + open() round-trip (binary I/O + CRC32)
 *          - Magic header validation
 *          - CRC32 corruption detection
 *          - Preserved node/link/subcatch values after round-trip
 *          - Missing-object handling (warnings, not errors)
 *          - Modification API (set_node_depth, set_link_flow, etc.)
 *          - Flush-on-modify semantics
 *          - C API wrappers (null-guard, bad-path, close-null)
 *
 * @see src/engine/core/HotStartManager.hpp
 * @see include/openswmm/engine/openswmm_hotstart.h
 * @ingroup engine_hotstart
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "../../src/engine/core/HotStartManager.hpp"
#include "../../src/engine/hydraulics/DynamicWave.hpp"
#include "../../src/engine/core/SWMMEngine.hpp"
#include "../../src/engine/core/SimulationContext.hpp"
#include "../../src/engine/hydraulics/Node.hpp"
#include "../../include/openswmm/engine/openswmm_hotstart.h"

namespace fs = std::filesystem;
using openswmm::HotStartManager;
using openswmm::HotStartFile;
using openswmm::SimulationContext;
using openswmm::EngineState;

namespace {

// ============================================================================
// Helpers
// ============================================================================

/** @brief Unique temp file path for each test (deleted in TearDown). */
class TempFile {
public:
    /**
     * @brief Choose an address-derived temporary hotstart artifact path.
     *
     * Combines temp_directory_path with openswmm_test_<this-address>&lt;suffix&gt;; does not reserve/create
     * the file, so address reuse or another process can collide. Filesystem/allocation errors
     * propagate; avoid copying this cleanup owner.
     *
     * @param[in] suffix Raw filename suffix appended to this object's decimal address, default .hs;
     *     must not introduce unintended path components.
     */
    explicit TempFile(const std::string& suffix = ".hs") {
        path_ =
            (fs::temp_directory_path() /
             ("openswmm_test_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) + suffix))
                .string();
    }
    /**
     * @brief Remove the owned temporary-path artifact if possible.
     *
     * Uses error-code remove and ignores errors; caller closes any active file owners before
     * destruction. Does not remove parent directories or sidecar files.
     */
    ~TempFile() {
        std::error_code ec;
        fs::remove(path_, ec);
    }
    /**
     * @brief Borrow the selected temporary artifact path.
     * @return Read-only owner-held string reference, valid only through this TempFile lifetime; no file
     *     existence is guaranteed.
     */
    const std::string& path() const { return path_; }

private:
    std::string path_;
};

/**
 * @brief Build a synthetic running-state context for hotstart serialization tests.
 *
 * Registers/allocates stores, sets native depth/head feet, node volumes ft3, link flow/runoff
 * ft3/s, EPSG:4326 metadata, numeric start/end dates and current_time=86400 s. Marks RUNNING
 * directly to exercise save; does not open/validate/initialize or numerically advance a complete
 * connected model.
 * @return Owned context with J1/J2/OUT1, C1/C2, S1 and fixed diagnostic water state.
 */
static SimulationContext make_test_context() {
    SimulationContext ctx;

    // Options
    ctx.options.start_date = 2460000.5; // arbitrary Julian date
    ctx.options.end_date = 2460001.5;
    ctx.spatial.crs = "EPSG:4326";

    // Register nodes
    ctx.node_names.add("J1");
    ctx.node_names.add("J2");
    ctx.node_names.add("OUT1");

    // Register links
    ctx.link_names.add("C1");
    ctx.link_names.add("C2");

    // Register subcatchments
    ctx.subcatch_names.add("S1");

    // Allocate SoA arrays
    ctx.allocate_objects();

    // Set state
    ctx.nodes.depth[0] = 1.5;
    ctx.nodes.head[0] = 101.5;
    ctx.nodes.volume[0] = 5.0;
    ctx.nodes.depth[1] = 0.8;
    ctx.nodes.head[1] = 100.8;
    ctx.nodes.volume[1] = 2.0;
    ctx.nodes.depth[2] = 0.0;
    ctx.nodes.head[2] = 100.0;
    ctx.nodes.volume[2] = 0.0;

    ctx.links.flow[0] = 3.14;
    ctx.links.depth[0] = 0.9;
    ctx.links.flow[1] = 1.23;
    ctx.links.depth[1] = 0.4;

    ctx.subcatches.runoff[0] = 0.05;

    ctx.current_time = 86400.0; // 1 day in seconds
    ctx.state = EngineState::RUNNING;

    return ctx;
}

// ============================================================================
// Save / open round-trip
// ============================================================================

TEST(HotStartManagerTest, SaveCreatesFile) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr) << HotStartManager::last_io_error();
    delete hs;

    EXPECT_TRUE(fs::exists(tmp.path()));
    EXPECT_GT(fs::file_size(tmp.path()), 16u); // at least magic + version
}

TEST(HotStartManagerTest, OpenReadsBackSavedFile) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* saved = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(saved, nullptr);
    delete saved;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr) << HotStartManager::last_io_error();
    delete loaded;
}

TEST(HotStartManagerTest, FileHasMagicHeader) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    // Read raw bytes and check magic
    std::ifstream f(tmp.path(), std::ios::binary);
    char magic[16] = {};
    f.read(magic, 16);
    EXPECT_EQ(std::memcmp(magic, "OPENSWMM_HS_V1", 15), 0);
}

TEST(HotStartManagerTest, NodeCountPreservedAfterRoundTrip) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->nodes.size(), 3u);
    EXPECT_EQ(loaded->links.size(), 2u);
    EXPECT_EQ(loaded->subcatches.size(), 1u);
    delete loaded;
}

TEST(HotStartManagerTest, NodeDepthPreservedAfterRoundTrip) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);

    EXPECT_DOUBLE_EQ(loaded->nodes[0].depth, 1.5);
    EXPECT_DOUBLE_EQ(loaded->nodes[1].depth, 0.8);
    EXPECT_EQ(loaded->nodes[0].id, "J1");
    EXPECT_EQ(loaded->nodes[2].id, "OUT1");
    delete loaded;
}

TEST(HotStartManagerTest, NodeHeadPreservedAfterRoundTrip) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);
    EXPECT_DOUBLE_EQ(loaded->nodes[0].head, 101.5);
    EXPECT_DOUBLE_EQ(loaded->nodes[1].head, 100.8);
    delete loaded;
}

TEST(HotStartManagerTest, LinkFlowPreservedAfterRoundTrip) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);
    EXPECT_DOUBLE_EQ(loaded->links[0].flow, 3.14);
    EXPECT_DOUBLE_EQ(loaded->links[1].flow, 1.23);
    EXPECT_EQ(loaded->links[0].id, "C1");
    delete loaded;
}

TEST(HotStartManagerTest, SubcatchRunoffPreservedAfterRoundTrip) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);
    EXPECT_DOUBLE_EQ(loaded->subcatches[0].runoff, 0.05);
    EXPECT_EQ(loaded->subcatches[0].id, "S1");
    delete loaded;
}

TEST(HotStartManagerTest, HeaderMetadataPreservedAfterRoundTrip) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->header.version, 1u);
    EXPECT_DOUBLE_EQ(loaded->header.sim_time, 86400.0);
    EXPECT_DOUBLE_EQ(loaded->header.start_date, ctx.options.start_date);
    EXPECT_DOUBLE_EQ(loaded->header.end_date, ctx.options.end_date);
    EXPECT_EQ(loaded->header.crs, "EPSG:4326");
    delete loaded;
}

// ============================================================================
// CRC32 corruption detection
// ============================================================================

TEST(HotStartManagerTest, CorruptedFileFailsOpen) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    // Flip a byte in the middle of the file
    {
        std::fstream f(tmp.path(), std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(20);
        char b = 0;
        f.read(&b, 1);
        b = static_cast<char>(~b);
        f.seekp(20);
        f.write(&b, 1);
    }

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    EXPECT_EQ(loaded, nullptr); // CRC mismatch
    EXPECT_FALSE(HotStartManager::last_io_error().empty());
    delete loaded;
}

TEST(HotStartManagerTest, OpenNonexistentFileReturnsNull) {
    HotStartFile* hs = HotStartManager::open("/nonexistent/path.hs");
    EXPECT_EQ(hs, nullptr);
    EXPECT_FALSE(HotStartManager::last_io_error().empty());
}

// ============================================================================
// Missing-object handling
// ============================================================================

TEST(HotStartManagerTest, ApplyAllObjectsPresentZeroWarnings) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);

    // Apply to same context — all objects present
    SimulationContext ctx2 = make_test_context();
    ctx2.state = EngineState::INITIALIZED;
    int warnings = HotStartManager::apply(*loaded, ctx2);
    EXPECT_EQ(warnings, 0);
    EXPECT_EQ(loaded->warnings.size(), 0u);
    delete loaded;
}

TEST(HotStartManagerTest, ApplyMissingNodeIssuesWarningNotError) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);

    // Target context is missing "J2" and "OUT1"
    SimulationContext ctx2;
    ctx2.options = ctx.options;
    ctx2.node_names.add("J1");
    ctx2.link_names.add("C1");
    ctx2.link_names.add("C2");
    ctx2.subcatch_names.add("S1");
    ctx2.allocate_objects();
    ctx2.state = EngineState::INITIALIZED;

    int warnings = HotStartManager::apply(*loaded, ctx2);
    EXPECT_GE(warnings, 2); // at least J2 and OUT1 missing
    EXPECT_GE(loaded->warnings.size(), 2u);
    delete loaded;
}

TEST(HotStartManagerTest, ApplyMissingObjectsDoNotPreventMatchingObjects) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);

    // Target has only J1; J2 and OUT1 are missing
    SimulationContext ctx2;
    ctx2.options = ctx.options;
    ctx2.node_names.add("J1");
    ctx2.link_names.add("C1");
    ctx2.link_names.add("C2");
    ctx2.subcatch_names.add("S1");
    ctx2.allocate_objects();
    ctx2.state = EngineState::INITIALIZED;

    HotStartManager::apply(*loaded, ctx2);

    // J1 depth should still be applied correctly
    EXPECT_DOUBLE_EQ(ctx2.nodes.depth[0], 1.5);
    delete loaded;
}

TEST(HotStartManagerTest, ApplyWarningCallbackFiredPerMissingObject) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);

    SimulationContext ctx2;
    ctx2.options = ctx.options;
    ctx2.node_names.add("J1");
    ctx2.link_names.add("C1");
    ctx2.link_names.add("C2");
    ctx2.subcatch_names.add("S1");
    ctx2.allocate_objects();
    ctx2.state = EngineState::INITIALIZED;

    std::vector<std::string> callback_warnings;
    HotStartManager::apply(*loaded, ctx2,
                           [&](const std::string& msg) { callback_warnings.push_back(msg); });

    EXPECT_EQ(callback_warnings.size(), loaded->warnings.size());
    for (const auto& msg : callback_warnings) {
        EXPECT_FALSE(msg.empty());
    }
    delete loaded;
}

// ============================================================================
// Modification API
// ============================================================================

TEST(HotStartFileTest, SetNodeDepthModifiesRecord) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    EXPECT_TRUE(hs->set_node_depth("J1", 9.99));
    EXPECT_DOUBLE_EQ(hs->nodes[0].depth, 9.99);
    EXPECT_TRUE(hs->dirty);
    delete hs;
}

TEST(HotStartFileTest, SetNodeDepthUnknownIdReturnsFalse) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    EXPECT_FALSE(hs->set_node_depth("NONEXISTENT", 1.0));
    EXPECT_FALSE(hs->dirty);
    delete hs;
}

TEST(HotStartFileTest, SetNodeHeadModifiesRecord) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    EXPECT_TRUE(hs->set_node_head("J2", 200.0));
    EXPECT_DOUBLE_EQ(hs->nodes[1].head, 200.0);
    delete hs;
}

TEST(HotStartFileTest, SetLinkFlowModifiesRecord) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    EXPECT_TRUE(hs->set_link_flow("C1", 7.77));
    EXPECT_DOUBLE_EQ(hs->links[0].flow, 7.77);
    delete hs;
}

TEST(HotStartFileTest, SetLinkDepthModifiesRecord) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    EXPECT_TRUE(hs->set_link_depth("C2", 0.55));
    EXPECT_DOUBLE_EQ(hs->links[1].depth, 0.55);
    delete hs;
}

TEST(HotStartFileTest, SetSubcatchRunoffModifiesRecord) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    EXPECT_TRUE(hs->set_subcatch_runoff("S1", 0.42));
    EXPECT_DOUBLE_EQ(hs->subcatches[0].runoff, 0.42);
    delete hs;
}

TEST(HotStartFileTest, FlushWritesModifiedDepthToDisk) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);

    hs->set_node_depth("J1", 5.55);
    EXPECT_TRUE(HotStartManager::flush(*hs));
    EXPECT_FALSE(hs->dirty);
    delete hs;

    // Reload and verify the modified value persisted
    HotStartFile* loaded = HotStartManager::open(tmp.path());
    ASSERT_NE(loaded, nullptr);
    EXPECT_DOUBLE_EQ(loaded->nodes[0].depth, 5.55);
    delete loaded;
}

TEST(HotStartFileTest, CleanFileFlushIsNoOp) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    EXPECT_FALSE(hs->dirty);
    EXPECT_TRUE(HotStartManager::flush(*hs)); // should succeed without writing
    delete hs;
}

// ============================================================================
// C API wrappers
// ============================================================================

TEST(HotStartCApiTest, OpenNullPathReturnsError) {
    SWMM_HotStart hs = nullptr;
    int rc = swmm_hotstart_open(nullptr, &hs);
    EXPECT_NE(rc, SWMM_OK);
    EXPECT_EQ(hs, nullptr);
}

TEST(HotStartCApiTest, OpenNullOutParamReturnsError) {
    int rc = swmm_hotstart_open("/some/path.hs", nullptr);
    EXPECT_NE(rc, SWMM_OK);
}

TEST(HotStartCApiTest, OpenNonexistentFileReturnsError) {
    SWMM_HotStart hs = nullptr;
    int rc = swmm_hotstart_open("/nonexistent/path/file.hs", &hs);
    EXPECT_EQ(rc, SWMM_ERR_HOTSTART);
    EXPECT_EQ(hs, nullptr);
}

TEST(HotStartCApiTest, CloseNullHandleIsNoOp) {
    int rc = swmm_hotstart_close(nullptr);
    EXPECT_EQ(rc, SWMM_OK);
}

TEST(HotStartCApiTest, NodeCountMatchesSavedModel) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    SWMM_HotStart h = nullptr;
    ASSERT_EQ(swmm_hotstart_open(tmp.path().c_str(), &h), SWMM_OK);
    EXPECT_EQ(swmm_hotstart_node_count(h), 3);
    EXPECT_EQ(swmm_hotstart_link_count(h), 2);
    swmm_hotstart_close(h);
}

TEST(HotStartCApiTest, GetSimTimeMatchesSaved) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    SWMM_HotStart h = nullptr;
    ASSERT_EQ(swmm_hotstart_open(tmp.path().c_str(), &h), SWMM_OK);
    double t = -1.0;
    EXPECT_EQ(swmm_hotstart_get_sim_time(h, &t), SWMM_OK);
    EXPECT_DOUBLE_EQ(t, 86400.0);
    swmm_hotstart_close(h);
}

TEST(HotStartCApiTest, GetStartDateMatchesSaved) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    SWMM_HotStart h = nullptr;
    ASSERT_EQ(swmm_hotstart_open(tmp.path().c_str(), &h), SWMM_OK);
    double start = -1.0;
    EXPECT_EQ(swmm_hotstart_get_start_date(h, &start), SWMM_OK);
    EXPECT_DOUBLE_EQ(start, ctx.options.start_date);
    EXPECT_EQ(swmm_hotstart_get_start_date(h, nullptr), SWMM_ERR_BADPARAM);
    swmm_hotstart_close(h);
}

TEST(HotStartCApiTest, GetCrsMatchesSaved) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    SWMM_HotStart h = nullptr;
    ASSERT_EQ(swmm_hotstart_open(tmp.path().c_str(), &h), SWMM_OK);
    char buf[64] = {};
    EXPECT_EQ(swmm_hotstart_get_crs(h, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "EPSG:4326");
    swmm_hotstart_close(h);
}

TEST(HotStartCApiTest, SetNodeDepthViaApiBadIdReturnsError) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    SWMM_HotStart h = nullptr;
    ASSERT_EQ(swmm_hotstart_open(tmp.path().c_str(), &h), SWMM_OK);
    int rc = swmm_hotstart_set_node_depth(h, "DOES_NOT_EXIST", 1.0);
    EXPECT_EQ(rc, SWMM_ERR_BADPARAM);
    swmm_hotstart_close(h);
}

TEST(HotStartCApiTest, WarningCountZeroBeforeApply) {
    TempFile tmp;
    SimulationContext ctx = make_test_context();

    HotStartFile* hs = HotStartManager::save(ctx, tmp.path());
    ASSERT_NE(hs, nullptr);
    delete hs;

    SWMM_HotStart h = nullptr;
    ASSERT_EQ(swmm_hotstart_open(tmp.path().c_str(), &h), SWMM_OK);
    EXPECT_EQ(swmm_hotstart_warning_count(h), 0);
    swmm_hotstart_close(h);
}

TEST(HotStartCApiTest, WarningAccessNullHandleIsSafe) {
    EXPECT_EQ(swmm_hotstart_warning_count(nullptr), 0);
    EXPECT_EQ(swmm_hotstart_warning(nullptr, 0), nullptr);
    EXPECT_EQ(swmm_hotstart_node_count(nullptr), -1);
    EXPECT_EQ(swmm_hotstart_link_count(nullptr), -1);
}

// ============================================================================
// Legacy EPA SWMM5 .hsf reader (apply_legacy_routing) — regression for #93
// ============================================================================
//
// A legacy version-4 hotstart file (the format SAVE HOTSTART writes) always
// records a subcatchment count and a full readRunoff() section ahead of the
// routing records. Before #93 the refactored reader rejected any such file
// with nSub != 0 ("Hot start file error"), so no model with subcatchments
// could start from a hotstart. These tests build a byte-exact legacy v4 file
// and verify the reader skips the runoff section and applies the routing state.

namespace {

using openswmm::NodeType;

/**
 * @brief Append one value's native object-representation bytes to a fixture buffer.
 *
 * Uses reinterpret_cast and append with no endian conversion, padding normalization or
 * serialization trait check. Caller requires the native little-endian layouts expected by this
 * fixture; no production hotstart writer is invoked.
 *
 * @param[in,out] b Destination binary string, extended by sizeof(T) bytes.
 * @param[in] v Intended trivially copyable native int32/float/double value.
 */
template <typename T> static void put_pod(std::string& b, T v) {
    b.append(reinterpret_cast<const char*>(&v), sizeof(v));
}

/**
 * @brief Write an explicit legacy v4 hotstart with runoff padding and supplied routing records.
 *
 * Writes a 15-byte stamp, six native int32 header fields (flowUnits0), arbitrary runoff doubles and
 * routing floats with deterministic HRT/quality sentinels. Requires intended little-endian
 * int32/IEEE float/double representation and matching shapes; no bounds, byte-order or physical
 * validation occurs. Stream open/write/close failures are unchecked; this is a negative/readback
 * fixture writer rather than a general production exporter.
 *
 * @param[in] path Binary destination, overwritten/truncated; parent directory exists.
 * @param[in] nSub Nonnegative subcatchment count, fitting loop/count arithmetic.
 * @param[in] nLand Nonnegative land-use count used in per-subcatchment quality/buildup padding.
 * @param[in] nNodes Nonnegative node count.
 * @param[in] nLinks Nonnegative link count.
 * @param[in] nPollut Nonnegative pollutant count, fitting per-record arithmetic.
 * @param[in] gw At least nSub groundwater-presence flags, selecting four extra runoff doubles.
 * @param[in] snow At least nSub snow-presence flags, selecting fifteen extra runoff doubles.
 * @param[in] node_types At least nNodes node types; STORAGE adds one HRT float.
 * @param[in] node_dl At least nNodes pairs of node depth ft and lateral flow CFS.
 * @param[in] link_fds At least nLinks triplets of flow CFS, depth ft and dimensionless setting.
 */
static void write_legacy_hsf_v4(const std::string& path, int nSub, int nLand, int nNodes,
                                int nLinks, int nPollut, const std::vector<bool>& gw,
                                const std::vector<bool>& snow,
                                const std::vector<NodeType>& node_types,
                                const std::vector<std::array<float, 2>>& node_dl,
                                const std::vector<std::array<float, 3>>& link_fds) {
    std::string b;
    b.append("SWMM5-HOTSTART4", 15); // stamp, no NUL (strlen)
    put_pod<int32_t>(b, nSub);
    put_pod<int32_t>(b, nLand);
    put_pod<int32_t>(b, nNodes);
    put_pod<int32_t>(b, nLinks);
    put_pod<int32_t>(b, nPollut);
    put_pod<int32_t>(b, 0); // flowUnits

    // Runoff section (doubles), byte layout per legacy saveRunoff().
    for (int i = 0; i < nSub; ++i) {
        int nd = 4 + 6; // subarea depths+runoff, infil
        if (gw[static_cast<std::size_t>(i)])
            nd += 4;
        if (snow[static_cast<std::size_t>(i)])
            nd += 15;
        if (nPollut > 0)
            nd += 2 * nPollut + nLand * (nPollut + 1);
        for (int k = 0; k < nd; ++k)
            put_pod<double>(b, 0.25 * (k + 1));
    }

    // Routing section — nodes: depth, latflow, [hrt if STORAGE], quality.
    for (int i = 0; i < nNodes; ++i) {
        put_pod<float>(b, node_dl[static_cast<std::size_t>(i)][0]);
        put_pod<float>(b, node_dl[static_cast<std::size_t>(i)][1]);
        if (node_types[static_cast<std::size_t>(i)] == NodeType::STORAGE)
            put_pod<float>(b, 7.0f); // storage HRT
        for (int j = 0; j < nPollut; ++j)
            put_pod<float>(b, 10.0f * (i + 1) + j);
    }
    // Routing section — links: flow, depth, setting, quality.
    for (int i = 0; i < nLinks; ++i) {
        put_pod<float>(b, link_fds[static_cast<std::size_t>(i)][0]);
        put_pod<float>(b, link_fds[static_cast<std::size_t>(i)][1]);
        put_pod<float>(b, link_fds[static_cast<std::size_t>(i)][2]);
        for (int j = 0; j < nPollut; ++j)
            put_pod<float>(b, 40.0f * (i + 1) + j);
    }

    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(b.data(), static_cast<std::streamsize>(b.size()));
}

/**
 * @brief Build the mixed model shape used to test legacy runoff-section skipping.
 *
 * Populates shape/type/flag metadata only; does not create fully routed physics, real initialized
 * aquifer/snow state or execute lifecycle calls. Its assigned RUNNING flag enables direct component
 * tests.
 * @return Owned context with two subcatchments (one GW, one snow), three typed nodes including
 *     storage, two links, TSS and one land use, allocated and marked RUNNING.
 */
static SimulationContext make_legacy_routing_context() {
    SimulationContext ctx;
    ctx.node_names.add("J1");
    ctx.node_names.add("ST1"); // storage — exercises the v4 HRT field
    ctx.node_names.add("OUT1");
    ctx.link_names.add("C1");
    ctx.link_names.add("C2");
    ctx.subcatch_names.add("S1");
    ctx.subcatch_names.add("S2");
    ctx.pollutant_names.add("TSS");
    ctx.landuse_names.add("RES");
    ctx.allocate_objects();

    ctx.nodes.type[0] = NodeType::JUNCTION;
    ctx.nodes.type[1] = NodeType::STORAGE;
    ctx.nodes.type[2] = NodeType::OUTFALL;

    // S1 has groundwater, S2 has a snowpack (drives runoff-section byte length)
    ctx.subcatches.gw_aquifer[0] = 0; // >= 0 => has groundwater
    ctx.subcatches.gw_aquifer[1] = -1;
    ctx.subcatches.snowpack[0] = -1;
    ctx.subcatches.snowpack[1] = 0; // >= 0 => has snowpack

    ctx.state = EngineState::RUNNING;
    return ctx;
}

TEST(HotStartLegacyRoutingTest, ReadsFileWithSubcatchmentsAndAppliesRouting) {
    TempFile tmp(".hsf");
    SimulationContext ctx = make_legacy_routing_context();

    const std::vector<bool> gw{true, false};
    const std::vector<bool> snow{false, true};
    const std::vector<NodeType> types{NodeType::JUNCTION, NodeType::STORAGE, NodeType::OUTFALL};
    const std::vector<std::array<float, 2>> node_dl{
        {{1.25f, 0.5f}}, {{2.75f, -0.1f}}, {{0.0f, 0.0f}}};
    const std::vector<std::array<float, 3>> link_fds{{{3.5f, 0.9f, 1.0f}}, {{1.1f, 0.4f, 0.5f}}};

    write_legacy_hsf_v4(tmp.path(), /*nSub=*/2, /*nLand=*/1, /*nNodes=*/3,
                        /*nLinks=*/2, /*nPollut=*/1, gw, snow, types, node_dl, link_fds);

    std::vector<std::string> warnings;
    const int rc = HotStartManager::apply_legacy_routing(
        tmp.path(), ctx, [&](const std::string& m) { warnings.push_back(m); });

    ASSERT_EQ(rc, 0) << HotStartManager::last_io_error();

    // Routing state applied by object index (float -> double).
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.nodes.depth[0]), 1.25f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.nodes.lat_flow[0]), 0.5f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.nodes.depth[1]), 2.75f); // past HRT
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.nodes.lat_flow[1]), -0.1f);

    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.flow[0]), 3.5f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.depth[0]), 0.9f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.setting[0]), 1.0f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.target_setting[0]), 1.0f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.flow[1]), 1.1f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.setting[1]), 0.5f);

    EXPECT_DOUBLE_EQ(ctx.nodes.conc[0], 10.0);
    EXPECT_DOUBLE_EQ(ctx.nodes.conc_old[2], 30.0);
    EXPECT_DOUBLE_EQ(ctx.nodes.hrt[1], 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.conc[1], 80.0);
    EXPECT_DOUBLE_EQ(ctx.links.conc_old[0], 40.0);

    // The routing-only limitation must be surfaced, not silent.
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("subcatchment"), std::string::npos);
}

TEST(HotStartLegacyRoutingTest, SubcatchmentCountMismatchRejected) {
    TempFile tmp(".hsf");
    SimulationContext ctx = make_legacy_routing_context(); // model has 2 subs

    const std::vector<bool> gw{true, false, false};
    const std::vector<bool> snow{false, true, false};
    const std::vector<NodeType> types{NodeType::JUNCTION, NodeType::STORAGE, NodeType::OUTFALL};
    const std::vector<std::array<float, 2>> node_dl{{{1.0f, 0.0f}}, {{2.0f, 0.0f}}, {{0.0f, 0.0f}}};
    const std::vector<std::array<float, 3>> link_fds{{{1.0f, 0.5f, 1.0f}}, {{1.0f, 0.5f, 1.0f}}};

    // File claims 3 subcatchments; model has 2 -> must be rejected, not misread.
    write_legacy_hsf_v4(tmp.path(), /*nSub=*/3, /*nLand=*/1, /*nNodes=*/3,
                        /*nLinks=*/2, /*nPollut=*/1, gw, snow, types, node_dl, link_fds);

    const int rc = HotStartManager::apply_legacy_routing(tmp.path(), ctx);
    EXPECT_NE(rc, 0);
}

TEST(HotStartLegacyRoutingTest, RoutingOnlyFileStillWorksWithoutWarning) {
    TempFile tmp(".hsf");
    SimulationContext ctx;
    ctx.node_names.add("J1");
    ctx.node_names.add("OUT1");
    ctx.link_names.add("C1");
    ctx.allocate_objects();
    ctx.nodes.type[0] = NodeType::JUNCTION;
    ctx.nodes.type[1] = NodeType::OUTFALL;
    ctx.state = EngineState::RUNNING;

    const std::vector<bool> gw{}, snow{};
    const std::vector<NodeType> types{NodeType::JUNCTION, NodeType::OUTFALL};
    const std::vector<std::array<float, 2>> node_dl{{{4.2f, 0.0f}}, {{0.0f, 0.0f}}};
    const std::vector<std::array<float, 3>> link_fds{{{2.2f, 0.7f, 1.0f}}};

    write_legacy_hsf_v4(tmp.path(), /*nSub=*/0, /*nLand=*/0, /*nNodes=*/2,
                        /*nLinks=*/1, /*nPollut=*/0, gw, snow, types, node_dl, link_fds);

    std::vector<std::string> warnings;
    const int rc = HotStartManager::apply_legacy_routing(
        tmp.path(), ctx, [&](const std::string& m) { warnings.push_back(m); });

    ASSERT_EQ(rc, 0) << HotStartManager::last_io_error();
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.nodes.depth[0]), 4.2f);
    EXPECT_FLOAT_EQ(static_cast<float>(ctx.links.flow[0]), 2.2f);
    EXPECT_TRUE(warnings.empty()); // no subcatchments -> no routing-only warning
}

TEST(HotStartLegacyRoutingTest, OlderFormatsRestoreQualityAndSkipCompatibilityZeros) {
    for (int version = 1; version <= 3; ++version) {
        SCOPED_TRACE(version);
        TempFile hs(".hsf");
        SimulationContext ctx;
        ctx.node_names.add("J");
        ctx.node_names.add("OUT");
        ctx.link_names.add("C");
        ctx.pollutant_names.add("TSS");
        ctx.pollutant_names.add("Lead");
        ctx.allocate_objects();
        std::string bytes = "SWMM5-HOTSTART";
        if (version >= 2)
            bytes += static_cast<char>('0' + version);
        if (version >= 2)
            put_pod<int32_t>(bytes, 0); // subcatchments
        if (version >= 3)
            put_pod<int32_t>(bytes, 0); // land uses
        for (int v : {2, 1, 2, 0})
            put_pod<int32_t>(bytes, v);
        for (int i = 0; i < 2; ++i) {
            for (float v : {1.0f, 0.0f, 10.0f + i, 20.0f + i})
                put_pod<float>(bytes, v);
            if (version <= 2) {
                put_pod<float>(bytes, 0.0f);
                put_pod<float>(bytes, 0.0f);
            }
        }
        for (float v : {0.0f, 1.0f, 1.0f, 30.0f, 40.0f})
            put_pod<float>(bytes, v);
        {
            std::ofstream f(hs.path(), std::ios::binary);
            f.write(bytes.data(), bytes.size());
        }
        ASSERT_EQ(HotStartManager::apply_legacy_routing(hs.path(), ctx), 0);
        EXPECT_EQ(ctx.nodes.conc, (std::vector<double>{10, 20, 11, 21}));
        EXPECT_EQ(ctx.nodes.conc_old, ctx.nodes.conc);
        EXPECT_EQ(ctx.links.conc, (std::vector<double>{30, 40}));
        EXPECT_EQ(ctx.links.conc_old, ctx.links.conc);
        ctx.pollutant_names.add("extra");
        EXPECT_NE(HotStartManager::apply_legacy_routing(hs.path(), ctx), 0);
        EXPECT_NE(HotStartManager::last_io_error().find("pollutant count mismatch"),
                  std::string::npos);
    }
}

TEST(HotStartLegacyRoutingTest, SavedQualityOverridesColdSeedsAtStartup) {
    TempFile inp(".inp"), hs(".hsf"), saved(".hsf");
    {
        std::ofstream f(inp.path());
        f << R"([OPTIONS]
FLOW_UNITS CFS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2026
END_DATE 01/01/2026
END_TIME 00:05:00
[STORAGE]
ST 10 10 0 FUNCTIONAL 100 0 0
[OUTFALLS]
OUT 0 FREE NO
[CONDUITS]
C ST OUT 100 0.013 0 0
[XSECTIONS]
C CIRCULAR 2 0 0 0 1
[POLLUTANTS]
TSS MG/L 0 0 0 0 NO * 0 0 99
Lead MG/L 0 0 0 0 NO * 0 0 88
[INITIAL_QUALITY]
NODE ST TSS 777
LINK C Lead 666
[FILES]
USE HOTSTART ")"
          << hs.path() << "\"\n";
    }
    write_legacy_hsf_v4(hs.path(), 0, 0, 2, 1, 2, {}, {}, {NodeType::STORAGE, NodeType::OUTFALL},
                        {{{1.0f, 0.0f}}, {{0.0f, 0.0f}}}, {{{0.0f, 1.0f, 1.0f}}});
    openswmm::SWMMEngine engine;
    ASSERT_EQ(engine.open(inp.path().c_str(), nullptr, nullptr), 0);
    ASSERT_EQ(engine.initialize(), 0);
    ASSERT_EQ(engine.start(0), 0);
    const auto& ctx = engine.context();
    EXPECT_EQ(ctx.nodes.conc, (std::vector<double>{10, 11, 20, 21}));
    EXPECT_EQ(ctx.nodes.conc_old, ctx.nodes.conc);
    EXPECT_EQ(ctx.links.conc, (std::vector<double>{40, 41}));
    EXPECT_EQ(ctx.links.conc_old, ctx.links.conc);
    EXPECT_DOUBLE_EQ(ctx.nodes.hrt[0], 7.0);
    EXPECT_NEAR(ctx.mass_balance.qual_routing_init[0],
                10 * ctx.nodes.volume[0] + 40 * ctx.links.volume[0], 1e-10);
    ASSERT_EQ(HotStartManager::save_legacy_routing(saved.path(), ctx), 0);
    auto restored = ctx;
    restored.nodes.conc.assign(4, -1);
    restored.nodes.hrt[0] = -1;
    restored.links.conc.assign(2, -1);
    ASSERT_EQ(HotStartManager::apply_legacy_routing(saved.path(), restored), 0);
    EXPECT_EQ(restored.nodes.conc, ctx.nodes.conc);
    EXPECT_EQ(restored.links.conc, ctx.links.conc);
    EXPECT_DOUBLE_EQ(restored.nodes.hrt[0], 7.0);
    EXPECT_EQ(engine.end(), 0);
    EXPECT_EQ(engine.close(), 0);
}

// The runoff section rides between the header and the routing records, and
// the reader hands it back unchanged (or skips it, with a warning, when the
// caller takes none). Files go to tests/unit/engine/data/hotstart_format/
// for review.
/**
 * @brief Create a retained hotstart-format review directory and form an absolute artifact path.
 *
 * Uses throwing create_directories/absolute on the cwd-relative hotstart_format folder, retains
 * existing files and does not change cwd.
 *
 * @param[in] name Raw filename/path appended under absolute hotstart_format; caller selects a safe
 *     destination.
 * @return Owned absolute path string; the artifact itself is not created here.
 */
static std::string reviewPath(const std::string& name) {
    fs::create_directories("hotstart_format");
    return (fs::absolute("hotstart_format") / name).string();
}

TEST(HotStartLegacyRoutingTest, SaveWritesTheSubcatchmentSectionItsReaderReturns) {
    const std::string hs = reviewPath("bare_context_legacy.hsf");
    SimulationContext ctx = make_legacy_routing_context();
    ctx.nodes.depth = {1.5, 2.5, 0.25};
    ctx.links.flow = {3.0, 4.0};
    std::vector<double> runoff(HotStartManager::legacy_runoff_size(ctx, 1));
    for (std::size_t k = 0; k < runoff.size(); ++k)
        runoff[k] = 0.5 + static_cast<double>(k);
    ASSERT_EQ(HotStartManager::save_legacy_routing(hs, ctx, &runoff), 0)
        << HotStartManager::last_io_error();

    // 15-char stamp + 6 int32; S1 (groundwater) 4+6+4 + quality 2*1 +
    // buildup 1*(1+1) doubles, S2 (snowpack) 4+6+15+2+2; node floats
    // 2+1 (J1), 2+1+1 (storage ST1, HRT), 2+1 (OUT1); link floats 2*(3+1).
    ASSERT_EQ(runoff.size(), 18u + 29u);
    const std::size_t want = 15 + 6 * 4 + (18 + 29) * 8 + (3 + 4 + 3 + 8) * 4;
    EXPECT_EQ(fs::file_size(hs), want);
    std::ifstream f(hs, std::ios::binary);
    f.seekg(15);
    int32_t counts[6] = {};
    f.read(reinterpret_cast<char*>(counts), sizeof counts);
    EXPECT_EQ(counts[0], 2); // subcatchments
    EXPECT_EQ(counts[1], 1); // land uses

    auto back = make_legacy_routing_context();
    std::vector<double> read_back;
    ASSERT_EQ(HotStartManager::apply_legacy_routing(hs, back, {}, &read_back), 0)
        << HotStartManager::last_io_error();
    EXPECT_EQ(read_back, runoff);
    EXPECT_DOUBLE_EQ(back.nodes.depth[1], 2.5);
    EXPECT_DOUBLE_EQ(back.links.flow[1], 4.0);

    auto skipped = make_legacy_routing_context();
    std::vector<std::string> warnings;
    ASSERT_EQ(HotStartManager::apply_legacy_routing(
                  hs, skipped, [&](const std::string& m) { warnings.push_back(m); }),
              0)
        << HotStartManager::last_io_error();
    EXPECT_DOUBLE_EQ(skipped.nodes.depth[1], 2.5);
    ASSERT_EQ(warnings.size(), 1u); // subcatchment state skipped
}

// A file with the subcatchment section missing — what the writer produced
// before 2026-10-18 — is refused with a reason, not misread.
TEST(HotStartLegacyRoutingTest, FileWithoutTheSubcatchmentSectionIsRefusedWithAReason) {
    const std::string hs = reviewPath("missing_subcatchment_section.hsf");
    SimulationContext ctx = make_legacy_routing_context();
    ASSERT_EQ(HotStartManager::save_legacy_routing(hs, ctx), 0); // no section

    std::vector<double> runoff;
    std::vector<std::string> warnings;
    EXPECT_NE(HotStartManager::apply_legacy_routing(
                  hs, ctx, [&](const std::string& m) { warnings.push_back(m); }, &runoff),
              0);
    EXPECT_FALSE(HotStartManager::last_io_error().empty());
    EXPECT_TRUE(warnings.empty()) << "no skip warning for a file that is refused";
}

// O3: SAVE HOTSTART writes legacy's runoff section and USE HOTSTART applies
// it. Before, the file declared the subcatchments but carried no runoff
// records, so neither v6 nor legacy could read it, and a legacy file's
// runoff state (ponded water, infiltration, groundwater, buildup) was
// skipped: the continuation restarted its hydrology and buildup cold.
/**
 * @brief Construct the runoff/quality deck used for continuous-versus-hotstart split runs.
 *
 * Constructs text only; times/files are inserted without validation and must delimit compatible
 * same-date windows. Does not write/run the model or assert continuation equivalence itself.
 *
 * @param[in] end_time Raw same-date END_TIME token in SWMM time syntax.
 * @param[in] start_time Raw START_TIME token on01/01/2026.
 * @param[in] files Raw FILES rows inserted after its header, selecting save/use hotstart filenames.
 * @return Owned CFS/DYNWAVE/Horton deck with two catchments, S1 groundwater, one rain signal, TSS
 *     buildup/washoff and five-day antecedent dry period.
 */
static std::string splitRunDeck(const std::string& end_time, const std::string& start_time,
                                const std::string& files) {
    return R"([OPTIONS]
FLOW_UNITS CFS
FLOW_ROUTING DYNWAVE
INFILTRATION HORTON
START_DATE 01/01/2026
START_TIME )" +
           start_time + R"(
END_DATE 01/01/2026
END_TIME )" +
           end_time + R"(
REPORT_STEP 00:05:00
WET_STEP 00:05:00
DRY_STEP 00:05:00
ROUTING_STEP 0:00:30
DRY_DAYS 5
[RAINGAGES]
RG1 INTENSITY 0:05 1.0 TIMESERIES TS1
[SUBCATCHMENTS]
S1 RG1 S2 10.0 50 500 0.5 0
S2 RG1 J1 2.0 100 200 0.5 0
[SUBAREAS]
S1 0.01 0.1 0.05 0.05 25 OUTLET 100
S2 0.01 0.1 0.05 0.05 0 OUTLET
[INFILTRATION]
S1 3.0 0.5 4.0 7 0
S2 3.0 0.5 4.0 7 0
[AQUIFERS]
A1 0.5 0.15 0.30 0.1 12 15 0.35 14 0.002 95 99 0.30
[GROUNDWATER]
S1 A1 J1 110 0.001 2 0 0 0 0 *
[TIMESERIES]
TS1 01/01/2026 00:00 1.0
TS1 01/01/2026 01:00 1.0
TS1 01/01/2026 01:05 0.0
[JUNCTIONS]
J1 100.0 10.0 0.0 0.0 0.0
[OUTFALLS]
O1 95.0 FREE
[CONDUITS]
C1 J1 O1 400.0 0.013 0 0
[XSECTIONS]
C1 CIRCULAR 1.5 0 0 0 1
[POLLUTANTS]
TSS MG/L 0 0 0 0 NO * 0.0 0 0
[LANDUSES]
LU1 0 0 0
[COVERAGES]
S1 LU1 100
S2 LU1 100
[BUILDUP]
LU1 TSS POW 100 2 1 AREA
[WASHOFF]
LU1 TSS EXP 0.1 1.0 0 0
[FILES]
)" + files +
           "\n";
}

TEST(HotStartLegacyRoutingTest, SplitRunRestoresRunoffSectionLikeLegacy) {
    TempFile inp1(".inp"), inp2(".inp"), hs(".hsf");
    {
        std::ofstream f(inp1.path());
        f << splitRunDeck("02:00:00", "00:00:00", "SAVE HOTSTART \"" + hs.path() + "\"");
    }
    {
        std::ofstream f(inp2.path());
        f << splitRunDeck("03:00:00", "02:00:00", "USE HOTSTART \"" + hs.path() + "\"");
    }

    struct State {
        std::vector<double> d0, d1, dp, runoff, conc, ponded, buildup, theta, lower;
        double hort_tp[2]{}, hort_fe[2]{};
    };
    auto capture = [](const openswmm::SWMMEngine& e) {
        State s;
        const auto& soa = e.runoff_solver().soa();
        s.d0 = soa.depth_imperv0;
        s.d1 = soa.depth_imperv1;
        s.dp = soa.depth_perv;
        s.runoff = e.context().subcatches.runoff;
        s.conc = e.context().subcatches.conc;
        s.ponded = e.context().subcatches.ponded_qual;
        s.buildup = e.surfaceQuality().buildup;
        s.theta = e.gw_solver().state().theta;
        s.lower = e.gw_solver().state().lower_depth;
        for (int i = 0; i < 2; ++i) {
            int m = 0;
            double x[6];
            e.runoff_solver().infil_get_state(i, m, x);
            s.hort_tp[i] = x[0];
            s.hort_fe[i] = x[1];
        }
        return s;
    };

    State end1;
    double surface1 = 0.0;
    {
        openswmm::SWMMEngine e;
        ASSERT_EQ(e.open(inp1.path().c_str(), nullptr, nullptr), 0);
        ASSERT_EQ(e.initialize(), 0);
        ASSERT_EQ(e.start(0), 0);
        double t = 0.0;
        do {
            ASSERT_EQ(e.step(&t), 0);
        } while (t > 0.0);
        end1 = capture(e);
        ASSERT_EQ(e.end(), 0);
        // What is still on the land: buildup + ponded mass, without the
        // ponds already written off during the run.
        surface1 = e.context().mass_balance.qual_final_buildup[0] -
                   e.context().mass_balance.qual_ponded_lost[0];
        EXPECT_EQ(e.close(), 0);
    }
    ASSERT_GT(end1.ponded[0] + end1.ponded[1], 0.0); // the split leaves water ponded
    {
        // Legacy's layout: nLand is the model's, and the runoff section sits
        // between the header and the routing records.
        std::ifstream f(hs.path(), std::ios::binary);
        f.seekg(15 + 4);
        int32_t n_land = -1;
        f.read(reinterpret_cast<char*>(&n_land), 4);
        EXPECT_EQ(n_land, 1);
    }

    openswmm::SWMMEngine e;
    ASSERT_EQ(e.open(inp2.path().c_str(), nullptr, nullptr), 0);
    ASSERT_EQ(e.initialize(), 0) << e.context().warnings.size();
    ASSERT_EQ(e.start(0), 0);
    for (const auto& w : e.context().warnings)
        EXPECT_EQ(w.find("was skipped"), std::string::npos) << w;
    const State st = capture(e);
    EXPECT_EQ(st.d0, end1.d0);
    EXPECT_EQ(st.d1, end1.d1);
    EXPECT_EQ(st.dp, end1.dp);
    EXPECT_EQ(st.runoff, end1.runoff);
    EXPECT_EQ(st.conc, end1.conc);
    EXPECT_EQ(st.ponded, end1.ponded);
    ASSERT_EQ(st.buildup.size(), end1.buildup.size());
    for (std::size_t k = 0; k < st.buildup.size(); ++k) // mass -> per area round trip
        EXPECT_NEAR(st.buildup[k], end1.buildup[k], 1e-12 * std::abs(end1.buildup[k]));
    EXPECT_EQ(st.theta[0], end1.theta[0]);
    EXPECT_NEAR(st.lower[0], end1.lower[0], 1e-12); // via the water table elevation
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(st.hort_tp[i], end1.hort_tp[i]);
        EXPECT_EQ(st.hort_fe[i], end1.hort_fe[i]);
    }
    // legacy massbal_open after readRunoff: the initial load is what the
    // first run left on the land.
    EXPECT_NEAR(e.context().mass_balance.qual_init_buildup[0], surface1, 1e-9 * surface1);
    EXPECT_GT(e.context().mass_balance.runoff_init_store, 0.0);
    EXPECT_EQ(e.end(), 0);
    EXPECT_EQ(e.close(), 0);
}

// The native format (SAVE HOTSTART ... NATIVE) carries the same subcatchment
// surface state in its V16 block, by name and without rounding, and the
// continuation's ledgers open where the first run's closed. Before, a native
// file carried no ponded water or buildup, and its apply (after initialize()
// opened the mass balance) left every initial ledger at the cold start.
TEST(HotStartLegacyRoutingTest, NativeSplitRunRestoresSurfaceAndLedgers) {
    TempFile inp1(".inp"), inp2(".inp"), hs(".hs");
    {
        std::ofstream f(inp1.path());
        f << splitRunDeck("02:00:00", "00:00:00", "SAVE HOTSTART \"" + hs.path() + "\" NATIVE");
    }
    {
        std::ofstream f(inp2.path());
        f << splitRunDeck("03:00:00", "02:00:00", "USE HOTSTART \"" + hs.path() + "\"");
    }

    struct Snap {
        std::vector<double> d0, d1, dp, conc, ponded, buildup, theta, lower, gw_flow, max_infil,
            sweep;
        double runoff_store = 0, surface = 0, routing = 0, gw = 0;
    };
    auto capture = [](const openswmm::SWMMEngine& e) {
        Snap s;
        const auto& soa = e.runoff_solver().soa();
        const auto& g = e.gw_solver().state();
        const auto& c = e.context();
        s.d0 = soa.depth_imperv0;
        s.d1 = soa.depth_imperv1;
        s.dp = soa.depth_perv;
        s.conc = c.subcatches.conc;
        s.ponded = c.subcatches.ponded_qual;
        s.buildup = e.surfaceQuality().buildup;
        s.theta = g.theta;
        s.lower = g.lower_depth;
        s.gw_flow = g.gw_flow;
        s.max_infil = g.max_infil_vol;
        s.sweep = c.subcatches.sweep_last_date;
        return s;
    };

    Snap end1;
    {
        openswmm::SWMMEngine e;
        ASSERT_EQ(e.open(inp1.path().c_str(), nullptr, nullptr), 0);
        ASSERT_EQ(e.initialize(), 0);
        ASSERT_EQ(e.start(0), 0);
        double t = 0.0;
        do {
            ASSERT_EQ(e.step(&t), 0);
        } while (t > 0.0);
        end1 = capture(e);
        ASSERT_EQ(e.end(), 0);
        const auto& mb = e.context().mass_balance;
        end1.runoff_store = mb.runoff_final_store;
        end1.surface = mb.qual_final_buildup[0] - mb.qual_ponded_lost[0];
        end1.routing = mb.routing_final_storage;
        end1.gw = mb.gw_final_storage;
        EXPECT_EQ(e.close(), 0);
    }
    ASSERT_TRUE(HotStartManager::is_native_file(hs.path()));
    ASSERT_GT(end1.runoff_store, 0.0);

    {
        openswmm::SWMMEngine e;
        ASSERT_EQ(e.open(inp2.path().c_str(), nullptr, nullptr), 0);
        ASSERT_EQ(e.initialize(), 0);
        for (const auto& w : e.context().warnings)
            EXPECT_EQ(w.find("lacks subcatchment surface state"), std::string::npos) << w;
        const Snap st = capture(e);
        EXPECT_EQ(st.d0, end1.d0);
        EXPECT_EQ(st.d1, end1.d1);
        EXPECT_EQ(st.dp, end1.dp);
        EXPECT_EQ(st.conc, end1.conc);
        EXPECT_EQ(st.ponded, end1.ponded);
        EXPECT_EQ(st.buildup, end1.buildup); // per normalizer: exact
        EXPECT_EQ(st.theta, end1.theta);
        EXPECT_EQ(st.lower, end1.lower);
        EXPECT_EQ(st.gw_flow, end1.gw_flow);
        EXPECT_EQ(st.max_infil, end1.max_infil);
        EXPECT_EQ(st.sweep, end1.sweep);
        const auto& mb = e.context().mass_balance;
        EXPECT_NEAR(mb.runoff_init_store, end1.runoff_store, 1e-12 * end1.runoff_store);
        EXPECT_NEAR(mb.qual_init_buildup[0], end1.surface, 1e-12 * end1.surface);
        EXPECT_NEAR(mb.routing_init_storage, end1.routing, 1e-9 * end1.routing);
        EXPECT_NEAR(mb.gw_init_storage, end1.gw, 1e-12 * end1.gw);
        EXPECT_EQ(e.close(), 0);
    }

    // swmm_hotstart_apply (INITIALIZED, no [FILES] USE) restores the same
    // surface and reopens the ledgers from it.
    {
        TempFile inp3(".inp");
        {
            std::ofstream f(inp3.path());
            f << splitRunDeck("03:00:00", "02:00:00", "");
        }
        openswmm::SWMMEngine e;
        ASSERT_EQ(e.open(inp3.path().c_str(), nullptr, nullptr), 0);
        ASSERT_EQ(e.initialize(), 0);
        SWMM_HotStart h = nullptr;
        ASSERT_EQ(swmm_hotstart_open(hs.path().c_str(), &h), SWMM_OK);
        ASSERT_EQ(swmm_hotstart_apply(static_cast<SWMM_Engine>(&e), h), SWMM_OK);
        swmm_hotstart_close(h);
        EXPECT_EQ(capture(e).buildup, end1.buildup);
        EXPECT_EQ(capture(e).dp, end1.dp);
        const auto& mb = e.context().mass_balance;
        EXPECT_NEAR(mb.runoff_init_store, end1.runoff_store, 1e-12 * end1.runoff_store);
        EXPECT_NEAR(mb.qual_init_buildup[0], end1.surface, 1e-12 * end1.surface);
        EXPECT_NEAR(mb.routing_init_storage, end1.routing, 1e-9 * end1.routing);
        EXPECT_NEAR(mb.gw_init_storage, end1.gw, 1e-12 * end1.gw);
        EXPECT_EQ(e.close(), 0);
    }

    // A file from before V16 still opens; the continuation is told its
    // surface starts from the initial conditions.
    {
        std::unique_ptr<HotStartFile> f(HotStartManager::open(hs.path()));
        ASSERT_TRUE(f);
        ASSERT_EQ(f->header.version, 16u);
        f->surface_state.clear();
        f->header.version = 14u;
        f->dirty = true;
        ASSERT_TRUE(HotStartManager::flush(*f));
        openswmm::SWMMEngine e;
        ASSERT_EQ(e.open(inp2.path().c_str(), nullptr, nullptr), 0);
        ASSERT_EQ(e.initialize(), 0);
        const auto& w = e.context().warnings;
        EXPECT_TRUE(std::any_of(w.begin(), w.end(), [](const std::string& m) {
            return m.find("lacks subcatchment surface state") != std::string::npos;
        }));
        EXPECT_EQ(e.close(), 0);
    }
}

} /* legacy-routing regression namespace */

} /* anonymous namespace */

TEST(HotStartReview, UnsupportedStateRefusesBeforeReplacingExistingFile) {
    std::filesystem::create_directories("hotstart_review");
    const std::string path = "hotstart_review/last_good.hsf";
    const std::string previous = "last valid restart";
    for (int feature = 0; feature < 4; ++feature) {
        auto ctx = make_test_context();
        if (feature == 0)
            ctx.options.heat_transport = true;
        if (feature == 1) {
            ctx.options.water_age = true;
            ctx.options.quality_solver = openswmm::QualitySolverKind::LAGRANGIAN;
        }
        if (feature == 2)
            ctx.lid_layer_state.n_units = ctx.lid_layer_state.n_species = 1;
        if (feature == 3)
            ctx.runtime_coupling_used = true;
        std::ofstream(path, std::ios::binary) << previous;
        EXPECT_NE(HotStartManager::save_legacy_routing(path, ctx), 0);
        if (feature != 3) {
            EXPECT_EQ(HotStartManager::save(ctx, path), nullptr);
            EXPECT_EQ(HotStartManager::save(ctx, nullptr, nullptr, path), nullptr);
        }
        std::ifstream file(path, std::ios::binary);
        const std::string actual((std::istreambuf_iterator<char>(file)), {});
        EXPECT_EQ(actual, previous);
        EXPECT_FALSE(HotStartManager::last_io_error().empty());
    }
}

TEST(HotStartReview, AutoFormatPreservesLegacySolverWaterAge) {
    std::filesystem::create_directories("hotstart_review");
    const std::string input = "hotstart_review/age-save.inp";
    const std::string restart = "hotstart_review/age-use.inp";
    const std::string file = "hotstart_review/age-native.hsf";
    // FILES paths are relative to the input file's directory.
    std::ofstream(input) << splitRunDeck("02:00:00", "00:00:00", "SAVE HOTSTART \"age-native.hsf\"")
                         << "\n[OPTIONS]\nWATER_AGE ON\n";
    std::ofstream(restart) << splitRunDeck("03:00:00", "02:00:00",
                                           "USE HOTSTART \"age-native.hsf\"")
                           << "\n[OPTIONS]\nWATER_AGE ON\n";
    openswmm::SWMMEngine source, target;
    ASSERT_EQ(source.open(input.c_str(), "hotstart_review/age-save.rpt", nullptr), SWMM_OK);
    ASSERT_EQ(source.initialize(), SWMM_OK);
    ASSERT_EQ(source.start(0), SWMM_OK);
    double elapsed = 0;
    do {
        ASSERT_EQ(source.step(&elapsed), SWMM_OK);
    } while (elapsed > 0);
    ASSERT_EQ(source.end(), SWMM_OK);
    std::unique_ptr<HotStartFile> saved(HotStartManager::open(file));
    ASSERT_NE(saved, nullptr) << HotStartManager::last_io_error();
    EXPECT_GE(saved->header.version, 3u);
    ASSERT_EQ(target.open(restart.c_str(), "hotstart_review/age-use.rpt", nullptr), SWMM_OK);
    ASSERT_EQ(target.initialize(), SWMM_OK);
    ASSERT_EQ(target.start(0), SWMM_OK);
    EXPECT_EQ(source.context().water_age_state.node_age, target.context().water_age_state.node_age);
    EXPECT_EQ(source.context().water_age_state.link_age, target.context().water_age_state.link_age);
    EXPECT_GT(*std::max_element(source.context().water_age_state.link_age.begin(),
                                source.context().water_age_state.link_age.end()),
              0);
}

// ============================================================================
// Review G-09 (GUI hot-start inspector): record getters, consistent edits and
// the legacy reader. Files go to hotstart_inspection/ in the test's directory.
// ============================================================================

namespace {

/** Junctions J1, J2, storage ST1 (1000 ft2 functional), outfall O1, conduits C1-C3, TSS. */
std::string inspectionDeck(const char* initDepth, const char* initFlow, const char* cinit) {
    return std::string("[TITLE]\nhot-start inspection\n\n[OPTIONS]\nFLOW_UNITS CFS\n"
                       "FLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2024\nSTART_TIME 00:00:00\n"
                       "REPORT_START_DATE 01/01/2024\nREPORT_START_TIME 00:00:00\n"
                       "END_DATE 01/01/2024\nEND_TIME 01:00:00\nREPORT_STEP 00:05:00\n"
                       "WET_STEP 00:05:00\nDRY_STEP 00:05:00\nROUTING_STEP 0:00:10\n\n"
                       "[JUNCTIONS]\nJ1 100 10 ") +
           initDepth + " 0 0\nJ2 99 10 0 0 0\n\n[STORAGE]\nST1 98 12 " + initDepth +
           " FUNCTIONAL 1000 0 0 0 0\n\n[OUTFALLS]\nO1 95 FREE NO\n\n[CONDUITS]\nC1 J1 J2 400 "
           "0.013 0 0 " +
           initFlow +
           " 0\nC2 J2 ST1 400 0.013 0 0 0 0\nC3 ST1 O1 400 0.013 0 0 0 0\n\n[XSECTIONS]\n"
           "C1 CIRCULAR 2 0 0 0 1\nC2 CIRCULAR 2 0 0 0 1\nC3 CIRCULAR 2 0 0 0 1\n\n"
           "[POLLUTANTS]\nTSS MG/L 0 0 0 0 NO * 0 0 " +
           cinit + "\n\n[COORDINATES]\nJ1 0 0\nJ2 400 0\nST1 800 0\nO1 1200 0\n";
}

/** Open and initialize @p deck written to hotstart_inspection/<name>.inp. */
void openInitialized(openswmm::SWMMEngine& engine, const std::string& name,
                     const std::string& deck) {
    fs::create_directories("hotstart_inspection");
    const std::string inp = "hotstart_inspection/" + name + ".inp";
    std::ofstream(inp) << deck;
    ASSERT_EQ(engine.open(inp.c_str(), ("hotstart_inspection/" + name + ".rpt").c_str(), nullptr),
              SWMM_OK);
    ASSERT_EQ(engine.initialize(), SWMM_OK);
}

SWMM_Engine handle(openswmm::SWMMEngine& engine) {
    return static_cast<SWMM_Engine>(&engine);
}

} // namespace

TEST(HotStartInspection, GettersReadEveryStoredRecord) {
    openswmm::SWMMEngine model;
    openInitialized(model, "getters", inspectionDeck("2", "1.5", "5"));
    const auto& ctx = model.context();
    const std::string path = "hotstart_inspection/getters.hsf";
    std::unique_ptr<HotStartFile> saved(HotStartManager::save(ctx, path));
    ASSERT_NE(saved, nullptr) << HotStartManager::last_io_error();

    SWMM_HotStart hs = nullptr;
    ASSERT_EQ(swmm_hotstart_open(path.c_str(), &hs), SWMM_OK);
    int flags = -1, version = -1;
    long long savedAt = -1;
    double endDate = 0;
    ASSERT_EQ(swmm_hotstart_get_contents(hs, &flags), SWMM_OK);
    EXPECT_EQ(flags, SWMM_HOTSTART_HAS_SPECIES);
    ASSERT_EQ(swmm_hotstart_get_version(hs, &version), SWMM_OK);
    EXPECT_EQ(version, static_cast<int>(saved->header.version));
    ASSERT_EQ(swmm_hotstart_get_saved_at(hs, &savedAt), SWMM_OK);
    EXPECT_EQ(savedAt, saved->header.timestamp);
    EXPECT_GT(savedAt, 0);
    ASSERT_EQ(swmm_hotstart_get_end_date(hs, &endDate), SWMM_OK);
    EXPECT_EQ(endDate, ctx.options.end_date);

    ASSERT_EQ(swmm_hotstart_node_count(hs), ctx.n_nodes());
    for (int i = 0; i < ctx.n_nodes(); ++i) {
        char id[64] = {};
        double depth = -1, head = -1, volume = -1, age = 0;
        ASSERT_EQ(swmm_hotstart_get_node(hs, i, id, sizeof id, &depth, &head, &volume, &age),
                  SWMM_OK);
        const int n = ctx.node_names.find(id);
        ASSERT_GE(n, 0) << id;
        const auto un = static_cast<std::size_t>(n);
        EXPECT_EQ(depth, ctx.nodes.depth[un]) << id;
        EXPECT_EQ(head, ctx.nodes.head[un]) << id;
        EXPECT_EQ(volume, ctx.nodes.volume[un]) << id;
        EXPECT_LT(age, 0.0) << id; // water age not tracked
    }
    ASSERT_EQ(swmm_hotstart_link_count(hs), ctx.n_links());
    for (int i = 0; i < ctx.n_links(); ++i) {
        char id[64] = {};
        double flow = -1, depth = -1, volume = -1;
        ASSERT_EQ(swmm_hotstart_get_link(hs, i, id, sizeof id, &flow, &depth, &volume, nullptr),
                  SWMM_OK);
        const auto ul = static_cast<std::size_t>(ctx.link_names.find(id));
        EXPECT_EQ(flow, ctx.links.flow[ul]) << id;
        EXPECT_EQ(depth, ctx.links.depth[ul]) << id;
        EXPECT_EQ(volume, ctx.links.volume[ul]) << id;
    }
    EXPECT_EQ(swmm_hotstart_subcatch_count(hs), 0);

    ASSERT_EQ(swmm_hotstart_species_count(hs), 1);
    char name[8] = {};
    ASSERT_EQ(swmm_hotstart_get_species(hs, 0, name, sizeof name), SWMM_OK);
    EXPECT_STREQ(name, "TSS");
    double conc = -1;
    ASSERT_EQ(swmm_hotstart_get_node_species(hs, 0, 0, &conc), SWMM_OK);
    EXPECT_EQ(conc, saved->node_species[0]);
    ASSERT_EQ(swmm_hotstart_get_link_species(hs, 2, 0, &conc), SWMM_OK);
    EXPECT_EQ(conc, saved->link_species[2]);

    // Bounds, null outputs and a short ID buffer.
    EXPECT_EQ(
        swmm_hotstart_get_node(hs, ctx.n_nodes(), nullptr, 0, nullptr, nullptr, nullptr, nullptr),
        SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_hotstart_get_link(hs, -1, nullptr, 0, nullptr, nullptr, nullptr, nullptr),
              SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_hotstart_get_node(hs, 0, nullptr, 0, nullptr, nullptr, nullptr, nullptr),
              SWMM_OK);
    char tiny[2] = {'x', 'x'};
    ASSERT_EQ(swmm_hotstart_get_node(hs, 0, tiny, 2, nullptr, nullptr, nullptr, nullptr), SWMM_OK);
    EXPECT_EQ(tiny[1], '\0');
    EXPECT_EQ(swmm_hotstart_get_node(hs, 0, tiny, 0, nullptr, nullptr, nullptr, nullptr),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_hotstart_get_node_species(hs, 0, 1, &conc), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_hotstart_get_species(hs, 0, nullptr, 8), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_hotstart_get_contents(nullptr, &flags), SWMM_ERR_BADHANDLE);
    EXPECT_EQ(swmm_hotstart_subcatch_count(nullptr), -1);
    EXPECT_EQ(swmm_hotstart_close(hs), SWMM_OK);
}

TEST(HotStartInspection, ConsistentEditsDeriveHeadAndVolumeAtRestart) {
    // Reference: the engine's own initial state for depth 2 ft and C1 flow 1.5 cfs.
    openswmm::SWMMEngine reference;
    openInitialized(reference, "reference", inspectionDeck("2", "1.5", "0"));
    const auto& ref = reference.context();
    const auto node = [&](const char* id) {
        return static_cast<std::size_t>(ref.node_names.find(id));
    };
    const auto c1 = static_cast<std::size_t>(ref.link_names.find("C1"));
    ASSERT_GT(ref.links.depth[c1], 0.0);
    ASSERT_GT(ref.links.volume[c1], 0.0);
    ASSERT_DOUBLE_EQ(ref.nodes.volume[node("ST1")], 2000.0);

    // A file saved from the dry model, then edited to the reference state.
    openswmm::SWMMEngine dry;
    openInitialized(dry, "dry", inspectionDeck("0", "0", "0"));
    const std::string path = "hotstart_inspection/edited.hsf";
    std::unique_ptr<HotStartFile> saved(HotStartManager::save(dry.context(), path));
    ASSERT_NE(saved, nullptr) << HotStartManager::last_io_error();
    SWMM_HotStart hs = nullptr;
    ASSERT_EQ(swmm_hotstart_open(path.c_str(), &hs), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_set_node_state(hs, "J1", 2.0), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_set_node_state(hs, "ST1", 2.0), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_set_link_state(hs, "C1", ref.links.flow[c1], ref.links.depth[c1]),
              SWMM_OK);
    double depth = 0, head = 0, volume = 0;
    ASSERT_EQ(swmm_hotstart_get_node(hs, 0, nullptr, 0, &depth, &head, &volume, nullptr), SWMM_OK);
    EXPECT_EQ(depth, 2.0);
    EXPECT_TRUE(std::isnan(head)); // derived at restart
    EXPECT_TRUE(std::isnan(volume));
    ASSERT_EQ(swmm_hotstart_close(hs), SWMM_OK); // writes the edits

    openswmm::SWMMEngine restart;
    openInitialized(restart, "restart", inspectionDeck("0", "0", "0"));
    ASSERT_EQ(swmm_hotstart_open(path.c_str(), &hs), SWMM_OK);
    ASSERT_EQ(swmm_hotstart_apply(handle(restart), hs), SWMM_OK);
    EXPECT_EQ(swmm_hotstart_close(hs), SWMM_OK);
    const auto& out = restart.context();
    for (const char* id : {"J1", "ST1"}) {
        EXPECT_DOUBLE_EQ(out.nodes.depth[node(id)], 2.0) << id;
        EXPECT_DOUBLE_EQ(out.nodes.head[node(id)], ref.nodes.invert_elev[node(id)] + 2.0) << id;
    }
    // Storage: initialization's own volume for the same depth (1000 ft2 x 2 ft). A junction's
    // volume is filled by routing, not initialization, so it is checked against routing's rule.
    EXPECT_DOUBLE_EQ(out.nodes.volume[node("ST1")], ref.nodes.volume[node("ST1")]);
    const int j1 = ref.node_names.find("J1");
    const double routed = openswmm::node::getVolume(out.nodes, j1, 2.0);
    EXPECT_GT(routed, 0.0);
    EXPECT_DOUBLE_EQ(out.nodes.volume[node("J1")], routed);
    EXPECT_DOUBLE_EQ(out.links.flow[c1], ref.links.flow[c1]);
    EXPECT_DOUBLE_EQ(out.links.depth[c1], ref.links.depth[c1]);
    // A conduit's volume follows the heads at its two ends (the dynamic wave's opening rule,
    // issues #256, #258). J2 keeps the dry file's depth while the reference's initialization
    // seeded it from C1's initial flow, so the restart is checked against the rule with its own
    // node state, not against the reference.
    EXPECT_GT(out.links.volume[c1], 0.0);
    EXPECT_DOUBLE_EQ(out.links.volume[c1],
                     openswmm::dynwave::openingVolume(out, static_cast<int>(c1)));
    // Records that were not edited keep their stored values.
    const auto j2 = node("J2");
    EXPECT_EQ(out.nodes.head[j2], dry.context().nodes.head[j2]);
    EXPECT_EQ(out.nodes.volume[j2], dry.context().nodes.volume[j2]);
}

TEST(HotStartInspection, EditsARestartWouldIgnoreAreRefused) {
    openswmm::SWMMEngine model;
    openInitialized(model, "refusals", inspectionDeck("0", "0", "0"));
    const std::string path = "hotstart_inspection/refusals.hsf";
    std::unique_ptr<HotStartFile> saved(HotStartManager::save(model.context(), path));
    ASSERT_NE(saved, nullptr);
    SWMM_HotStart hs = nullptr;
    ASSERT_EQ(swmm_hotstart_open(path.c_str(), &hs), SWMM_OK);
    EXPECT_EQ(swmm_hotstart_set_node_state(hs, "J1", -1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_hotstart_set_node_state(hs, "J1", std::nan("")), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_hotstart_set_link_state(hs, "C1", INFINITY, 1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_hotstart_set_node_state(hs, "nope", 1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_hotstart_set_node_state(nullptr, "J1", 1.0), SWMM_ERR_BADHANDLE);
    // A full engine checkpoint is what a restart restores; record edits would do nothing.
    static_cast<HotStartFile*>(hs)->engine_checkpoint = "checkpoint";
    int flags = 0;
    ASSERT_EQ(swmm_hotstart_get_contents(hs, &flags), SWMM_OK);
    EXPECT_TRUE(flags & SWMM_HOTSTART_HAS_ENGINE_CHECKPOINT);
    EXPECT_EQ(swmm_hotstart_set_node_state(hs, "J1", 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_link_state(hs, "C1", 1.0, 1.0), SWMM_ERR_HOTSTART);
    static_cast<HotStartFile*>(hs)->engine_checkpoint.clear();
    EXPECT_FALSE(static_cast<HotStartFile*>(hs)->dirty);
    EXPECT_EQ(swmm_hotstart_close(hs), SWMM_OK);
}

TEST(HotStartInspection, LegacyFileReadsAsUseHotstartLoadsIt) {
    fs::create_directories("hotstart_inspection");
    const std::string path = "hotstart_inspection/legacy_v4.hsf";
    write_legacy_hsf_v4(path, 2, 1, 3, 2, 1, {true, false}, {false, true},
                        {NodeType::JUNCTION, NodeType::STORAGE, NodeType::OUTFALL},
                        {{{1.25f, 0.5f}}, {{3.5f, 0.0f}}, {{0.75f, 0.0f}}},
                        {{{2.5f, 0.4f, 1.0f}}, {{-0.5f, 0.3f, 1.0f}}});
    auto applied = make_legacy_routing_context();
    std::vector<double> runoff;
    ASSERT_EQ(HotStartManager::apply_legacy_routing(path, applied, nullptr, &runoff), 0)
        << HotStartManager::last_io_error();

    const auto model = make_legacy_routing_context();
    std::unique_ptr<HotStartFile> read(HotStartManager::read_legacy(path, model));
    ASSERT_NE(read, nullptr) << HotStartManager::last_io_error();
    EXPECT_EQ(read->legacy_version, 4);
    EXPECT_TRUE(read->path.empty());
    ASSERT_EQ(read->nodes.size(), 3u);
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(read->nodes[i].id, model.node_names.name_of(static_cast<int>(i)));
        EXPECT_EQ(read->nodes[i].depth, applied.nodes.depth[i]);
        EXPECT_TRUE(std::isnan(read->nodes[i].head));
        EXPECT_TRUE(std::isnan(read->nodes[i].volume));
        EXPECT_EQ(read->node_species[i], applied.nodes.conc[i]);
    }
    ASSERT_EQ(read->links.size(), 2u);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(read->links[i].id, model.link_names.name_of(static_cast<int>(i)));
        EXPECT_EQ(read->links[i].flow, applied.links.flow[i]);
        EXPECT_EQ(read->links[i].depth, applied.links.depth[i]);
        EXPECT_EQ(read->link_species[i], applied.links.conc[i]);
    }
    ASSERT_EQ(read->species, std::vector<std::string>{"TSS"});
    // Subcatchments: runoff is the fourth double of each record (fixture value 0.25 * 4);
    // S1's groundwater block starts after the 4 + 6 runoff and infiltration doubles.
    ASSERT_EQ(read->subcatches.size(), 2u);
    EXPECT_EQ(read->subcatches[0].runoff, 1.0);
    EXPECT_EQ(read->subcatches[1].runoff, 1.0);
    EXPECT_EQ(read->subcatches[0].gw_theta, 0.25 * 11);
    EXPECT_EQ(read->subcatches[0].gwater, 0.25 * 13);
    EXPECT_TRUE(std::isnan(read->subcatches[0].gw_lower_depth));
    EXPECT_EQ(runoff.at(3), 1.0); // the engine's own reader agrees on the layout

    // Another model's shape is refused with the counts.
    auto other = make_legacy_routing_context();
    other.node_names.add("EXTRA");
    other.allocate_objects();
    EXPECT_EQ(HotStartManager::read_legacy(path, other), nullptr);
    EXPECT_NE(HotStartManager::last_io_error().find("another model"), std::string::npos);
    // So is a file written in other flow units (the fixture's are CFS), by both
    // readers, as legacy refuses it with ERROR 333 (#219).
    auto metric = make_legacy_routing_context();
    metric.options.flow_units = openswmm::FlowUnits::CMS;
    EXPECT_EQ(HotStartManager::read_legacy(path, metric), nullptr);
    EXPECT_NE(HotStartManager::last_io_error().find("CFS flow units; the model uses CMS"),
              std::string::npos)
        << HotStartManager::last_io_error();
    EXPECT_EQ(HotStartManager::apply_legacy_routing(path, metric, nullptr, &runoff), 3);
    EXPECT_EQ(HotStartManager::last_io_error(), "flow units mismatch, file CFS vs model CMS");
    // A native file is not a legacy file.
    openswmm::SWMMEngine native;
    openInitialized(native, "legacy_native", inspectionDeck("0", "0", "0"));
    std::unique_ptr<HotStartFile> nativeFile(
        HotStartManager::save(native.context(), "hotstart_inspection/native.hsf"));
    ASSERT_NE(nativeFile, nullptr);
    EXPECT_EQ(HotStartManager::read_legacy("hotstart_inspection/native.hsf", native.context()),
              nullptr);
}

TEST(HotStartInspection, LegacyHandleIsReadOnly) {
    openswmm::SWMMEngine model;
    openInitialized(model, "legacy_handle", inspectionDeck("0", "0", "0"));
    const auto& ctx = model.context();
    const std::string path = "hotstart_inspection/legacy_handle.hsf";
    std::vector<NodeType> types;
    std::vector<std::array<float, 2>> nodes;
    for (int i = 0; i < ctx.n_nodes(); ++i) {
        types.push_back(ctx.nodes.type[static_cast<std::size_t>(i)]);
        nodes.push_back({{0.5f * static_cast<float>(i + 1), 0.0f}});
    }
    write_legacy_hsf_v4(path, 0, 0, ctx.n_nodes(), ctx.n_links(), 1, {}, {}, types, nodes,
                        {{{1.0f, 0.2f, 1.0f}}, {{2.0f, 0.3f, 1.0f}}, {{3.0f, 0.4f, 1.0f}}});
    std::ifstream before(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(before)), {});

    SWMM_HotStart hs = nullptr;
    EXPECT_EQ(swmm_hotstart_open(path.c_str(), &hs), SWMM_ERR_HOTSTART); // not native
    ASSERT_EQ(swmm_hotstart_open_legacy(handle(model), path.c_str(), &hs), SWMM_OK)
        << swmm_hotstart_last_io_error();
    int flags = 0, version = 0;
    ASSERT_EQ(swmm_hotstart_get_contents(hs, &flags), SWMM_OK);
    EXPECT_EQ(flags, SWMM_HOTSTART_LEGACY | SWMM_HOTSTART_HAS_SPECIES);
    ASSERT_EQ(swmm_hotstart_get_version(hs, &version), SWMM_OK);
    EXPECT_EQ(version, 4);
    char id[16] = {};
    double depth = 0;
    ASSERT_EQ(swmm_hotstart_get_node(hs, 1, id, sizeof id, &depth, nullptr, nullptr, nullptr),
              SWMM_OK);
    EXPECT_STREQ(id, ctx.node_names.name_of(1).c_str());
    EXPECT_FLOAT_EQ(static_cast<float>(depth), 1.0f);

    EXPECT_EQ(swmm_hotstart_set_node_state(hs, id, 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_link_state(hs, "C1", 1.0, 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_node_depth(hs, id, 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_node_head(hs, id, 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_link_flow(hs, "C1", 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_link_depth(hs, "C1", 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_set_subcatch_runoff(hs, "S1", 1.0), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_apply(handle(model), hs), SWMM_ERR_HOTSTART);
    EXPECT_EQ(swmm_hotstart_close(hs), SWMM_OK);
    std::ifstream after(path, std::ios::binary);
    EXPECT_EQ(std::string((std::istreambuf_iterator<char>(after)), {}), bytes);

    // Counts that differ from the model are refused.
    write_legacy_hsf_v4(path, 0, 0, 1, 0, 0, {}, {}, {NodeType::JUNCTION}, {{{1.0f, 0.0f}}}, {});
    EXPECT_EQ(swmm_hotstart_open_legacy(handle(model), path.c_str(), &hs), SWMM_ERR_HOTSTART);
    EXPECT_EQ(hs, nullptr);
    EXPECT_NE(std::string(swmm_hotstart_last_io_error()).find("another model"), std::string::npos);
    EXPECT_EQ(swmm_hotstart_open_legacy(nullptr, path.c_str(), &hs), SWMM_ERR_BADHANDLE);
}
