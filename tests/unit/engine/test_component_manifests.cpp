/**
 * @file      test_component_manifests.cpp
 * @brief     Verifies that the component manifests written by the build say what the
 *        engine's built-in I/O plugins report about themselves.
 *
 * @details The build writes one `<id>.hydrocouple-component.json` for each built-in
 *          plugin (cmake/ComponentManifest.cmake), for the HydroCouple Registry to read
 *          from a release. Its text is repeated from the plugin's IPluginComponentInfo,
 *          so this test fails when the two differ, when a built-in plugin has no
 *          manifest, and when a manifest names a plugin this build does not have.
 *
 * @see cmake/ComponentManifest.cmake
 * @see include/openswmm/plugin_sdk/IPluginComponentInfo.hpp
 * @ingroup engine_plugins
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/plugin_sdk/IPluginComponentInfo.hpp>

#include "../../src/engine/plugins/PluginFactory.hpp"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>

using openswmm::IPluginComponentInfo;
using openswmm::PluginFactory;

namespace {

const std::string kSuffix = ".hydrocouple-component.json";

/**
 * @brief Reader for the JSON that cmake/ComponentManifest.cmake writes.
 *
 * Reads strings with the four escapes the helper writes and skips every other value.
 * Any other escape fails the read, so a change to the helper's output is noticed here.
 */
struct Reader {
    const std::string& text;
    std::size_t at = 0;

    void space() {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])))
            ++at;
    }

    bool string(std::string& out) {
        if (at >= text.size() || text[at] != '"')
            return false;
        ++at;
        out.clear();
        while (at < text.size() && text[at] != '"') {
            const char c = text[at++];
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at >= text.size())
                return false;
            switch (text[at++]) {
            case '"':
                out += '"';
                break;
            case '\\':
                out += '\\';
                break;
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            default:
                return false;
            }
        }
        if (at >= text.size())
            return false;
        ++at;
        return true;
    }

    bool skip() {
        space();
        if (at >= text.size())
            return false;
        if (text[at] == '"') {
            std::string ignored;
            return string(ignored);
        }
        if (text[at] == '{' || text[at] == '[') {
            const char close = text[at] == '{' ? '}' : ']';
            ++at;
            for (;;) {
                space();
                if (at >= text.size())
                    return false;
                if (text[at] == close) {
                    ++at;
                    return true;
                }
                if (text[at] == ',' || text[at] == ':')
                    ++at;
                else if (!skip())
                    return false;
            }
        }
        while (at < text.size() && text[at] != ',' && text[at] != '}' && text[at] != ']')
            ++at;
        return true;
    }

    /// The string members of the top-level object; members of other types are left out.
    bool members(std::map<std::string, std::string>& out) {
        space();
        if (at >= text.size() || text[at] != '{')
            return false;
        ++at;
        for (;;) {
            space();
            if (at >= text.size())
                return false;
            if (text[at] == '}')
                return true;
            if (text[at] == ',') {
                ++at;
                continue;
            }
            std::string name;
            if (!string(name))
                return false;
            space();
            if (at >= text.size() || text[at] != ':')
                return false;
            ++at;
            space();
            if (at < text.size() && text[at] == '"') {
                if (!string(out[name]))
                    return false;
            } else if (!skip()) {
                return false;
            }
        }
    }
};

/// Read one manifest of this build; false when it is missing or is not what the helper writes.
bool readManifest(const std::string& id, std::map<std::string, std::string>& out) {
    std::ifstream file(std::filesystem::path(OPENSWMM_COMPONENT_MANIFEST_DIR) / (id + kSuffix),
                       std::ios::binary);
    if (!file)
        return false;
    std::ostringstream text;
    text << file.rdbuf();
    const std::string json = text.str();
    Reader reader{json};
    return reader.members(out);
}

} // namespace

TEST(ComponentManifests, EveryBuiltInPluginHasAManifestThatMatchesIt) {
    PluginFactory factory;
    int builtIns = 0;
    for (const auto& entry : factory.discovered_components()) {
        if (!entry.is_builtin)
            continue;
        ++builtIns;
        SCOPED_TRACE(entry.id);
        const IPluginComponentInfo* info = entry.info;
        ASSERT_NE(info, nullptr);

        std::map<std::string, std::string> manifest;
        ASSERT_TRUE(readManifest(info->id(), manifest))
            << "No readable manifest. Add an openswmm_write_component_manifest() call for "
               "this plugin in src/engine/CMakeLists.txt.";
        EXPECT_EQ(manifest["schema"], "hydrocouple.component/1");
        EXPECT_EQ(manifest["id"], info->id());
        EXPECT_EQ(manifest["caption"], info->caption());
        EXPECT_EQ(manifest["description"], info->description());
        EXPECT_EQ(manifest["version"], info->version());
        EXPECT_EQ(manifest["vendor"], info->vendor());
        EXPECT_EQ(manifest["license"], info->license_type());
        // A manifest may leave the address out, as it does where the plugin's own does not exist.
        if (manifest.count("url"))
            EXPECT_EQ(manifest["url"], info->url());
    }
    EXPECT_GE(builtIns, 4) << "The four default plugins are always built in.";
}

TEST(ComponentManifests, EveryManifestBelongsToABuiltInPlugin) {
    PluginFactory factory;
    std::set<std::string> builtIns;
    for (const auto& entry : factory.discovered_components())
        if (entry.is_builtin)
            builtIns.insert(entry.id);

    int manifests = 0;
    for (const auto& item : std::filesystem::directory_iterator(OPENSWMM_COMPONENT_MANIFEST_DIR)) {
        const std::string name = item.path().filename().string();
        ASSERT_GT(name.size(), kSuffix.size()) << name;
        ASSERT_EQ(name.substr(name.size() - kSuffix.size()), kSuffix) << name;
        ++manifests;
        EXPECT_TRUE(builtIns.count(name.substr(0, name.size() - kSuffix.size())))
            << name << " names a plugin this build does not have.";
    }
    EXPECT_EQ(manifests, static_cast<int>(builtIns.size()));
}
