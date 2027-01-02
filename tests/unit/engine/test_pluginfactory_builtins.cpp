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
 * @file      test_pluginfactory_builtins.cpp
 * @brief     Slice RC.5 — verify GeoPackage is an explicit built-in plugin and
 *        the discovery API surfaces the `is_builtin` flag correctly.
 *
 * Coverage:
 *   - The four Default plugins (Input / Output / Report / StateIO) are
 *     always registered and flagged is_builtin=true.
 *   - GeoPackage is registered as a built-in iff OPENSWMM_HAS_GEOPACKAGE.
 *   - The `is_builtin` field propagates through DiscoveredFilter and
 *     DiscoveredPlugin without losing identity.
 *
 * Note: the historic dlsym-leak (where the engine binary's own
 *       `openswmm_plugin_info` symbol was inadvertently discovered
 *       through the scan path) cannot be probed from pure C++ at unit-test
 *       level — that's a build-property check left to the engine's
 *       packaging tests. Visibility-hidden hardening (Slice RC.2) is
 *       verified at build time by the CMake target properties.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/plugin_sdk/PluginDiscovery.hpp>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

#include "core/SimulationContext.hpp"
#include "plugins/PluginFactory.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace {

/**
 * @brief Borrow the first discovered plugin with an exact ID.
 *
 * Valid only while the vector/element remains alive and unmodified; no retention, ownership
 * transfer, registration or plugin loading occurs.
 *
 * @param[in] plugins Stable caller-owned discovery vector.
 * @param[in] id Case-sensitive plugin ID.
 * @return Pointer into plugins, or null when absent.
 */
const openswmm::DiscoveredPlugin* findById(const std::vector<openswmm::DiscoveredPlugin>& plugins,
                                           const std::string& id) {
    auto it = std::find_if(plugins.begin(), plugins.end(),
                           [&](const openswmm::DiscoveredPlugin& p) { return p.plugin_id == id; });
    return it == plugins.end() ? nullptr : &*it;
}

} // anonymous

// ---------------------------------------------------------------------------
// Default built-ins must be present and flagged
// ---------------------------------------------------------------------------

TEST(PluginFactoryBuiltins, DefaultPluginsAreRegisteredAsBuiltins) {
    const auto plugins = openswmm::discover_plugins_by_id();
    ASSERT_FALSE(plugins.empty());

    // Walk every plugin; assert at least one carries is_builtin=true so we
    // know the field was wired through (the four Default plugins are
    // always registered via PluginFactory::register_builtin_infos).
    bool sawBuiltin = false;
    for (const auto& p : plugins) {
        if (p.is_builtin) {
            sawBuiltin = true;
            break;
        }
    }
    EXPECT_TRUE(sawBuiltin) << "Expected at least one is_builtin=true plugin from "
                            << "register_builtin_infos (Default Input/Output/Report/StateIO).";
}

// ---------------------------------------------------------------------------
// GeoPackage — gated on OPENSWMM_HAS_GEOPACKAGE
// ---------------------------------------------------------------------------

TEST(PluginFactoryBuiltins, GeoPackageRegistrationMatchesBuildConfig) {
    const auto plugins = openswmm::discover_plugins_by_id();
    const auto* gpkg = findById(plugins, "org.hydrocouple.openswmm.plugins.geopackage");

#ifdef OPENSWMM_HAS_GEOPACKAGE
    ASSERT_NE(gpkg, nullptr) << "Expected GeoPackage to be registered as a built-in when "
                                "OPENSWMM_HAS_GEOPACKAGE is defined.";
    EXPECT_TRUE(gpkg->is_builtin) << "GeoPackage must be flagged is_builtin=true (Slice RC.1).";
#else
    EXPECT_EQ(gpkg, nullptr) << "GeoPackage should NOT be registered when "
                                "OPENSWMM_HAS_GEOPACKAGE is undefined.";
#endif
}

TEST(PluginFactoryBuiltins, NoDuplicateRegistrationOfGeoPackage) {
    const auto plugins = openswmm::discover_plugins_by_id();
    int count = 0;
    for (const auto& p : plugins) {
        if (p.plugin_id == "org.hydrocouple.openswmm.plugins.geopackage")
            ++count;
    }
#ifdef OPENSWMM_HAS_GEOPACKAGE
    EXPECT_EQ(count, 1) << "GeoPackage should appear exactly once — the explicit "
                           "register_one in register_builtin_infos (Slice RC.1) must "
                           "not collide with any leftover discovery-scan registration.";
#else
    EXPECT_EQ(count, 0);
#endif
}

// ---------------------------------------------------------------------------
// is_builtin propagates through DiscoveredFilter -> DiscoveredPlugin
// ---------------------------------------------------------------------------

TEST(PluginFactoryBuiltins, IsBuiltinPropagatesThroughDiscoveredFilter) {
    const auto filters = openswmm::discover_all_filters();
    ASSERT_FALSE(filters.empty());

    // At least one filter from a built-in source must carry is_builtin=true
    // (Slice RC.3 added the field to DiscoveredFilter and the discovery
    // implementation now propagates it from ComponentEntry).
    bool sawBuiltinFilter = false;
    for (const auto& f : filters) {
        if (f.is_builtin) {
            sawBuiltinFilter = true;
            break;
        }
    }
    EXPECT_TRUE(sawBuiltinFilter);
}

TEST(PluginFactoryBuiltins, NonBuiltinDefaultIsFalseForAccidentalScanHits) {
    // Defensive: if discover_plugins_by_id ever returns a plugin without
    // an explicit is_builtin assignment (e.g. a future on-disk-scanned
    // plugin), the field's default (false) must hold so callers don't
    // mistake it for a built-in. We can't synthesize a scan plugin in
    // this test environment, but we can assert that the field's default
    // is documented as false by inspecting a default-constructed value.
    openswmm::DiscoveredPlugin fresh;
    EXPECT_FALSE(fresh.is_builtin);
}

#ifdef TEST_IO_ABI_0
TEST(PluginFactoryBuiltins, DynamicPluginsRequireMatchingAbiBeforeFactoryCall) {
    openswmm::PluginFactory factory;
    for (const char* path : {TEST_IO_ABI_0, TEST_IO_ABI_1}) {
        std::string warning;
        EXPECT_EQ(factory.load_library(path, [&](const std::string& text) { warning = text; }),
                  nullptr);
        EXPECT_NE(warning.find("ABI tag"), std::string::npos);
    }
    auto* info = factory.load_library(TEST_IO_ABI_2);
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->id(), "test.current-plugin-abi");
}

// ---------------------------------------------------------------------------
// Search path: a plugin outside the engine's own folders is found by its ID
// ---------------------------------------------------------------------------

namespace {

const char* const kFakeId = "test.current-plugin-abi";

/** @return The build folder that holds the three fake plugin libraries. */
std::string fakePluginDir() {
    return std::filesystem::path(TEST_IO_ABI_2).parent_path().string();
}

/** @brief Set OPENSWMM_PLUGIN_PATH for this process, or remove it when value is null. */
void setPluginPathEnv(const char* value) {
#if defined(_WIN32)
    _putenv_s("OPENSWMM_PLUGIN_PATH", value ? value : "");
#else
    if (value)
        setenv("OPENSWMM_PLUGIN_PATH", value, 1);
    else
        unsetenv("OPENSWMM_PLUGIN_PATH");
#endif
}

} // namespace

TEST(PluginFactorySearchPath, AnAddedDirectoryResolvesAPluginById) {
    openswmm::PluginFactory::plugin_search_path_reset_for_testing();
    setPluginPathEnv(nullptr);
    const std::string dir = fakePluginDir();
    // A [PLUGINS] row that names the plugin by its ID, as a model would.
    openswmm::PluginSpec row;
    row.path = kFakeId;
    {
        openswmm::PluginFactory before;
        EXPECT_EQ(before.find_component(kFakeId), nullptr)
            << "The fake plugin must not be reachable before its folder is on the search path.";
        EXPECT_EQ(before.load_plugins({row}), 0);
    }

    EXPECT_EQ(swmm_plugin_search_path_add(nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_plugin_search_path_add(""), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_plugin_search_path_add((dir + "/no-such-folder").c_str()), SWMM_ERR_BADPARAM);
    EXPECT_TRUE(openswmm::PluginFactory::plugin_search_path().empty());

    ASSERT_EQ(swmm_plugin_search_path_add(dir.c_str()), SWMM_OK);
    ASSERT_EQ(swmm_plugin_search_path_add(dir.c_str()), SWMM_OK);
    EXPECT_EQ(openswmm::PluginFactory::plugin_search_path(), std::vector<std::string>{dir})
        << "A directory added twice is searched once.";
    {
        // The folder also holds two libraries with a wrong ABI tag. They are refused
        // without their factory being entered (it aborts), and the third is registered.
        openswmm::PluginFactory after;
        auto* info = after.find_component(kFakeId);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->id(), kFakeId);
        EXPECT_EQ(after.find_component(std::string(kFakeId) + ":1"), info);
        EXPECT_EQ(after.find_component(std::string(kFakeId) + ":2"), nullptr);
        EXPECT_EQ(after.load_plugins({row}), 1);
    }

    openswmm::PluginFactory::plugin_search_path_reset_for_testing();
    openswmm::PluginFactory gone;
    EXPECT_EQ(gone.find_component(kFakeId), nullptr);
}

TEST(PluginFactorySearchPath, TheEnvironmentVariableIsSearched) {
    openswmm::PluginFactory::plugin_search_path_reset_for_testing();
#if defined(_WIN32)
    const std::string sep = ";";
#else
    const std::string sep = ":";
#endif
    const std::string dir = fakePluginDir();
    // An entry that does not exist and an empty entry are passed over.
    const std::string list = dir + "/no-such-folder" + sep + sep + dir;
    setPluginPathEnv(list.c_str());
    EXPECT_EQ(openswmm::PluginFactory::plugin_search_path(),
              (std::vector<std::string>{dir + "/no-such-folder", dir}));
    {
        openswmm::PluginFactory factory;
        EXPECT_NE(factory.find_component(kFakeId), nullptr);
    }
    setPluginPathEnv(nullptr);
    openswmm::PluginFactory factory;
    EXPECT_EQ(factory.find_component(kFakeId), nullptr);
}

TEST(PluginFactorySearchPath, ABuiltInKeepsItsIdOverASearchedDirectory) {
    // The fake folder holds a library that claims the built-in output plugin's ID under
    // version 999. The search path is scanned last, so the built-in keeps the bare ID and
    // the other is reached only by id:version.
    const std::string id = "org.hydrocouple.openswmm.builtin.output";
    openswmm::PluginFactory::plugin_search_path_reset_for_testing();
    setPluginPathEnv(nullptr);
    openswmm::PluginFactory plain;
    auto* builtin = plain.find_component(id);
    ASSERT_NE(builtin, nullptr);
    EXPECT_EQ(plain.find_component(id + ":999"), nullptr);

    ASSERT_EQ(swmm_plugin_search_path_add(fakePluginDir().c_str()), SWMM_OK);
    openswmm::PluginFactory searched;
    EXPECT_EQ(searched.find_component(id), builtin);
    auto* other = searched.find_component(id + ":999");
    ASSERT_NE(other, nullptr);
    EXPECT_NE(other, builtin);
    openswmm::PluginFactory::plugin_search_path_reset_for_testing();
}
#endif
