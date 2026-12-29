// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin
/**
 * @file test_engine_abi.cpp
 * @brief Verify the loaded library agrees with the public ABI identity compiled by its consumer.
 * @details Identity queries require no model, remain stable across engine lifecycles and do not
 * transfer ownership of the returned string. This catches stale/mismatched runtime packaging.
 * The stable compatibility key is checked against the header and against engine-abi.json.
 * @author Caleb Buahin <caleb.buahin@gmail.com>
 * @date 2026
 * @copyright Copyright (c) 2026 Caleb Buahin
 * @license Apache-2.0
 */
#include "openswmm/engine/openswmm_engine.h"
#include "openswmm_abi_tag.h"
#include <gtest/gtest.h>

#include <fstream>
#include <regex>
#include <sstream>
#include <string>

namespace {

/// The text of one string member of engine-abi.json, which cmake/EngineAbi.cmake writes
/// without spaces or escapes; empty when the member is absent.
std::string manifest_text(const std::string& name) {
    std::ifstream file(OPENSWMM_ENGINE_ABI_MANIFEST);
    std::stringstream text;
    text << file.rdbuf();
    const std::string json = text.str();
    const std::string label = "\"" + name + "\":\"";
    const auto begin = json.find(label);
    if (begin == std::string::npos)
        return {};
    const auto first = begin + label.size();
    return json.substr(first, json.find('"', first) - first);
}

} // namespace

TEST(EngineAbi, RuntimeMatchesInstalledHeader) {
    ASSERT_NE(swmm_engine_abi_tag(), nullptr);
    EXPECT_STREQ(swmm_engine_abi_tag(), OPENSWMM_ENGINE_ABI_TAG);
}

TEST(EngineAbi, StableBeforeAndAfterModelLifetime) {
    const auto* identity = swmm_engine_abi_tag();
    auto engine = swmm_engine_create();
    ASSERT_NE(engine, nullptr);
    EXPECT_EQ(identity, swmm_engine_abi_tag());
    swmm_engine_destroy(engine);
    EXPECT_EQ(identity, swmm_engine_abi_tag());
}

TEST(EngineAbi, CompatibilityKeyMatchesInstalledHeader) {
    ASSERT_NE(swmm_engine_compatibility_key(), nullptr);
    EXPECT_STREQ(swmm_engine_compatibility_key(), OPENSWMM_ENGINE_COMPATIBILITY_KEY);
}

TEST(EngineAbi, CompatibilityKeyMatchesManifest) {
    const std::string key = swmm_engine_compatibility_key();
    const std::string api = manifest_text("api");
    const std::string toolchain = manifest_text("toolchain");
    EXPECT_EQ(api, OPENSWMM_ENGINE_COMPATIBILITY_API);
    // With the Microsoft C++ ABI the configure step names the runtime library from
    // CMAKE_MSVC_RUNTIME_LIBRARY and CMAKE_BUILD_TYPE, and the compiler names the one in use.
    // They differ when a multi-configuration tree builds another configuration than it named.
    EXPECT_EQ(toolchain, OPENSWMM_ENGINE_COMPATIBILITY_TOOLCHAIN)
        << "engine-abi.json describes another configuration than the one this test was built in";
    EXPECT_EQ(manifest_text("key"), key);
    // The two pieces are read apart at the last colon.
    EXPECT_EQ(key, api + ":" + toolchain);
    EXPECT_TRUE(std::regex_match(api, std::regex("openswmm-engine-compat/1:[0-9a-f]{64}"))) << api;
    EXPECT_TRUE(std::regex_match(toolchain, std::regex("[a-z0-9_.+-]+"))) << toolchain;
}

TEST(EngineAbi, CompatibilityKeyHoldsNoPerBuildHash) {
    const std::string key = swmm_engine_compatibility_key();
    const std::string build = manifest_text("buildSha256");
    const std::string headers = manifest_text("apiHeadersSha256");
    ASSERT_EQ(build.size(), 64u);
    ASSERT_EQ(headers.size(), 64u);
    EXPECT_EQ(key.find(build), std::string::npos);
    // The loader's tag is unchanged: it still joins the header hash and the per-build hash.
    EXPECT_EQ(manifest_text("tag"), "openswmm-engine-abi/1:" + headers + ":" + build);
    EXPECT_STREQ(swmm_engine_abi_tag(), manifest_text("tag").c_str());
}
