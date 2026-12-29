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
 * @file      test_model_container_roundtrip.cpp
 * @brief     Whole-model round trip through the GeoPackage and HDF5 model containers.
 *
 * @details For every model in the corpus, through the public C API only:
 *          open it and write .inp text (A); save it as .gpkg and as .h5; reopen each, also
 *          after moving the container alone to another folder; write .inp text again; and
 *          compare with A section by section. A container must keep everything the .inp
 *          says, and must carry every file the model reads, so a moved container still
 *          opens the same model.
 *
 *          Input files compare by content, not by path, because a container restores its
 *          copies elsewhere. A path that names no existing file (an output such as a SAVE
 *          file or the 2D results) compares by file name. An external 2D mesh file is
 *          compared as the sections it holds.
 *
 *          Corpus: data/container_roundtrip/, data/inp_roundtrip/ and the existing fixture
 *          folders listed in corpus(), plus every .inp under
 *          the directories listed in OPENSWMM_CONTAINER_CORPUS (separated by ':'), for a
 *          local sweep over larger example sets. Each model's files and a diff report are
 *          kept under data/container_roundtrip_out/<model>/ for review.
 *
 *          A second check saves each model as a GeoPackage, reads that and saves it under
 *          another name, and compares the model rows of the two files: a container must store
 *          the same rows whichever file the model came from (#346). Its files are kept under
 *          data/container_roundtrip_out/<model>_second_save/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char* kGeoPackage = "org.hydrocouple.openswmm.plugins.geopackage";
constexpr const char* kHdf5 = "org.hydrocouple.openswmm.plugins.hdf5";

/// Owns one engine handle for the scope of a check.
struct Engine {
    SWMM_Engine handle = swmm_engine_create();
    Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    ~Engine() {
        if (handle) {
            swmm_engine_close(handle);
            swmm_engine_destroy(handle);
        }
    }
};

/**
 * @brief Collect the engine's last error and accumulated errors as one line.
 * @param[in] engine Live engine handle.
 * @return Owned diagnostic text, empty when the engine reports nothing.
 */
std::string engineErrors(SWMM_Engine engine) {
    std::string text;
    if (const char* last = swmm_get_last_error_msg(engine))
        text = last;
    const int n = swmm_get_error_count(engine);
    for (int i = 0; i < n; ++i)
        if (const char* e = swmm_get_error_at(engine, i))
            text += std::string(text.empty() ? "" : "; ") + e;
    return text;
}

/**
 * @brief Open a model leniently, as the GUI's save validation does.
 * @param[in] engine Freshly created engine.
 * @param[in] path Model file.
 * @param[in] plugin Input plugin id, or null for the built-in .inp reader.
 * @return Empty on success, otherwise the failure description.
 */
std::string openModel(Engine& engine, const fs::path& path, const char* plugin) {
    swmm_engine_set_lenient_open(engine.handle, 1);
    const int rc = swmm_engine_open(engine.handle, path.string().c_str(), nullptr, nullptr, plugin);
    if (rc == 0)
        return {};
    return "opening " + path.string() + " failed (" + std::to_string(rc) +
           "): " + engineErrors(engine.handle);
}

/**
 * @brief The file a model's 2D results are written to, as the engine resolves it.
 * @param[in] engine Live engine handle.
 * @return Canonical absolute path, empty when the model names none.
 */
std::string resultsFile(SWMM_Engine engine) {
    char absolute[4096] = {}, token[4096] = {};
    if (swmm_file_path_get(engine, SWMM_FILE_OUTPUT_2D, nullptr, absolute, int(sizeof absolute),
                           token, int(sizeof token)) != 0 ||
        absolute[0] == '\0')
        return {};
    std::error_code ec;
    return fs::weakly_canonical(absolute, ec).string();
}

/**
 * @brief Hash a file's bytes (FNV-1a, 64 bit) so equal content compares equal.
 * @param[in] path Existing regular file.
 * @return Hex digest.
 */
std::string contentHash(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::uint64_t h = 1469598103934665603ULL;
    char c;
    while (in.get(c)) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ULL;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

/**
 * @brief Split an .inp line into tokens, keeping a quoted token whole without its quotes.
 * @param[in] line Line without its comment.
 * @return Owned tokens.
 */
std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false, any = false;
    for (char ch : line) {
        if (ch == '"') {
            quoted = !quoted;
            any = true;
        } else if (!quoted && std::isspace(static_cast<unsigned char>(ch))) {
            if (any)
                out.push_back(cur);
            cur.clear();
            any = false;
        } else {
            cur += ch;
            any = true;
        }
    }
    if (any)
        out.push_back(cur);
    return out;
}

/**
 * @brief Drop a trailing comment that starts outside quotes.
 * @param[in] line Raw line.
 * @return The line before its comment.
 */
std::string stripComment(const std::string& line) {
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"')
            quoted = !quoted;
        else if (line[i] == ';' && !quoted)
            return line.substr(0, i);
    }
    return line;
}

/**
 * @brief One field of every row of a section, as written (no canonical form).
 * @param[in] path .inp file.
 * @param[in] section Section name without brackets, upper case.
 * @param[in] field Zero-based field index; rows with fewer fields give "".
 * @return The field of each data row, in file order.
 */
std::vector<std::string> rawField(const fs::path& path, const std::string& section,
                                  std::size_t field) {
    std::ifstream in(path);
    std::string raw, current;
    std::vector<std::string> values;
    while (std::getline(in, raw)) {
        std::istringstream words(stripComment(raw));
        std::vector<std::string> tokens;
        for (std::string word; words >> word;)
            tokens.push_back(word);
        if (tokens.empty())
            continue;
        if (tokens[0].front() == '[')
            current = tokens[0].substr(1, tokens[0].find(']') - 1);
        else if (current == section)
            values.push_back(field < tokens.size() ? tokens[field] : "");
    }
    return values;
}

/**
 * @brief Replace a token naming a file by the file's content (input) or name (output).
 * @param[in] token Unquoted token.
 * @param[in] dir Folder relative paths resolve against (the .inp's folder).
 * @return The canonical token; a negative zero reads as 0, the same value.
 */
std::string canonicalToken(const std::string& token, const fs::path& dir) {
    if (token == "-0")
        return "0";
    std::error_code ec;
    // `path:column` names a column of a file.
    std::vector<std::pair<std::string, std::string>> candidates = {{token, ""}};
    const auto colon = token.rfind(':');
    if (colon != std::string::npos && colon > 0)
        candidates.emplace_back(token.substr(0, colon), token.substr(colon));
    for (const auto& [name, rest] : candidates) {
        fs::path p(name);
        if (p.is_relative())
            p = dir / p;
        if (fs::is_regular_file(p, ec))
            return "<file " + contentHash(p) + ">" + rest;
    }
    // A path to no existing file (an output) compares by its file name; a date such as
    // 01/01/2020 is not a path.
    const bool date = std::all_of(token.begin(), token.end(),
                                  [](unsigned char c) { return std::isdigit(c) || c == '/'; });
    if (!date && (token.find('/') != std::string::npos || token.find('\\') != std::string::npos))
        return fs::path(token).filename().string();
    return token;
}

using Sections = std::map<std::string, std::vector<std::string>>;

/**
 * @brief Read an .inp file into canonical lines per section.
 *
 * An external 2D mesh file ([2D_MESH_FILE] FILE) is replaced by the sections it holds, so a
 * mesh kept in a file and the same mesh written inline compare equal.
 *
 * @param[in] path .inp (or mesh) file.
 * @param[in,out] out Sections to append to.
 */
void readSections(const fs::path& path, Sections& out) {
    std::ifstream in(path);
    std::string raw, section;
    const fs::path dir = path.parent_path();
    while (std::getline(in, raw)) {
        if (!raw.empty() && raw.back() == '\r')
            raw.pop_back();
        const std::string line = stripComment(raw);
        const auto words = tokenize(line);
        if (words.empty())
            continue;
        if (words[0].front() == '[') {
            section = words[0].substr(1, words[0].find(']') - 1);
            std::transform(section.begin(), section.end(), section.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            continue;
        }
        if (section == "2D_MESH_FILE" && words.size() > 1 && words[0] == "FILE") {
            fs::path mesh(words[1]);
            if (mesh.is_relative())
                mesh = dir / mesh;
            std::error_code ec;
            if (fs::is_regular_file(mesh, ec)) {
                readSections(mesh, out);
                continue;
            }
        }
        // A file the model writes compares by its name: the copy in a moved container still
        // names it relative to the container, where it does not exist yet.
        auto tokens = words;
        auto upper = [](std::string w) {
            std::transform(w.begin(), w.end(), w.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            return w;
        };
        if ((section == "FILES" && tokens.size() > 2 && upper(tokens[0]) == "SAVE") ||
            (section == "RESTART" && tokens.size() > 1 && upper(tokens[0]) == "RECORD_FILE") ||
            (section == "2D_OPTIONS" && tokens.size() > 1 && upper(tokens[0]) == "OUTPUT_FILE")) {
            std::string& output = tokens[section == "FILES" ? 2 : 1];
            output = fs::path(output).filename().string();
        }
        // [LID_USAGE] ... RptFile (the ninth field) is a report the run writes.
        if (section == "LID_USAGE" && tokens.size() > 8 && tokens[8] != "*")
            tokens[8] = fs::path(tokens[8]).filename().string();
        std::string canonical;
        for (const auto& w : tokens)
            canonical += (canonical.empty() ? "" : " ") + canonicalToken(w, dir);
        out[section].push_back(canonical);
    }
}

/**
 * @brief Drop a polygon's closing vertex (a repeat of its first).
 *
 * A GeoPackage stores closed rings, so a polygon written open comes back closed; both describe
 * the same area.
 *
 * @param[in,out] sections Sections whose [POLYGONS] are normalized.
 */
void openPolygons(Sections& sections) {
    auto found = sections.find("POLYGONS");
    if (found == sections.end())
        return;
    std::vector<std::string> open;
    const auto& lines = found->second;
    auto nameOf = [](const std::string& line) { return line.substr(0, line.find(' ')); };
    for (std::size_t i = 0; i < lines.size();) {
        std::size_t j = i;
        while (j < lines.size() && nameOf(lines[j]) == nameOf(lines[i]))
            ++j;
        const bool closed = j - i > 3 && lines[j - 1] == lines[i];
        open.insert(open.end(), lines.begin() + static_cast<std::ptrdiff_t>(i),
                    lines.begin() + static_cast<std::ptrdiff_t>(closed ? j - 1 : j));
        i = j;
    }
    found->second = std::move(open);
}

/**
 * @brief Describe how two models' sections differ.
 * @param[in] expected Sections of the reference .inp (A).
 * @param[in] actual Sections after the container round trip.
 * @return Empty when equal, otherwise a readable report naming each differing section.
 */
std::string compareSections(const Sections& expected, const Sections& actual) {
    std::ostringstream report;
    std::set<std::string> names;
    for (const auto& [name, _] : expected)
        names.insert(name);
    for (const auto& [name, _] : actual)
        names.insert(name);
    for (const auto& name : names) {
        const auto e = expected.find(name);
        const auto a = actual.find(name);
        if (a == actual.end()) {
            report << "[" << name << "] missing (" << e->second.size() << " lines)\n";
            continue;
        }
        if (e == expected.end()) {
            report << "[" << name << "] added (" << a->second.size() << " lines)\n";
            continue;
        }
        if (e->second == a->second)
            continue;
        std::multiset<std::string> lost(e->second.begin(), e->second.end());
        std::multiset<std::string> gained;
        for (const auto& line : a->second) {
            const auto it = lost.find(line);
            if (it != lost.end())
                lost.erase(it);
            else
                gained.insert(line);
        }
        // Node order follows the order the .inp writer puts the node sections in, so an
        // .inp save reorders [COORDINATES] the same way; only its content counts.
        if (name == "COORDINATES" && lost.empty() && gained.empty())
            continue;
        // Options and edge boundary conditions are keyed rows: their order changes nothing
        // unless a key repeats, when the last row wins.
        if ((name == "OPTIONS" || name == "2D_BOUNDARY_CONDITIONS") && lost.empty() &&
            gained.empty()) {
            const std::size_t keyWords = name == "OPTIONS" ? 1 : 2;
            std::set<std::string> keys;
            bool repeated = false;
            for (const auto& line : e->second) {
                std::istringstream words(line);
                std::string key, word;
                for (std::size_t k = 0; k < keyWords && words >> word; ++k)
                    key += word + " ";
                repeated |= !keys.insert(key).second;
            }
            if (!repeated)
                continue;
        }
        report << "[" << name << "] differs: " << lost.size() << " lost, " << gained.size()
               << " gained" << (lost.empty() && gained.empty() ? " (order only)" : "") << "\n";
        int shown = 0;
        for (const auto& line : lost) {
            if (++shown > 5)
                break;
            report << "  - " << line << "\n";
        }
        shown = 0;
        for (const auto& line : gained) {
            if (++shown > 5)
                break;
            report << "  + " << line << "\n";
        }
    }
    return report.str();
}

/**
 * @brief Every option the engine reports for a model, standard and extension keys alike.
 * @param[in] engine Live engine handle.
 * @return Value by key; extension keys carry an "ext:" prefix. A key the engine refuses to
 *     report is absent.
 */
std::map<std::string, std::string> optionValues(SWMM_Engine engine) {
    std::map<std::string, std::string> values;
    char key[256] = {}, value[4096] = {};
    for (int i = 0; i < swmm_options_key_count(); ++i)
        if (swmm_options_key_at(i, key, int(sizeof key)) == 0 &&
            swmm_options_get(engine, key, value, int(sizeof value)) == 0)
            values[key] = value;
    int count = 0;
    if (swmm_options_ext_key_count(engine, &count) == 0)
        for (int i = 0; i < count; ++i)
            if (swmm_options_ext_key_at(engine, i, key, int(sizeof key)) == 0 &&
                swmm_options_get_ext(engine, key, value, int(sizeof value)) == 0)
                values[std::string("ext:") + key] = value;
    return values;
}

/**
 * @brief Describe how two models' options differ.
 * @param[in] expected Options of the model as read from the .inp.
 * @param[in] actual Options after the container round trip.
 * @return Empty when equal, otherwise one line per differing key.
 */
std::string compareOptions(const std::map<std::string, std::string>& expected,
                           const std::map<std::string, std::string>& actual) {
    // Paths the other checks compare by what they name: the 2D results file by the file it
    // resolves to, and the external mesh by the sections it holds (a container embeds it).
    const std::set<std::string> paths = {"ext:OUTPUT_FILE", "ext:MESH_FILE"};
    std::string report;
    std::set<std::string> keys;
    for (const auto& [key, _] : expected)
        keys.insert(key);
    for (const auto& [key, _] : actual)
        keys.insert(key);
    for (const auto& key : keys) {
        if (paths.count(key))
            continue;
        const auto e = expected.find(key);
        const auto a = actual.find(key);
        const std::string want = e == expected.end() ? "<none>" : "\"" + e->second + "\"";
        const std::string got = a == actual.end() ? "<none>" : "\"" + a->second + "\"";
        if (want != got)
            report += "  option " + key + ": " + want + " became " + got + "\n";
    }
    return report;
}

/// The corpus: fixtures plus any OPENSWMM_CONTAINER_CORPUS directories.
std::vector<fs::path> corpus() {
    std::vector<fs::path> models;
    // Fixtures written for this test, then existing ones whose models read external files
    // (rain, time series, climate, hot start and interface files) or cover the .inp grammar.
    // (gage_roundtrip/ and io4_roundtrip/ are left out: their tests rewrite them on every run.)
    std::vector<fs::path> dirs = {"container_roundtrip", "inp_roundtrip",  "rain_series",
                                  "hotstart_compat",     "precip_scaling", "temp_interpolation"};
    if (const char* extra = std::getenv("OPENSWMM_CONTAINER_CORPUS")) {
        std::stringstream list(extra);
        std::string dir;
        while (std::getline(list, dir, ':'))
            if (!dir.empty())
                dirs.emplace_back(dir);
    }
    std::error_code ec;
    for (const auto& dir : dirs) {
        for (auto it = fs::recursive_directory_iterator(dir, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const auto& p = it->path();
            const std::string text = p.string();
            // Skip this test's own output, containers' restored copies, and files other
            // tests generate (named _*, ignored by git).
            if (p.filename().string().front() == '_' || text.find("_out/") != std::string::npos ||
                text.find(".scratch/") != std::string::npos ||
                text.find(".resources/") != std::string::npos)
                continue;
            if (it->is_regular_file(ec) && p.extension() == ".inp")
                models.push_back(p);
        }
    }
    std::sort(models.begin(), models.end());
    return models;
}

/// A gtest-safe name for a corpus model: its folder and stem.
std::string caseName(const fs::path& model) {
    std::string name = model.parent_path().filename().string() + "_" + model.stem().string();
    for (char& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    return name;
}

class ContainerRoundTrip : public ::testing::TestWithParam<fs::path> {
protected:
    /**
     * @brief Save the model into a container, reopen it (in place and moved), and compare.
     * @param[in] source Engine holding the model as read from the .inp.
     * @param[in] reference Sections of A.inp.
     * @param[in] out This model's output folder.
     * @param[in] extension Container extension, e.g. ".gpkg".
     * @param[in] plugin Writer/reader plugin id.
     * @param[in] missing Name of an input file that does not exist, which the save must warn
     *     about; empty when every input exists.
     * @param[in,out] report Appended with every difference found.
     */
    static void roundTrip(Engine& source, const Sections& reference, const fs::path& out,
                          const std::string& extension, const char* plugin,
                          const std::string& missing, std::string& report) {
        const fs::path container = out / ("model" + extension);
        // The warning list is cumulative: only those this save adds belong to it.
        const int warningsBefore = swmm_get_warning_count(source.handle);
        const int rc =
            swmm_model_write_with_plugin(source.handle, container.string().c_str(), plugin);
        const std::string errors = rc != 0 ? engineErrors(source.handle) : "";
        std::error_code exists;
        if (rc != 0 && fs::exists(container, exists))
            report += extension + ": the failed save left " + container.string() + " behind\n";
        if (rc != 0) {
            report += extension + ": save failed: " + errors + "\n";
            return;
        }
        if (!missing.empty()) {
            // The model reads a file that does not exist yet: the container names it and the
            // save warns.
            bool warned = false;
            for (int i = swmm_get_warning_count(source.handle) - 1; i >= warningsBefore && !warned;
                 --i)
                if (const char* w = swmm_get_warning_at(source.handle, i))
                    warned = std::string(w).find(missing) != std::string::npos &&
                             std::string(w).find("does not exist") != std::string::npos;
            if (!warned)
                report += extension + ": no save warning names the missing " + missing + "\n";
        }
        const fs::path movedDir = out / ("moved" + extension);
        std::error_code ec;
        fs::create_directories(movedDir, ec);
        const fs::path moved = movedDir / container.filename();
        fs::copy_file(container, moved, fs::copy_options::overwrite_existing, ec);
        // The moved container, written back to .inp in a folder of its own.
        const fs::path back = out / ("back" + extension) / "model.inp";
        fs::create_directories(back.parent_path(), ec);

        for (const auto& [label, path] :
             {std::pair<std::string, fs::path>{"in place", container}, {"moved", moved}}) {
            Engine reopened;
            const std::string err = openModel(reopened, path, plugin);
            if (!err.empty()) {
                report += extension + " " + label + ": reopen failed: " + err + "\n";
                continue;
            }
            const fs::path text =
                path.parent_path() /
                ("model" + extension + (label == "moved" ? ".moved" : "") + ".inp");
            if (swmm_model_write(reopened.handle, text.string().c_str()) != 0) {
                report += extension + " " + label +
                          ": writing .inp failed: " + engineErrors(reopened.handle) + "\n";
                continue;
            }
            // A container saved in place, beside A.inp, names a LID report file as A.inp does.
            if (label == "in place" &&
                rawField(text, "LID_USAGE", 8) != rawField(out / "A.inp", "LID_USAGE", 8))
                report += extension + " in place: a LID report file is named differently\n";
            // A container saved in place keeps writing the results file the model names.
            if (label == "in place" && resultsFile(reopened.handle) != resultsFile(source.handle))
                report += extension + " in place: the 2D results file " +
                          resultsFile(source.handle) + " became " + resultsFile(reopened.handle) +
                          "\n";
            Sections actual;
            readSections(text, actual);
            openPolygons(actual);
            const std::string diff = compareSections(reference, actual);
            if (!diff.empty())
                report += extension + " " + label + ":\n" + diff;
            // The .inp text can fall back on a second store the engine keeps, so compare what
            // the engine reports for every option too.
            const std::string options =
                compareOptions(optionValues(source.handle), optionValues(reopened.handle));
            if (!options.empty())
                report += extension + " " + label + ":\n" + options;
            if (label == "moved" && swmm_model_write(reopened.handle, back.string().c_str()) != 0)
                report += extension +
                          ": writing it back to .inp failed: " + engineErrors(reopened.handle) +
                          "\n";
        }
        // The .inp carries copies of the files the container carried: without the container it
        // still names files with the same content.
        fs::rename(movedDir, movedDir.string() + ".gone", ec);
        if (ec)
            report += extension + ": cannot take the moved container away: " + ec.message() + "\n";
        else if (fs::exists(back, ec)) {
            Sections actual;
            readSections(back, actual);
            openPolygons(actual);
            const std::string diff = compareSections(reference, actual);
            if (!diff.empty())
                report += extension + " back to .inp, without the container:\n" + diff;
        }
    }
};

TEST_P(ContainerRoundTrip, KeepsTheModelAndItsInputs) {
    const fs::path model = GetParam();
    // Models whose reference .inp cannot represent them.
    const std::map<std::string, std::string> notComparable = {
        {"rain_series/rain_us.inp",
         "its rain files are named relative to the working folder, which the run falls back "
         "to; A.inp, written in another folder, cannot reach them, while the containers carry "
         "the files"}};
    if (const auto skip = notComparable.find(model.generic_string()); skip != notComparable.end())
        GTEST_SKIP() << skip->second;
    const fs::path out = fs::path("container_roundtrip_out") / caseName(model);
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);

    Engine source;
    const std::string err = openModel(source, model, nullptr);
    if (!err.empty())
        GTEST_SKIP() << "the source model does not open, so it is not a container case: " << err;
    const fs::path a = out / "A.inp";
    ASSERT_EQ(swmm_model_write(source.handle, a.string().c_str()), 0)
        << engineErrors(source.handle);
    Sections reference;
    readSections(a, reference);
    openPolygons(reference);

    // Models that read a file that does not exist: the containers name it instead of a copy.
    const std::map<std::string, std::string> missingInput = {
        {"rain_series/rain_ts_missing.inp", "no_such_file.csv"}};
    const auto found = missingInput.find(model.generic_string());
    const std::string missing = found == missingInput.end() ? "" : found->second;

    std::string report;
    roundTrip(source, reference, out, ".gpkg", kGeoPackage, missing, report);
    roundTrip(source, reference, out, ".h5", kHdf5, missing, report);
    std::ofstream(out / "diff.txt") << (report.empty() ? "no differences\n" : report);
    EXPECT_TRUE(report.empty()) << model.string() << "\n" << report;
}

/**
 * @brief Every model row of a GeoPackage as text, table by table, in stored order.
 *
 * Takes each table with a simulation_id column except the run catalogue and run output, and
 * every column except fid (a save deletes and re-inserts, so fid values move). Numbers print
 * with 17 significant digits and BLOBs as hex.
 *
 * @param[in] container Existing GeoPackage, not open elsewhere in this process.
 * @param[in] only When not empty, the only tables to read.
 * @return Rows by table name; a table that cannot be read holds its SQLite error as one row.
 */
std::map<std::string, std::vector<std::string>> modelRows(const fs::path& container,
                                                          const std::set<std::string>& only = {}) {
    std::map<std::string, std::vector<std::string>> rows;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(container.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) !=
        SQLITE_OK) {
        rows["(open)"].push_back(db ? sqlite3_errmsg(db) : "cannot open");
        sqlite3_close(db);
        return rows;
    }
    const std::set<std::string> runOutput = {
        "simulations",           "result_timeseries",      "result_summary",    "restart_records",
        "restart_record_chunks", "result_control_actions", "result_run_events", "result_runs",
        "result_objects",        "result_steps",           "result_blocks"};
    std::vector<std::string> tables;
    sqlite3_stmt* list = nullptr;
    sqlite3_prepare_v2(db,
                       "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE "
                       "'sqlite_%' AND name NOT LIKE 'gpkg_%' AND name NOT LIKE 'rtree_%'",
                       -1, &list, nullptr);
    while (list && sqlite3_step(list) == SQLITE_ROW)
        tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(list, 0)));
    sqlite3_finalize(list);
    for (const auto& table : tables) {
        if (runOutput.contains(table) || (!only.empty() && !only.contains(table)))
            continue;
        std::string columns;
        bool partitioned = false;
        sqlite3_stmt* info = nullptr;
        sqlite3_prepare_v2(db, ("PRAGMA table_info(" + table + ")").c_str(), -1, &info, nullptr);
        while (info && sqlite3_step(info) == SQLITE_ROW) {
            const std::string column = reinterpret_cast<const char*>(sqlite3_column_text(info, 1));
            partitioned |= column == "simulation_id";
            if (column != "fid")
                columns += (columns.empty() ? "\"" : ", \"") + column + "\"";
        }
        sqlite3_finalize(info);
        if (!partitioned)
            continue;
        auto& out = rows[table];
        sqlite3_stmt* select = nullptr;
        if (sqlite3_prepare_v2(db,
                               ("SELECT " + columns + " FROM " + table +
                                openswmm::scn_test::inStoredOrder(db, table))
                                   .c_str(),
                               -1, &select, nullptr) != SQLITE_OK) {
            out.push_back(sqlite3_errmsg(db));
            sqlite3_finalize(select);
            continue;
        }
        while (sqlite3_step(select) == SQLITE_ROW) {
            std::string row;
            for (int c = 0; c < sqlite3_column_count(select); ++c) {
                row += c ? " | " : "";
                switch (sqlite3_column_type(select, c)) {
                case SQLITE_NULL:
                    row += "NULL";
                    break;
                case SQLITE_FLOAT: {
                    char number[40];
                    std::snprintf(number, sizeof(number), "%.17g",
                                  sqlite3_column_double(select, c));
                    row += number;
                    break;
                }
                case SQLITE_BLOB: {
                    const auto* bytes =
                        static_cast<const unsigned char*>(sqlite3_column_blob(select, c));
                    row += "x";
                    for (int k = 0; k < sqlite3_column_bytes(select, c); ++k) {
                        char hex[3];
                        std::snprintf(hex, sizeof(hex), "%02x", bytes[k]);
                        row += hex;
                    }
                    break;
                }
                default:
                    row += reinterpret_cast<const char*>(sqlite3_column_text(select, c));
                }
            }
            out.push_back(std::move(row));
        }
        sqlite3_finalize(select);
    }
    sqlite3_close(db);
    return rows;
}

/**
 * @brief Describe how two containers' model rows differ.
 * @param[in] first Rows of the first container, from modelRows().
 * @param[in] second Rows of the second container.
 * @return Empty when equal; else one entry per differing table, with its first differing row.
 */
std::string compareRows(const std::map<std::string, std::vector<std::string>>& first,
                        const std::map<std::string, std::vector<std::string>>& second) {
    std::string report;
    const auto clip = [](const std::string& row) {
        return row.size() > 400 ? row.substr(0, 400) + " ..." : row;
    };
    std::set<std::string> tables;
    for (const auto& [table, rows] : first)
        tables.insert(table);
    for (const auto& [table, rows] : second)
        tables.insert(table);
    for (const auto& table : tables) {
        static const std::vector<std::string> none;
        const auto a = first.find(table), b = second.find(table);
        const auto& want = a == first.end() ? none : a->second;
        const auto& got = b == second.end() ? none : b->second;
        if (want == got)
            continue;
        report += "  " + table + ": " + std::to_string(want.size()) + " rows, then " +
                  std::to_string(got.size()) + "\n";
        for (std::size_t i = 0; i < std::max(want.size(), got.size()); ++i) {
            const std::string x = i < want.size() ? want[i] : "(no row)";
            const std::string y = i < got.size() ? got[i] : "(no row)";
            if (x != y) {
                report += "    row " + std::to_string(i + 1) + " first:  " + clip(x) + "\n" +
                          "    row " + std::to_string(i + 1) + " second: " + clip(y) + "\n";
                break;
            }
        }
    }
    return report;
}

// A GeoPackage is a fixed point of read and save: a model read from one container and saved
// under another name stores the same rows (#346). Row order counts, and so does every byte of
// a geometry.
TEST_P(ContainerRoundTrip, ASecondGeoPackageStoresTheSameRows) {
    const fs::path model = GetParam();
    const fs::path out = fs::path("container_roundtrip_out") / (caseName(model) + "_second_save");
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    const fs::path first = out / "first.gpkg", second = out / "second.gpkg";
    {
        Engine source;
        const std::string err = openModel(source, model, nullptr);
        if (!err.empty())
            GTEST_SKIP() << "the source model does not open, so it is not a container case: "
                         << err;
        ASSERT_EQ(swmm_model_write_with_plugin(source.handle, first.string().c_str(), kGeoPackage),
                  0)
            << engineErrors(source.handle);
    }
    {
        Engine reopened;
        ASSERT_EQ(openModel(reopened, first, kGeoPackage), "");
        ASSERT_EQ(
            swmm_model_write_with_plugin(reopened.handle, second.string().c_str(), kGeoPackage), 0)
            << engineErrors(reopened.handle);
    }
    const std::string report = compareRows(modelRows(first), modelRows(second));
    std::ofstream(out / "diff.txt") << (report.empty() ? "no differences\n" : report);
    EXPECT_TRUE(report.empty()) << model.string() << "\n" << report;
}

INSTANTIATE_TEST_SUITE_P(Corpus, ContainerRoundTrip, ::testing::ValuesIn(corpus()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             return caseName(info.param);
                         });

// An input file that exists but cannot be read fails the save, names the file, and leaves no
// container behind at a new path.
TEST(ContainerSave, AnUnreadableInputFailsTheSaveAndLeavesNoFile) {
#ifdef _WIN32
    GTEST_SKIP() << "Windows has no owner-read permission to remove";
#else
    const fs::path out = fs::path("container_roundtrip_out") / "unreadable_input";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    for (const char* name : {"two_station_rain.inp", "two_station_rain.dat"})
        fs::copy_file(fs::path("container_roundtrip") / name, out / name, ec);
    Engine source;
    ASSERT_EQ(openModel(source, out / "two_station_rain.inp", nullptr), "");

    const fs::path rain = out / "two_station_rain.dat";
    fs::permissions(rain, fs::perms::none, ec);
    for (const auto& [extension, plugin] :
         {std::pair<std::string, const char*>{".gpkg", kGeoPackage}, {".h5", kHdf5}}) {
        const fs::path container = out / ("model" + extension);
        EXPECT_NE(swmm_model_write_with_plugin(source.handle, container.string().c_str(), plugin),
                  0)
            << extension;
        EXPECT_NE(engineErrors(source.handle).find("two_station_rain.dat"), std::string::npos)
            << extension << ": " << engineErrors(source.handle);
        for (const char* suffix : {"", "-wal", "-shm", "-journal"})
            EXPECT_FALSE(fs::exists(container.string() + suffix)) << container << suffix;
    }
    fs::permissions(rain, fs::perms::owner_read | fs::perms::owner_write, ec);
#endif
}

/// Removes write permission from a folder for the scope of a check.
struct ReadOnlyFolder {
    fs::path folder;
    explicit ReadOnlyFolder(fs::path path) : folder(std::move(path)) {
        fs::permissions(folder, fs::perms::owner_read | fs::perms::owner_exec);
    }
    ReadOnlyFolder(const ReadOnlyFolder&) = delete;
    ReadOnlyFolder& operator=(const ReadOnlyFolder&) = delete;
    ~ReadOnlyFolder() {
        std::error_code ec;
        fs::permissions(folder, fs::perms::owner_all, ec);
    }
    /// False for a user, such as root, whom permissions do not stop.
    [[nodiscard]] bool holds() const { return !std::ofstream(folder / "probe").is_open(); }
};

/// The temporary folder an engine warning names, or empty when no warning names one.
fs::path unpackedIn(SWMM_Engine engine) {
    for (int i = 0; i < swmm_get_warning_count(engine); ++i) {
        const std::string text = swmm_get_warning_at(engine, i);
        const std::string before = "are unpacked in '";
        if (const auto at = text.find(before); at != std::string::npos) {
            const auto from = at + before.size();
            return text.substr(from, text.find('\'', from) - from);
        }
    }
    return {};
}

// A container opens from a folder that cannot be written, with the model its .inp gives. The
// files it carries are unpacked into a temporary folder, which a warning names and which goes
// when the engine closes; a container that carries none needs no such folder. An older
// GeoPackage, whose input files are rebuilt from tables, opens the same way.
TEST(ContainerSave, AContainerInAReadOnlyFolderOpens) {
#ifdef _WIN32
    GTEST_SKIP() << "Windows has no folder write permission to remove this way";
#else
    struct Case {
        std::string model, extension;
        const char* plugin;
        bool unpacks, older;
    };
    for (const auto& c : std::vector<Case>{
             {"dummy_conduit", ".gpkg", kGeoPackage, false, false},
             {"two_station_rain", ".gpkg", kGeoPackage, true, false},
             {"two_station_rain", ".gpkg", kGeoPackage, true, true},
             {"process_component", ".gpkg", kGeoPackage, true, false},
             {"dummy_conduit", ".h5", kHdf5, false, false},
             {"two_station_rain", ".h5", kHdf5, true, false},
             {"process_component", ".h5", kHdf5, true, false},
         }) {
        SCOPED_TRACE(c.model + c.extension + (c.older ? " (older)" : ""));
        const fs::path out = fs::path("container_roundtrip_out") / "read_only_folder" /
                             (c.model + c.extension + (c.older ? "_older" : ""));
        std::error_code ec;
        fs::permissions(out / "locked", fs::perms::owner_all, ec);
        fs::remove_all(out, ec);
        fs::create_directories(out / "locked");
        const fs::path container = out / "locked" / ("model" + c.extension);
        {
            Engine source;
            ASSERT_EQ(openModel(source, "container_roundtrip/" + c.model + ".inp", nullptr), "");
            ASSERT_EQ(swmm_model_write(source.handle, (out / "A.inp").string().c_str()), 0);
            ASSERT_EQ(
                swmm_model_write_with_plugin(source.handle, container.string().c_str(), c.plugin),
                0)
                << engineErrors(source.handle);
        }
        if (c.older) {
            sqlite3* db = nullptr;
            ASSERT_EQ(sqlite3_open(container.string().c_str(), &db), SQLITE_OK);
            const int rc = sqlite3_exec(db, "UPDATE model_supplement SET version = 1", nullptr,
                                        nullptr, nullptr);
            sqlite3_close(db);
            ASSERT_EQ(rc, SQLITE_OK);
        }
        fs::path temporary;
        {
            const ReadOnlyFolder locked(out / "locked");
            if (!locked.holds())
                GTEST_SKIP() << "this user can write to a read-only folder";
            Engine reopened;
            ASSERT_EQ(openModel(reopened, container, c.plugin), "");
            temporary = unpackedIn(reopened.handle);
            EXPECT_EQ(!temporary.empty(), c.unpacks);
            if (c.unpacks) {
                EXPECT_TRUE(fs::is_directory(temporary)) << temporary;
            }
            ASSERT_EQ(swmm_model_write(reopened.handle, (out / "B.inp").string().c_str()), 0)
                << engineErrors(reopened.handle);
            Sections expected, actual;
            readSections(out / "A.inp", expected);
            readSections(out / "B.inp", actual);
            // An older file names its rebuilt copies by gage, so only its content is compared.
            if (c.older)
                EXPECT_EQ(actual["SUBCATCHMENTS"], expected["SUBCATCHMENTS"]);
            else
                EXPECT_EQ(compareSections(expected, actual), "");
            EXPECT_EQ(std::distance(fs::directory_iterator(out / "locked"), {}), 1)
                << "something was written beside the container";
        }
        EXPECT_FALSE(c.unpacks && fs::exists(temporary)) << temporary << " was left behind";
    }
#endif
}

// A container that cannot be read gives its reason: a missing file and a file of another kind.
TEST(ContainerSave, AContainerThatCannotBeReadSaysWhy) {
    const fs::path out = fs::path("container_roundtrip_out") / "unreadable_container";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out);
    for (const auto& [extension, plugin] :
         {std::pair<std::string, const char*>{".gpkg", kGeoPackage}, {".h5", kHdf5}}) {
        std::ofstream(out / ("text" + extension)) << std::string(2000, 'x');
        for (const std::string name : {"missing", "text"}) {
            const fs::path container = out / (name + extension);
            SCOPED_TRACE(container);
            Engine engine;
            EXPECT_NE(swmm_engine_open(engine.handle, container.string().c_str(), nullptr, nullptr,
                                       plugin),
                      0);
            const std::string last = swmm_get_last_error_msg(engine.handle);
            EXPECT_FALSE(last.empty());
            if (extension == ".gpkg") {
                EXPECT_NE(last.find(container.filename().string()), std::string::npos) << last;
            }
        }
    }
}

// A .gpkg written before model_supplement version 2 stored pump startup/shutoff depths in
// internal feet, which the engine converts again on open; opening it gives back the authored
// depths.
TEST(ContainerSave, AnOlderGeoPackageGivesBackItsPumpDepths) {
    const fs::path out = fs::path("container_roundtrip_out") / "older_pump_depths";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    Engine source;
    ASSERT_EQ(openModel(source, "container_roundtrip/si_pumps.inp", nullptr), "");
    ASSERT_EQ(swmm_model_write(source.handle, (out / "A.inp").string().c_str()), 0);
    const fs::path container = out / "model.gpkg";
    ASSERT_EQ(swmm_model_write_with_plugin(source.handle, container.string().c_str(), kGeoPackage),
              0)
        << engineErrors(source.handle);
    {
        // As a version-1 writer left them: feet, where the model's lengths are metres.
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(container.string().c_str(), &db), SQLITE_OK);
        const int rc = sqlite3_exec(db,
                                    "UPDATE pumps SET startup_depth = startup_depth / 0.3048, "
                                    "shutoff_depth = shutoff_depth / 0.3048; "
                                    "UPDATE model_supplement SET version = 1",
                                    nullptr, nullptr, nullptr);
        sqlite3_close(db);
        ASSERT_EQ(rc, SQLITE_OK);
    }
    Engine reopened;
    ASSERT_EQ(openModel(reopened, container, kGeoPackage), "");
    ASSERT_EQ(swmm_model_write(reopened.handle, (out / "model.gpkg.inp").string().c_str()), 0);
    Sections expected, actual;
    readSections(out / "A.inp", expected);
    readSections(out / "model.gpkg.inp", actual);
    const auto& want = expected["PUMPS"];
    const auto& got = actual["PUMPS"];
    ASSERT_EQ(got.size(), want.size());
    ASSERT_EQ(want.size(), 2u);
    for (std::size_t i = 0; i < want.size(); ++i) {
        std::istringstream a(want[i]), b(got[i]);
        std::string x, y;
        while (a >> x && b >> y) {
            char* end = nullptr;
            const double vx = std::strtod(x.c_str(), &end);
            if (*end != '\0' || x == y)
                EXPECT_EQ(y, x) << want[i] << " | " << got[i];
            else
                EXPECT_NEAR(std::strtod(y.c_str(), nullptr), vx, 1e-12 * std::abs(vx))
                    << want[i] << " | " << got[i];
        }
    }
}

// A junction's max depth is saved as authored (scenario provenance, phase 2 finding 6). The open
// raises it to the crown of a connected link, as legacy link_validate does for the run, and a save
// wrote the raised depth, so a load and a save changed a depth nobody edited. A depth set through
// the API is saved as set.
TEST(ContainerSave, AJunctionKeepsItsAuthoredMaxDepth) {
    const fs::path out = fs::path("container_roundtrip_out") / "authored_max_depth";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    auto depthIn = [](const fs::path& inp) {
        const auto depths = rawField(inp, "JUNCTIONS", 2);
        return depths.size() == 1 ? std::strtod(depths[0].c_str(), nullptr) : -1.0;
    };
    for (const std::string units : {"CFS", "CMS"}) {
        SCOPED_TRACE(units);
        const fs::path dir = out / units;
        fs::create_directories(dir, ec);
        const fs::path model = dir / "model.inp";
        std::ofstream(model) << "[OPTIONS]\nFLOW_UNITS " << units
                             << "\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
                                "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\n"
                                "ROUTING_STEP 5\nREPORT_STEP 00:05:00\n\n"
                                "[JUNCTIONS]\nJ0 10.0 1.0 0 0 0\n\n[OUTFALLS]\nOUT 7.0 FREE NO\n\n"
                                "[CONDUITS]\nC1 J0 OUT 400 0.013 0 0 0\n\n"
                                "[XSECTIONS]\nC1 CIRCULAR 1.5 0 0 0\n";
        Engine source;
        ASSERT_EQ(openModel(source, model, nullptr), "");
        const int j0 = swmm_node_index(source.handle, "J0");
        double depth = 0.0;
        ASSERT_EQ(swmm_node_get_max_depth(source.handle, j0, &depth), 0);
        EXPECT_NEAR(depth, 1.5, 1e-9) << "the run uses the crown";

        const fs::path written = dir / "written.inp";
        ASSERT_EQ(swmm_model_write(source.handle, written.string().c_str()), 0);
        EXPECT_NEAR(depthIn(written), 1.0, 1e-9) << "the .inp keeps the authored depth";

        const fs::path container = dir / "model.gpkg";
        ASSERT_EQ(
            swmm_model_write_with_plugin(source.handle, container.string().c_str(), kGeoPackage), 0)
            << engineErrors(source.handle);
        {
            sqlite3* db = nullptr;
            ASSERT_EQ(sqlite3_open(container.string().c_str(), &db), SQLITE_OK);
            sqlite3_stmt* q = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT max_depth FROM nodes WHERE node_id = 'J0'", -1,
                                         &q, nullptr),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(q), SQLITE_ROW);
            // The GeoPackage stores lengths in feet.
            EXPECT_NEAR(sqlite3_column_double(q, 0), units == "CMS" ? 1.0 / 0.3048 : 1.0, 1e-9)
                << "the GeoPackage keeps the authored depth";
            sqlite3_finalize(q);
            sqlite3_close(db);
        }

        Engine reopened;
        ASSERT_EQ(openModel(reopened, container, kGeoPackage), "");
        ASSERT_EQ(swmm_node_get_max_depth(reopened.handle, j0, &depth), 0);
        EXPECT_NEAR(depth, 1.5, 1e-9) << "the reopened model's run uses the crown";
        const fs::path again = dir / "from_gpkg.inp";
        ASSERT_EQ(swmm_model_write(reopened.handle, again.string().c_str()), 0);
        EXPECT_NEAR(depthIn(again), 1.0, 1e-9);

        ASSERT_EQ(swmm_node_set_max_depth(reopened.handle, j0, 1.25), 0);
        const fs::path edited = dir / "edited.inp";
        ASSERT_EQ(swmm_model_write(reopened.handle, edited.string().c_str()), 0);
        EXPECT_NEAR(depthIn(edited), 1.25, 1e-9) << "a depth set through the API is saved as set";
    }
}

// A GeoPackage written before #346 keyed its triangle-coupling and boundary-condition rows to
// mesh_2d_triangles and stopped boundary edges at 2, so it refused a quad cell; one written
// before #347 carries a second index on raingage_data. Opening such a file for writing rebuilds
// the two tables with their rows and drops the index.
TEST(ContainerSave, AnOlderGeoPackageGivesUpItsTriangleKeysAndKeepsItsRows) {
    const fs::path out = fs::path("container_roundtrip_out") / "older_mesh_tables";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    const fs::path container = out / "model.gpkg";
    {
        Engine source;
        ASSERT_EQ(openModel(source, "container_roundtrip/quad_cells.inp", nullptr), "");
        ASSERT_EQ(
            swmm_model_write_with_plugin(source.handle, container.string().c_str(), kGeoPackage), 0)
            << engineErrors(source.handle);
    }
    const std::set<std::string> tables = {"mesh_2d_triangle_coupling",
                                          "mesh_2d_boundary_conditions"};
    const auto scalar = [&](const char* sql) {
        sqlite3* db = nullptr;
        sqlite3_stmt* statement = nullptr;
        std::string text;
        sqlite3_open_v2(container.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
        if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK &&
            sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_text(statement, 0))
            text = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return text;
    };
    {
        // As an older writer left them. The quad's rows are kept: such a file could not hold
        // them, but the rebuild must carry whatever it finds. One flag is cleared to show that
        // the "authored" columns travel too.
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(container.string().c_str(), &db), SQLITE_OK);
        char* error = nullptr;
        const int rc = sqlite3_exec(
            db,
            "PRAGMA foreign_keys=OFF; PRAGMA ignore_check_constraints=ON;"
            "ALTER TABLE mesh_2d_triangle_coupling RENAME TO coupling_new;"
            "CREATE TABLE mesh_2d_triangle_coupling ("
            " fid INTEGER PRIMARY KEY AUTOINCREMENT, simulation_id TEXT NOT NULL,"
            " tri_idx INTEGER NOT NULL, node_id TEXT NOT NULL,"
            " coupling_cd REAL NOT NULL DEFAULT 0.65, coupling_area REAL NOT NULL DEFAULT 1.0,"
            " FOREIGN KEY (simulation_id, tri_idx)"
            "  REFERENCES mesh_2d_triangles(simulation_id, tri_idx)"
            "  ON DELETE CASCADE ON UPDATE CASCADE,"
            " FOREIGN KEY (simulation_id, node_id) REFERENCES nodes(simulation_id, node_id)"
            "  ON DELETE CASCADE ON UPDATE CASCADE);"
            "ALTER TABLE mesh_2d_triangle_coupling ADD COLUMN coupling_cd_set INTEGER;"
            "ALTER TABLE mesh_2d_triangle_coupling ADD COLUMN coupling_area_set INTEGER;"
            "INSERT INTO mesh_2d_triangle_coupling SELECT fid, simulation_id, tri_idx, node_id,"
            " coupling_cd, coupling_area, coupling_cd_set, 0 FROM coupling_new;"
            "DROP TABLE coupling_new;"
            "ALTER TABLE mesh_2d_boundary_conditions RENAME TO bc_new;"
            "CREATE TABLE mesh_2d_boundary_conditions ("
            " fid INTEGER PRIMARY KEY AUTOINCREMENT, simulation_id TEXT NOT NULL,"
            " tri_idx INTEGER NOT NULL, edge INTEGER NOT NULL CHECK (edge BETWEEN 0 AND 2),"
            " bc_type TEXT NOT NULL, param1 REAL, ref_name TEXT, bc_group TEXT,"
            " UNIQUE(simulation_id, tri_idx, edge),"
            " FOREIGN KEY (simulation_id, tri_idx)"
            "  REFERENCES mesh_2d_triangles(simulation_id, tri_idx)"
            "  ON DELETE CASCADE ON UPDATE CASCADE);"
            "INSERT INTO mesh_2d_boundary_conditions SELECT * FROM bc_new;"
            "DROP TABLE bc_new;"
            "CREATE INDEX idx_raingage_data ON raingage_data(simulation_id, gage_id, record_time);"
            "CREATE INDEX idx_inflows_node ON inflows(simulation_id, node_id);",
            nullptr, nullptr, &error);
        const std::string message = error ? error : "";
        sqlite3_free(error);
        sqlite3_close(db);
        ASSERT_EQ(rc, SQLITE_OK) << message;
    }
    const auto before = modelRows(container, tables);
    ASSERT_EQ(before.at("mesh_2d_triangle_coupling").size(), 1u);
    ASSERT_EQ(before.at("mesh_2d_boundary_conditions").size(), 2u);
    ASSERT_NE(scalar("SELECT sql FROM sqlite_master WHERE name='mesh_2d_boundary_conditions'")
                  .find("mesh_2d_triangles"),
              std::string::npos);

    SWMM_Gpkg opened = swmm_gpkg_open(container.string().c_str());
    ASSERT_NE(opened, nullptr);
    swmm_gpkg_close(opened);

    EXPECT_EQ(compareRows(before, modelRows(container, tables)), "");
    for (const auto& table : tables) {
        const std::string sql =
            scalar(("SELECT sql FROM sqlite_master WHERE name='" + table + "'").c_str());
        EXPECT_EQ(sql.find("mesh_2d_triangles"), std::string::npos) << sql;
    }
    EXPECT_NE(scalar("SELECT sql FROM sqlite_master WHERE name='mesh_2d_boundary_conditions'")
                  .find("BETWEEN 0 AND 3"),
              std::string::npos);
    EXPECT_EQ(scalar("SELECT count(*) FROM sqlite_master WHERE name='idx_raingage_data'"), "0");
    EXPECT_EQ(scalar("SELECT count(*) FROM sqlite_master WHERE name='idx_inflows_node'"), "0");
    EXPECT_EQ(scalar("SELECT count(*) FROM sqlite_master WHERE name='idx_mesh2d_tc_node'"), "1");
    EXPECT_EQ(scalar("SELECT count(*) FROM sqlite_master WHERE type='table' AND name LIKE "
                     "'%\\_v1' ESCAPE '\\'"),
              "0");

    // The model still opens from the rebuilt file, and saves into it again.
    Engine reopened;
    ASSERT_EQ(openModel(reopened, container, kGeoPackage), "");
    EXPECT_EQ(
        swmm_model_write_with_plugin(reopened.handle, container.string().c_str(), kGeoPackage), 0)
        << engineErrors(reopened.handle);
}

/**
 * @brief Run a model to its end and record every node depth and link flow after each step.
 * @param[in] path Model file.
 * @param[in] plugin Input plugin id, or null for the built-in .inp reader.
 * @param[in] out Folder for the run's report and results files.
 * @param[out] states Depths then flows, step after step.
 * @return Empty on success, otherwise the failure description.
 */
std::string runStates(const fs::path& path, const char* plugin, const fs::path& out,
                      std::vector<double>& states) {
    Engine engine;
    const std::string stem = (out / path.filename()).string();
    if (swmm_engine_open(engine.handle, path.string().c_str(), (stem + ".rpt").c_str(),
                         (stem + ".out").c_str(), plugin) != 0 ||
        swmm_engine_initialize(engine.handle) != 0 || swmm_engine_start(engine.handle, 0) != 0)
        return path.string() + " does not start: " + engineErrors(engine.handle);
    const int nodes = swmm_node_count(engine.handle), links = swmm_link_count(engine.handle);
    double elapsed = 0.0;
    while (swmm_engine_step(engine.handle, &elapsed) == 0 && elapsed > 0.0) {
        double value = 0.0;
        for (int i = 0; i < nodes; ++i)
            states.push_back(swmm_node_get_depth(engine.handle, i, &value) == 0 ? value : NAN);
        for (int i = 0; i < links; ++i)
            states.push_back(swmm_link_get_flow(engine.handle, i, &value) == 0 ? value : NAN);
    }
    swmm_engine_end(engine.handle);
    return {};
}

// A model opened from a container runs exactly as the .inp it was saved from. An SI model's
// cross-section sizes convert to feet as the .inp reader converts them, bit for bit: 0.9 m
// divided by 0.3048 and 0.9 m times 1/0.3048 differ in the last bit, which a long run grows.
// A POLYGON section's compiled geometry comes from its curve's vertices, bulges, scale and
// open flag: a container that dropped any of them would route a different section.
class ContainerRuns : public ::testing::TestWithParam<const char*> {};

TEST_P(ContainerRuns, ExactlyAsItsInp) {
    const fs::path model = fs::path("container_roundtrip") / GetParam();
    const fs::path out =
        fs::path("container_roundtrip_out") / ("runs_as_its_inp_" + model.stem().string());
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    Engine source;
    ASSERT_EQ(openModel(source, model, nullptr), "");
    std::vector<double> expected;
    ASSERT_EQ(runStates(model, nullptr, out, expected), "");
    ASSERT_FALSE(expected.empty());
    for (const auto& [extension, plugin] :
         {std::pair<std::string, const char*>{".gpkg", kGeoPackage}, {".h5", kHdf5}}) {
        const fs::path container = out / ("model" + extension);
        ASSERT_EQ(swmm_model_write_with_plugin(source.handle, container.string().c_str(), plugin),
                  0)
            << extension << ": " << engineErrors(source.handle);
        std::vector<double> actual;
        ASSERT_EQ(runStates(container, plugin, out, actual), "") << extension;
        ASSERT_EQ(actual.size(), expected.size()) << extension;
        const auto first = std::mismatch(expected.begin(), expected.end(), actual.begin());
        if (first.first != expected.end()) {
            char values[96];
            std::snprintf(values, sizeof values, "%.17g vs %.17g", *first.first, *first.second);
            ADD_FAILURE() << extension << ": state " << (first.first - expected.begin()) << " of "
                          << expected.size() << " differs first: " << values;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Models, ContainerRuns,
                         ::testing::Values("si_xsections.inp", "polygon_sections.inp",
                                           "dummy_conduit.inp"),
                         [](const ::testing::TestParamInfo<const char*>& info) {
                             return fs::path(info.param).stem().string();
                         });

/**
 * @brief A file's bytes.
 * @param[in] path File to read.
 * @return Its content; empty when it cannot be read.
 */
std::string readBytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

/**
 * @brief The engine warnings added since a count was taken, one per line.
 * @param[in] engine Live engine handle.
 * @param[in] from Warning count before the call that added them.
 * @return Owned text, empty when there are none.
 */
std::string warningsSince(SWMM_Engine engine, int from) {
    std::string text;
    for (int i = from; i < swmm_get_warning_count(engine); ++i)
        if (const char* w = swmm_get_warning_at(engine, i))
            text += std::string(w) + "\n";
    return text;
}

/// A staging mapper that records each output and stages it as a numbered file in one folder.
struct Staging {
    fs::path folder;
    bool refuseInputs = false;
    std::vector<std::pair<std::string, int>> finals; ///< (final path, kind) offered, in order
    std::vector<std::string> staged;                 ///< staging file per offer, "" if refused
    static const char* map(void* data, const char* finalPath, int kind) {
        auto& s = *static_cast<Staging*>(data);
        s.finals.emplace_back(finalPath, kind);
        s.staged.emplace_back();
        if (kind == 3 && s.refuseInputs)
            return nullptr;
        s.staged.back() = (s.folder / ("staged_" + std::to_string(s.staged.size()))).string();
        return s.staged.back().c_str();
    }
    /// The staging file of the first output of a kind, or "".
    std::string of(int kind) const {
        for (std::size_t i = 0; i < finals.size(); ++i)
            if (finals[i].second == kind)
                return staged[i];
        return {};
    }
};

// An .inp written from a container carries the container's input files: one copy beside the .inp
// under the file's own name, which both gages name. An identical file already there is reused. A
// different one keeps its content, and the copy takes the .inp's stem as a prefix, with a warning.
// A staged write offers each copy to its mapper as kind 3; a mapper that refuses it keeps the
// container's copy, without a warning.
TEST(ContainerSave, AnInpWrittenFromAContainerCarriesItsInputs) {
    const fs::path out = fs::path("container_roundtrip_out") / "inp_from_container";
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    Engine source;
    ASSERT_EQ(openModel(source, "container_roundtrip/two_station_rain.inp", nullptr), "");
    const std::string rain = readBytes("container_roundtrip/two_station_rain.dat");
    ASSERT_FALSE(rain.empty());
    const auto gageFiles = [](const fs::path& inp) { return rawField(inp, "RAINGAGES", 5); };
    const auto both = [](const std::string& name) {
        return std::vector<std::string>{"\"" + name + "\"", "\"" + name + "\""};
    };
    for (const auto& [extension, plugin] :
         {std::pair<std::string, const char*>{".gpkg", kGeoPackage}, {".h5", kHdf5}}) {
        SCOPED_TRACE(extension);
        const fs::path container = out / ("model" + extension);
        ASSERT_EQ(swmm_model_write_with_plugin(source.handle, container.string().c_str(), plugin),
                  0)
            << engineErrors(source.handle);
        Engine reopened;
        ASSERT_EQ(openModel(reopened, container, plugin), "");

        const fs::path plain = out / ("plain" + extension);
        fs::create_directories(plain, ec);
        ASSERT_EQ(swmm_model_write(reopened.handle, (plain / "copy.inp").string().c_str()), 0)
            << engineErrors(reopened.handle);
        EXPECT_EQ(readBytes(plain / "two_station_rain.dat"), rain);
        EXPECT_EQ(gageFiles(plain / "copy.inp"), both("two_station_rain.dat"));
        // Written again: the identical copy is reused.
        int warnings = swmm_get_warning_count(reopened.handle);
        ASSERT_EQ(swmm_model_write(reopened.handle, (plain / "copy.inp").string().c_str()), 0);
        EXPECT_FALSE(fs::exists(plain / "copy_two_station_rain.dat"));
        EXPECT_EQ(warningsSince(reopened.handle, warnings).find("copied as"), std::string::npos);

        const fs::path clash = out / ("clash" + extension);
        fs::create_directories(clash, ec);
        // Binary, so Windows writes the bytes readBytes compares against (no CRLF).
        std::ofstream(clash / "two_station_rain.dat", std::ios::binary) << "another file\n";
        warnings = swmm_get_warning_count(reopened.handle);
        ASSERT_EQ(swmm_model_write(reopened.handle, (clash / "copy.inp").string().c_str()), 0);
        EXPECT_EQ(readBytes(clash / "two_station_rain.dat"), "another file\n");
        EXPECT_EQ(readBytes(clash / "copy_two_station_rain.dat"), rain);
        EXPECT_EQ(gageFiles(clash / "copy.inp"), both("copy_two_station_rain.dat"));
        EXPECT_NE(
            warningsSince(reopened.handle, warnings).find("copied as copy_two_station_rain.dat"),
            std::string::npos)
            << warningsSince(reopened.handle, warnings);

        const fs::path staged = out / ("staged" + extension);
        fs::create_directories(staged, ec);
        Staging accept;
        accept.folder = staged;
        ASSERT_EQ(swmm_model_write_staged(reopened.handle, (staged / "copy.inp").string().c_str(),
                                          &Staging::map, &accept),
                  0)
            << engineErrors(reopened.handle);
        ASSERT_FALSE(accept.of(3).empty());
        EXPECT_EQ(readBytes(accept.of(3)), rain);
        EXPECT_FALSE(fs::exists(staged / "two_station_rain.dat"));
        EXPECT_EQ(gageFiles(accept.of(0)), both("two_station_rain.dat"));

        const fs::path refused = out / ("refused" + extension);
        fs::create_directories(refused, ec);
        Staging refuse;
        refuse.folder = refused;
        refuse.refuseInputs = true;
        warnings = swmm_get_warning_count(reopened.handle);
        ASSERT_EQ(swmm_model_write_staged(reopened.handle, (refused / "copy.inp").string().c_str(),
                                          &Staging::map, &refuse),
                  0)
            << engineErrors(reopened.handle);
        EXPECT_FALSE(fs::exists(refused / "two_station_rain.dat"));
        const auto named = gageFiles(refuse.of(0));
        ASSERT_EQ(named.size(), 2u);
        EXPECT_NE(named[0].find(".resources/inputs/two_station_rain.dat"), std::string::npos)
            << named[0];
        EXPECT_EQ(warningsSince(reopened.handle, warnings), "");
    }
}

} // namespace
