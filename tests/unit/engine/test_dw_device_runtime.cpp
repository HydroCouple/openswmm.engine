// SPDX-License-Identifier: Apache-2.0
// Exercise resident DW state through the same API used by embedded hosts.
#include <gtest/gtest.h>
#include "openswmm/engine/openswmm_engine.h"
#include "openswmm/engine/openswmm_model.h"
#include "openswmm/engine/openswmm_checkpoint.h"
#include "openswmm/engine/openswmm_forcing.h"
#include "openswmm/engine/openswmm_links.h"
#include "openswmm/engine/openswmm_nodes.h"
#include <filesystem>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;

struct DeviceRun {
    SWMM_Engine engine = swmm_engine_create();
    ~DeviceRun() {
        swmm_engine_close(engine);
        swmm_engine_destroy(engine);
    }

    void open(const char* backend, bool checkpoint = false, bool variable = true) {
        ASSERT_NE(engine, nullptr);
        ASSERT_EQ(swmm_engine_open(engine, "slot_rapid_fill/rapid_fill.inp", "", "", nullptr), 0);
        ASSERT_EQ(swmm_options_set(engine, "DW_BACKEND", backend), 0);
        ASSERT_EQ(swmm_options_set(engine, "THREADS", "1"), 0);
        ASSERT_EQ(swmm_options_set(engine, "VARIABLE_STEP", variable ? "0.75" : "0"), 0);
        if (checkpoint) {
            SWMM_CheckpointSessionOptions options{};
            options.struct_size = sizeof(options);
            options.schema_version = 1;
            options.output = SWMM_CHECKPOINT_OUTPUT_NONE;
            ASSERT_EQ(swmm_checkpoint_start_session(engine, &options), 0)
                << swmm_checkpoint_last_error_msg();
        } else {
            ASSERT_EQ(swmm_engine_initialize(engine), 0);
            ASSERT_EQ(swmm_engine_start(engine, 0), 0);
        }
        EXPECT_TRUE(warnings().empty()) << warnings();
    }

    std::string warnings() const {
        std::string result;
        for (int i = 0; i < swmm_get_warning_count(engine); ++i) {
            const std::string warning = swmm_get_warning_at(engine, i);
            if (warning.find("DW_BACKEND") != std::string::npos)
                result += warning;
        }
        return result;
    }

    std::vector<double> advance() {
        std::vector<double> state(1 + 26 + 25);
        EXPECT_EQ(swmm_engine_step(engine, state.data()), 0);
        EXPECT_GT(state[0], 0);
        EXPECT_EQ(swmm_node_get_depths_bulk(engine, state.data() + 1, 26), 0);
        EXPECT_EQ(swmm_link_get_flows_bulk(engine, state.data() + 27, 25), 0);
        return state;
    }
};

// Fixed steps exercise Derived deltas directly. With variable steps the
// Courant search can already have uploaded the new depth and flow.
class DwHostEdits : public ::testing::TestWithParam<bool> {};
TEST_P(DwHostEdits, HostEditsAndForcingDetach) {
    DeviceRun cpu, device;
    ASSERT_NO_FATAL_FAILURE(cpu.open("CPU", false, GetParam()));
    ASSERT_NO_FATAL_FAILURE(device.open("OMP", false, GetParam()));
    for (int i = 0; i < 10; ++i)
        ASSERT_EQ(cpu.advance(), device.advance());
    for (auto e : {cpu.engine, device.engine}) {
        // Geometry setters are restricted to BUILDING and OPENED. The running
        // head setter below is different and changes the actual FIXED row.
        EXPECT_EQ(swmm_node_set_invert_elev(e, 1, 0.5), SWMM_ERR_LIFECYCLE);
        EXPECT_EQ(swmm_node_set_max_depth(e, 1, 1.5), SWMM_ERR_LIFECYCLE);
        EXPECT_EQ(swmm_node_set_outfall_tidal(e, 25, 0), SWMM_ERR_LIFECYCLE);
        EXPECT_EQ(swmm_node_set_outfall_timeseries(e, 25, 0), SWMM_ERR_LIFECYCLE);
        ASSERT_EQ(swmm_node_set_depth(e, 1, 0.85), 0);
        ASSERT_EQ(swmm_link_set_flow(e, 2, 0.35), 0);
        ASSERT_EQ(swmm_node_set_head_boundary(e, 25, 0.4), 0);
    }
    for (int i = 0; i < 6; ++i)
        ASSERT_EQ(cpu.advance(), device.advance());
    EXPECT_TRUE(device.warnings().empty()) << device.warnings();
    for (auto e : {cpu.engine, device.engine})
        ASSERT_EQ(swmm_forcing_node_head_boundary(e, 25, 1.5, SWMM_FORCING_OVERRIDE,
                                                  SWMM_FORCING_PERSIST),
                  0);
    for (int i = 0; i < 10; ++i)
        ASSERT_EQ(cpu.advance(), device.advance());
    const auto warning = device.warnings();
    ASSERT_NE(warning.find("outfall stage forced"), std::string::npos) << warning;
    EXPECT_EQ(warning.find("DW_BACKEND"), warning.rfind("DW_BACKEND"));
}

INSTANTIATE_TEST_SUITE_P(FixedAndVariable, DwHostEdits, ::testing::Bool());

TEST(DwDeviceRuntime, RestoredSessionMatchesUninterruptedRun) {
    DeviceRun original, restored;
    ASSERT_NO_FATAL_FAILURE(original.open("OMP", true));
    for (int i = 0; i < 50; ++i)
        original.advance();
    const auto path = fs::absolute(OPENSWMM_DW_CHECKPOINT).string();
    fs::remove(path);
    ASSERT_EQ(swmm_checkpoint_save(original.engine, path.c_str()), 0)
        << swmm_checkpoint_last_error_msg();
    ASSERT_NO_FATAL_FAILURE(restored.open("OMP", true));
    ASSERT_EQ(swmm_checkpoint_restore(restored.engine, path.c_str()), 0)
        << swmm_checkpoint_last_error_msg();
    fs::remove(path);
    for (int i = 0; i < 50; ++i)
        ASSERT_EQ(original.advance(), restored.advance()) << i;
    EXPECT_TRUE(original.warnings().empty()) << original.warnings();
    EXPECT_TRUE(restored.warnings().empty()) << restored.warnings();
}
} // namespace
