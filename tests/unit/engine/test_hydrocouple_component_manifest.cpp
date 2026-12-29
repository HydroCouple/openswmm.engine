// SPDX-License-Identifier: Apache-2.0
// The manifest the build writes for org.hydrocouple.openswmm.engine says what its library says.

/**
 * @file      test_hydrocouple_component_manifest.cpp
 * @brief     Compares the component manifest of the engine's HydroCouple component with the
 *            library the same build produced.
 *
 * The HydroCouple Registry lists the component from the manifest alone, without loading
 * anything. The manifest's text is written by CMake (src/couplers/CMakeLists.txt) and repeated
 * from the component's own code, so this test fails when the two differ.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <hydrocouplecomponentabi.h>
#include <nlohmann/json.hpp>
#include <openswmm/engine/openswmm_engine.h>
#include <fstream>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
namespace HC = HydroCouple;
using Json = nlohmann::json;
namespace {
/// Keeps the component library loaded for a test's lifetime.
class Library {
public:
    explicit Library(const char* path) {
#ifdef _WIN32
        handle_ = LoadLibraryA(path);
#else
        handle_ = dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
    }
    ~Library() {
        if (!handle_)
            return;
#ifdef _WIN32
        FreeLibrary(handle_);
#else
        dlclose(handle_);
#endif
    }
    void* symbol(const char* name) const {
#ifdef _WIN32
        return handle_ ? reinterpret_cast<void*>(GetProcAddress(handle_, name)) : nullptr;
#else
        return handle_ ? dlsym(handle_, name) : nullptr;
#endif
    }

private:
#ifdef _WIN32
    HMODULE handle_ = nullptr;
#else
    void* handle_ = nullptr;
#endif
};
} // namespace

TEST(HydroCoupleComponentManifest, SaysWhatTheLibrarySays) {
    std::ifstream file(ENGINE_COMPONENT_MANIFEST);
    ASSERT_TRUE(file) << ENGINE_COMPONENT_MANIFEST;
    const auto manifest = Json::parse(file);
    ASSERT_EQ(manifest.at("parts").size(), 1u);
    const auto& part = manifest.at("parts").at(0);
    const auto& built = part.at("compatibility");

    // The stamp is the one thing a host may read before it trusts the library's C++.
    Library library(ENGINE_COMPONENT_LIBRARY);
    auto abi = reinterpret_cast<HydroCoupleComponentAbiFn>(
        library.symbol(HYDROCOUPLE_COMPONENT_ABI_SYMBOL));
    ASSERT_NE(abi, nullptr) << ENGINE_COMPONENT_LIBRARY;
    const std::string stamp = abi();
    ASSERT_EQ(stamp, HYDROCOUPLE_COMPONENT_ABI_STAMP);
    const std::string head =
        "hc-abi/" + std::to_string(built.at("hydrocoupleAbi").get<int>()) +
        ";iface=" + std::to_string(built.at("hydrocoupleInterfaceAbi").get<int>()) + ";";
    EXPECT_EQ(stamp.substr(0, head.size()), head) << stamp;

    // The engine this build made is the one the manifest names.
    const std::string api = built.at("engineApi").get<std::string>() + ":";
    EXPECT_EQ(std::string(swmm_engine_compatibility_key()).substr(0, api.size()), api);

    auto entry = reinterpret_cast<HydroCoupleComponentInfoFn>(
        library.symbol(HYDROCOUPLE_COMPONENT_INFO_SYMBOL));
    ASSERT_NE(entry, nullptr);
    auto* info = dynamic_cast<HC::IModelComponentInfo*>(entry());
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(manifest.at("schema"), "hydrocouple.component/1");
    EXPECT_EQ(manifest.at("id"), info->id());
    EXPECT_EQ(manifest.at("caption"), info->caption());
    EXPECT_EQ(manifest.at("description"), info->description());
    EXPECT_EQ(manifest.at("version"), info->version());
    EXPECT_EQ(manifest.at("license"), info->license());
    EXPECT_EQ(manifest.at("url"), info->url());
    EXPECT_EQ(part.at("kind"), "model-component");

    // The component declares no HydroCouple capability, so the manifest names none: its
    // capabilities are the roles a configuration may ask for.
    auto component = info->createComponentInstance();
    ASSERT_NE(component, nullptr);
    EXPECT_TRUE(component->capabilities().empty());
    for (const auto& name : part.at("capabilities"))
        EXPECT_NE(name, "Checkpointing");
}
