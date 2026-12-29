// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_component_installed_host.cpp
 * @brief Host for test_engine_component_installed.
 *
 * Loads the two installed component libraries the way the engine and Composer do, by a path
 * given to dlopen or LoadLibrary and nothing else, then runs the network and surface composition
 * of examples/hydrocouple/split-water with them. It does not link the engine, so the components
 * have to find the engine library by themselves.
 *
 * Arguments: engine component library, model component library, the engine library the
 * components must have loaded, composition.json, output folder.
 */
#include <hydrocouplecomponentabi.h>
#include <nlohmann/json.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>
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
[[noreturn]] void fail(const std::string& message) {
    std::cerr << message << '\n';
    std::exit(1);
}
/** Load a stamped component library and return its metadata. The library stays loaded. */
HC::IComponentInfo* load(const fs::path& library) {
#ifdef _WIN32
    const HMODULE handle = LoadLibraryW(library.c_str());
    if (!handle)
        fail("Cannot load " + library.string() + ": error " + std::to_string(GetLastError()));
    const auto symbol = [&](const char* name) {
        return reinterpret_cast<void*>(GetProcAddress(handle, name));
    };
#else
    void* const handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle)
        fail(std::string("Cannot load the component: ") + dlerror());
    const auto symbol = [&](const char* name) { return dlsym(handle, name); };
#endif
    const auto abi =
        reinterpret_cast<HydroCoupleComponentAbiFn>(symbol(HYDROCOUPLE_COMPONENT_ABI_SYMBOL));
    const auto entry =
        reinterpret_cast<HydroCoupleComponentInfoFn>(symbol(HYDROCOUPLE_COMPONENT_INFO_SYMBOL));
    if (!abi || !entry || std::string(abi()) != HYDROCOUPLE_COMPONENT_ABI_STAMP)
        fail(library.string() + " does not carry this host's HydroCouple stamp");
    return entry();
}
/** Whether the engine library in this process is the given file. */
bool loadedFrom(const fs::path& engine) {
#ifdef _WIN32
    const HMODULE module = GetModuleHandleW(engine.filename().c_str());
    std::wstring path(32768, L'\0');
    if (!module || !GetModuleFileNameW(module, path.data(), DWORD(path.size())))
        return false;
    return fs::equivalent(path.c_str(), engine);
#else
    return dlopen(engine.c_str(), RTLD_NOLOAD | RTLD_NOW) != nullptr;
#endif
}
template <class T> T* find(const std::vector<T*>& items, const std::string& id) {
    for (auto* item : items)
        if (item->id() == id)
            return item;
    return nullptr;
}
std::string diagnostics(const std::string& id, HC::IModelComponent& component) {
    std::string message = id + ":";
    for (const auto& error : component.errors())
        message += " " + error.message + ";";
    return message;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 6)
        fail("usage: <engine component> <model component> <engine library> <composition> <output>");
    const fs::path engine = argv[3], composition = argv[4], output = argv[5];
    if (load(argv[2])->id() != "org.hydrocouple.openswmm.model")
        fail(std::string(argv[2]) + " is not the OpenSWMM model component");
    auto* info = dynamic_cast<HC::IModelComponentInfo*>(load(argv[1]));
    if (!info || info->id() != "org.hydrocouple.openswmm.engine")
        fail(std::string(argv[1]) + " is not the OpenSWMM engine component");
    if (!loadedFrom(engine))
        fail("The components did not load the engine library at " + engine.string());

    std::ifstream file(composition);
    if (!file)
        fail("Cannot read " + composition.string());
    const Json document = Json::parse(file);
    std::map<std::string, std::unique_ptr<HC::IModelComponent>> components;
    for (const auto& item : document.at("components")) {
        const std::string id = item.at("id");
        Json configuration = item.at("arguments").at("configuration");
        configuration["model"] =
            (composition.parent_path() / configuration.at("model").get<std::string>()).string();
        configuration["output_directory"] =
            (output / configuration.at("output_directory").get<std::string>()).string();
        auto component = info->createComponentInstance();
        const std::map<std::string, Json> arguments = {
            {"hydrocouple.instance_id", {{"values", {id}}}}, {"configuration", configuration}};
        for (const auto& [name, value] : arguments) {
            auto* argument = find(component->arguments(), name);
            std::string message;
            if (!argument || !argument->initialize(value.dump(),
                                                   HC::IArgument::ArgumentInputType::JSON, message))
                fail(id + ": argument " + name + " was refused: " + message);
        }
        component->initialize();
        if (component->status() != Status::Initialized)
            fail("Not initialized. " + diagnostics(id, *component));
        components[id] = std::move(component);
    }
    for (const auto& link : document.at("connections")) {
        const auto& from = link.at("from");
        const auto& to = link.at("to");
        auto* provider = find(components.at(from.at("component"))->outputs(),
                              from.at("output").get<std::string>());
        auto* consumer =
            find(components.at(to.at("component"))->inputs(), to.at("input").get<std::string>());
        if (!provider || !consumer)
            fail("A connection of the composition names a missing output or input");
        provider->addConsumer(consumer);
    }
    auto& network = *components.at("network");
    auto& surface = *components.at("surface");
    if (!network.validate().empty() || !surface.validate().empty())
        fail("Not valid. " + diagnostics("network", network) + " " +
             diagnostics("surface", surface));
    network.prepare();
    surface.prepare();
    int sweeps = 0;
    while (network.status() == Status::Updated) {
        surface.update();
        network.update();
        ++sweeps;
    }
    if (network.status() != Status::Done)
        fail("Not done. " + diagnostics("network", network) + " " +
             diagnostics("surface", surface));
    network.finish();
    surface.finish();
    if (network.status() != Status::Finished || surface.status() != Status::Finished)
        fail("Not finished. " + diagnostics("network", network) + " " +
             diagnostics("surface", surface));
    std::cout << "split-water finished after " << sweeps << " sweeps with the engine library at "
              << engine.string() << '\n';
    return 0;
}
