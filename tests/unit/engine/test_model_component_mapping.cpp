// SPDX-License-Identifier: Apache-2.0
// org.hydrocouple.openswmm.model reservoir coupling: optional face_id per target and crs, and the
// workflow manifest Composer reads beside the plugin.

/**
 * @file      test_model_component_mapping.cpp
 * @brief     Tests for the org.hydrocouple.openswmm.model outfall mapping contract (face_id, crs,
 *            manifest).
 *
 * The engine has no mesh: it checks that face_id and crs are nonempty strings and carries
 * face_id on every exchange row next to column; the receiver resolves it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <hydrocouplecomponentabi.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
namespace HC = HydroCouple;
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Status = HC::IModelComponent::ComponentStatus;
namespace {
/// Loads the model-component plugin for a test's lifetime and creates instances from it.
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
    std::unique_ptr<HC::IModelComponent> create() const {
        auto abi =
            reinterpret_cast<HydroCoupleComponentAbiFn>(symbol(HYDROCOUPLE_COMPONENT_ABI_SYMBOL));
        if (!abi || std::string(abi()) != HYDROCOUPLE_COMPONENT_ABI_STAMP)
            return {};
        auto entry =
            reinterpret_cast<HydroCoupleComponentInfoFn>(symbol(HYDROCOUPLE_COMPONENT_INFO_SYMBOL));
        auto* info = entry ? dynamic_cast<HC::IModelComponentInfo*>(entry()) : nullptr;
        return info ? info->createComponentInstance() : nullptr;
    }

private:
    void* symbol(const char* name) const {
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(handle_, name));
#else
        return handle_ ? dlsym(handle_, name) : nullptr;
#endif
    }
#ifdef _WIN32
    HMODULE handle_ = nullptr;
#else
    void* handle_ = nullptr;
#endif
};
/// A valid coupling of the one-outfall deck onto two receiver columns, the first named by face_id.
Json coupling() {
    return {
        {"schema", "openswmm.reservoir-coupling/1.0"},
        {"role", "network_only"},
        {"ownership", "swmm-network/fvqual-receiver"},
        {"model", (fs::path(MODEL_COMPONENT_DATA) / "model_component_outfall.inp").string()},
        {"epoch_julian_day", 2458849.5},
        {"exchange_times_s", {3600, 7200}},
        {"receiver_columns", 2},
        {"species", Json::object()},
        {"output_directory", MODEL_COMPONENT_OUTPUT},
        {"outfalls",
         Json::array({{{"id", "OUT"},
                       {"placement", "uniform"},
                       {"temperature",
                        {{"mode", "fixed"}, {"value_degC", 15.0}, {"provenance", "unit test"}}},
                       {"targets", Json::array({{{"column", 0}, {"face_id", "t0"}, {"weight", .5}},
                                                {{"column", 1}, {"weight", .5}}})}}})}};
}
/// Initializes a fresh instance with the configuration and returns it.
std::unique_ptr<HC::IModelComponent> configured(const Library& library, const Json& value) {
    auto component = library.create();
    if (!component)
        return component;
    for (auto* item : component->arguments())
        if (item->id() == "configuration") {
            std::string message;
            EXPECT_TRUE(
                item->initialize(value.dump(), HC::IArgument::ArgumentInputType::JSON, message))
                << message;
        }
    component->initialize();
    return component;
}
/// The first validation message, empty when the configuration is accepted.
std::string refusal(const Library& library, const Json& value) {
    auto component = configured(library, value);
    if (!component)
        return "no component";
    const auto messages = component->validate();
    return messages.empty() ? std::string() : messages.front();
}
} // namespace

TEST(ModelComponentMapping, OptionalFaceIdAndCrsMustBeNonemptyStrings) {
    Library library(MODEL_COMPONENT_LIBRARY);
    ASSERT_NE(library.create(), nullptr);
    EXPECT_EQ(refusal(library, coupling()), "");
    auto withCrs = coupling();
    withCrs["crs"] = "EPSG:26912";
    EXPECT_EQ(refusal(library, withCrs), "");
    for (const Json& bad : {Json(""), Json(7), Json(nullptr)}) {
        auto value = coupling();
        value["outfalls"][0]["targets"][0]["face_id"] = bad;
        EXPECT_NE(refusal(library, value).find("face_id must be a nonempty string"),
                  std::string::npos)
            << bad.dump();
        value = coupling();
        value["crs"] = bad;
        EXPECT_NE(refusal(library, value).find("crs must be a nonempty"), std::string::npos)
            << bad.dump();
    }
}

TEST(ModelComponentMapping, ExchangeRowsCarryTheTargetFaceId) {
    Library library(MODEL_COMPONENT_LIBRARY);
    auto component = configured(library, coupling());
    ASSERT_NE(component, nullptr);
    ASSERT_TRUE(component->validate().empty());
    component->prepare();
    ASSERT_EQ(component->status(), Status::Updated) << static_cast<int>(component->status());
    component->update();
    ASSERT_NE(component->status(), Status::Failed);
    HC::IOutput* frame = nullptr;
    for (auto* output : component->outputs())
        if (output->id() == "outfall_transfers")
            frame = output;
    ASSERT_NE(frame, nullptr);
    std::string text, message;
    const int64_t one = 1, zero = 0;
    HC::BufferDescriptor buffer{&text, HC::DataKind::String, 1, &one, nullptr, sizeof(std::string)};
    ASSERT_TRUE(frame->getValuesInto(buffer, {&zero, 1}, {&one, 1}, &message)) << message;
    const auto rows = Json::parse(text).at("inflows");
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].at("column"), 0);
    EXPECT_EQ(rows[0].at("face_id"), "t0");
    EXPECT_EQ(rows[1].at("column"), 1);
    EXPECT_FALSE(rows[1].contains("face_id"));
    EXPECT_GT(rows[0].at("volume_m3").get<double>(), 0.);
    EXPECT_DOUBLE_EQ(rows[0].at("volume_m3").get<double>(), rows[1].at("volume_m3").get<double>());
    component->finish();
}

TEST(ModelComponentMapping, WorkflowManifestShipsBesideThePlugin) {
    const auto path = fs::path(MODEL_COMPONENT_LIBRARY).parent_path() /
                      "org.hydrocouple.openswmm.model.workflow.json";
    std::ifstream file(path);
    ASSERT_TRUE(file) << path;
    const auto manifest = Json::parse(file);
    EXPECT_EQ(manifest.at("schema"), "composer.workflow/1.0");
    EXPECT_EQ(manifest.at("component"), "org.hydrocouple.openswmm.model");
    const auto& outfalls = manifest.at("sections").at("outfalls");
    EXPECT_EQ(outfalls.at("payload"), "outfalls");
    EXPECT_EQ(outfalls.at("binding"),
              (Json{{"kind", "meshCellSet"},
                    {"field", "targets"},
                    {"mesh", {{"via", "connection"}, {"argument", "mesh"}}}}));
    // Every argument the manifest names exists on the component, as Composer checks.
    Library library(MODEL_COMPONENT_LIBRARY);
    auto component = library.create();
    ASSERT_NE(component, nullptr);
    EXPECT_EQ(component->componentInfo()->id(), "org.hydrocouple.openswmm.model");
    EXPECT_EQ(component->componentInfo()->url(), "https://hydrocouple.org");
    std::set<std::string> ids;
    for (auto* item : component->arguments())
        ids.insert(item->id());
    EXPECT_TRUE(ids.count(outfalls.at("argument").get<std::string>()));
    for (const auto& stage : manifest.at("stages"))
        for (const auto& name : stage.at("status").value("arguments", Json::array()))
            EXPECT_TRUE(ids.count(name.get<std::string>())) << name;
}
