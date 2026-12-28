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
 * @file      ScenarioTestSupport.hpp
 * @brief     Shared helpers for the scenario provenance tests.
 *
 * @details Saves a model as a GeoPackage through the public C API, opens the file with SQLite
 *          for scripted edits and inspection, and dumps tables as text. The engine library
 *          carries its own copy of SQLite, so a test opens a file with these helpers only
 *          while no engine or SWMM_Gpkg handle has it open.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_TEST_SCENARIO_SUPPORT_HPP
#define OPENSWMM_TEST_SCENARIO_SUPPORT_HPP

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::scn_test {

namespace fs = std::filesystem;

/// Run one statement; throws std::runtime_error with SQLite's message on failure.
inline void exec(sqlite3* db, const std::string& sql) {
    char* message = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message) != SQLITE_OK) {
        const std::string why = message ? message : "error";
        sqlite3_free(message);
        throw std::runtime_error(why + " in: " + sql);
    }
}

constexpr const char* kGeoPackagePlugin = "org.hydrocouple.openswmm.plugins.geopackage";

/// The scenario C API tests run on a GeoPackage project and, compiled a second time, on an .h5 one.
#ifdef OPENSWMM_TEST_H5_PROJECT
constexpr const char* kProjectFile = "project.h5";
#else
constexpr const char* kProjectFile = "project.gpkg";
#endif

/// The database behind an open project: an .h5 project has a working file beside it.
inline fs::path databaseOf(const fs::path& project) {
    return project.extension() == ".h5" ? fs::path(project) += "-history" : project;
}

/// Open a model (.inp, or .gpkg when @p from_gpkg) and save it as a GeoPackage project.
/// A name ending in .h5 is saved as an HDF5 model.
/// @return Empty on success, else the engine's error text.
inline std::string saveAsGeoPackage(const fs::path& model, const fs::path& gpkg, bool from_gpkg) {
    SWMM_Engine e = swmm_engine_create();
    swmm_engine_set_lenient_open(e, 1);
    std::string error;
    auto why = [&](const char* step) {
        const char* msg = swmm_get_last_error_msg(e);
        error = std::string(step) + ": " + (msg ? msg : "");
    };
    if (swmm_engine_open(e, model.string().c_str(), nullptr, nullptr,
                         from_gpkg ? kGeoPackagePlugin : nullptr) != SWMM_OK)
        why("open");
    else if (swmm_model_write_with_plugin(e, gpkg.string().c_str(),
                                          gpkg.extension() == ".h5"
                                              ? "org.hydrocouple.openswmm.plugins.hdf5"
                                              : kGeoPackagePlugin) != SWMM_OK)
        why("save");
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return error;
}

/// An owned read-write connection with the engine's busy timeout and foreign keys on.
class Db {
public:
    explicit Db(const fs::path& path) {
        if (sqlite3_open_v2(path.string().c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) !=
            SQLITE_OK) {
            const std::string msg = db_ ? sqlite3_errmsg(db_) : "cannot open";
            sqlite3_close(db_);
            throw std::runtime_error(path.string() + ": " + msg);
        }
        sqlite3_busy_timeout(db_, 5000);
        exec(db_, "PRAGMA foreign_keys=ON");
    }
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;
    ~Db() { sqlite3_close(db_); }
    sqlite3* get() const { return db_; }

    /// First column of the first row as text; empty when there is no row.
    std::string scalar(const std::string& sql) const {
        sqlite3_stmt* s = nullptr;
        std::string out;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) {
            const std::string msg = sqlite3_errmsg(db_);
            sqlite3_finalize(s);
            throw std::runtime_error(msg + " in: " + sql);
        }
        if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0))
            out = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        sqlite3_finalize(s);
        return out;
    }

private:
    sqlite3* db_ = nullptr;
};

/// One row of a statement as text: NULL, numbers with 17 significant digits, BLOBs as hex.
inline std::string rowText(sqlite3_stmt* row) {
    std::string text;
    for (int c = 0; c < sqlite3_column_count(row); ++c) {
        text += c ? " | " : "";
        switch (sqlite3_column_type(row, c)) {
        case SQLITE_NULL:
            text += "NULL";
            break;
        case SQLITE_FLOAT: {
            char number[40];
            std::snprintf(number, sizeof(number), "%.17g", sqlite3_column_double(row, c));
            text += number;
            break;
        }
        case SQLITE_BLOB: {
            const auto* bytes = static_cast<const unsigned char*>(sqlite3_column_blob(row, c));
            text += "x";
            for (int k = 0; k < sqlite3_column_bytes(row, c); ++k) {
                char hex[3];
                std::snprintf(hex, sizeof(hex), "%02x", bytes[k]);
                text += hex;
            }
            break;
        }
        default:
            text += reinterpret_cast<const char*>(sqlite3_column_text(row, c));
        }
    }
    return text;
}

/// Every row a query returns, as text. Throws std::runtime_error when the query does not run.
inline std::vector<std::string> rows(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) {
        const std::string msg = sqlite3_errmsg(db);
        sqlite3_finalize(s);
        throw std::runtime_error(msg + " in: " + sql);
    }
    std::vector<std::string> out;
    while (sqlite3_step(s) == SQLITE_ROW)
        out.push_back(rowText(s));
    sqlite3_finalize(s);
    return out;
}

/// " ORDER BY rowid" for a table that has rowids; nothing for a WITHOUT ROWID table, whose rows
/// come by its key.
inline std::string inStoredOrder(sqlite3* db, const std::string& table) {
    sqlite3_stmt* probe = nullptr;
    const bool rowid = sqlite3_prepare_v2(db, ("SELECT rowid FROM \"" + table + "\"").c_str(), -1,
                                          &probe, nullptr) == SQLITE_OK;
    sqlite3_finalize(probe);
    return rowid ? " ORDER BY rowid" : "";
}

/// Every row of a table in stored order (rowid, or the key of a WITHOUT ROWID table), as text.
/// @param columns Column list to select; "*" by default.
inline std::vector<std::string> tableRows(sqlite3* db, const std::string& table,
                                          const std::string& columns = "*") {
    return rows(db, "SELECT " + columns + " FROM \"" + table + "\"" + inStoredOrder(db, table));
}

/// A table's column names, in declared order.
inline std::vector<std::string> columnsOf(sqlite3* db, const std::string& table) {
    std::vector<std::string> names;
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, ("PRAGMA table_info(\"" + table + "\")").c_str(), -1, &s, nullptr);
    while (s && sqlite3_step(s) == SQLITE_ROW)
        names.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(s, 1)));
    sqlite3_finalize(s);
    return names;
}

/// Every ordinary table of the file (no sqlite_ or rtree_ shadow tables), by name.
inline std::vector<std::string> tablesOf(sqlite3* db) {
    std::vector<std::string> names;
    for (const auto& name :
         rows(db, "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE "
                  "'sqlite_%' AND name NOT LIKE 'rtree_%' ORDER BY name"))
        names.push_back(name);
    return names;
}

/// The schema and every row of every table as one text, to show that a call wrote nothing.
/// sqlite_sequence is left out: opening a project runs INSERT OR IGNORE into an AUTOINCREMENT
/// table, which moves its sequence though no row changes.
inline std::string contentOf(const fs::path& gpkg) {
    Db db(gpkg);
    std::string out;
    for (const auto& line : rows(db.get(), "SELECT type || ' ' || name || ' ' || coalesce(sql, "
                                           "'') FROM sqlite_master ORDER BY type, name"))
        out += line + "\n";
    for (const auto& table : tablesOf(db.get()))
        for (const auto& row : tableRows(db.get(), table))
            out += table + ": " + row + "\n";
    return out;
}

/// Wall-clock seconds taken by @p work.
template <class F> double seconds(F&& work) {
    const auto start = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

/// A file's bytes.
inline std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

/// One replacement in a model's text: a regular expression and what replaces each match.
struct Edit {
    std::string pattern, replacement;
};

/// A model's text with the edits applied in order; each edit must match. Line ends become "\n",
/// which the patterns expect: Git may check a model out with "\r\n" on Windows.
inline std::string editedModel(const fs::path& model, const std::vector<Edit>& edits) {
    std::string text = readFile(model);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    for (const auto& edit : edits) {
        const std::regex pattern(edit.pattern, std::regex::ECMAScript | std::regex::multiline);
        if (!std::regex_search(text, pattern))
            throw std::runtime_error("the edit matches nothing: " + edit.pattern);
        text = std::regex_replace(text, pattern, edit.replacement);
    }
    return text;
}

/// Save a model, edited, over a project's working copy, as SWMMVis saves an edit.
inline void reimportEdited(const fs::path& gpkg, const fs::path& model,
                           const std::vector<Edit>& edits) {
    const fs::path inp = gpkg.parent_path() / "edited.inp";
    std::ofstream(inp, std::ios::binary) << editedModel(model, edits);
    const std::string error = saveAsGeoPackage(inp, gpkg, false);
    if (!error.empty())
        throw std::runtime_error(error);
}

/// Shift a node's point geometry in the working copy, as a GIS edit would.
inline void moveNode(sqlite3* db, const std::string& node, double dx, double dy) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, "SELECT geom FROM nodes WHERE simulation_id='default' AND node_id=?1",
                       -1, &s, nullptr);
    sqlite3_bind_text(s, 1, node.c_str(), -1, SQLITE_TRANSIENT);
    std::string blob;
    if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_blob(s, 0))
        blob.assign(static_cast<const char*>(sqlite3_column_blob(s, 0)),
                    static_cast<std::size_t>(sqlite3_column_bytes(s, 0)));
    sqlite3_finalize(s);
    // GeoPackage header (8 bytes + envelope), then WKB: byte order, type, x, y.
    static const std::size_t envelope[8] = {0, 32, 48, 48, 64, 0, 0, 0};
    if (blob.size() < 8)
        throw std::runtime_error("node " + node + " has no point geometry");
    const std::size_t xy = 8 + envelope[(static_cast<unsigned char>(blob[3]) >> 1) & 7] + 5;
    if (blob.size() < xy + 16 || blob[xy - 5] != 1)
        throw std::runtime_error("node " + node + ": unexpected geometry layout");
    double x, y;
    std::memcpy(&x, blob.data() + xy, 8);
    std::memcpy(&y, blob.data() + xy + 8, 8);
    x += dx;
    y += dy;
    std::memcpy(blob.data() + xy, &x, 8);
    std::memcpy(blob.data() + xy + 8, &y, 8);
    sqlite3_prepare_v2(db, "UPDATE nodes SET geom=?1 WHERE simulation_id='default' AND node_id=?2",
                       -1, &s, nullptr);
    sqlite3_bind_blob(s, 1, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 2, node.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(s);
    sqlite3_finalize(s);
}

/// Add a conduit to the working copy as a copy of @p like, between the same nodes.
inline void addConduitLike(sqlite3* db, const std::string& like, const std::string& id) {
    const std::string q = "'" + like + "'", n = "'" + id + "'";
    exec(db, "INSERT INTO links (simulation_id, link_id, link_type, geom, from_node, to_node, "
             "offset1, offset2, q0, q_limit, direction, xsect_shape, xsect_geom1, xsect_geom2, "
             "xsect_geom3, xsect_geom4, xsect_curve, has_flap_gate, tag) SELECT simulation_id, " +
                 n +
                 ", link_type, geom, from_node, to_node, offset1, offset2, q0, q_limit, direction, "
                 "xsect_shape, xsect_geom1, xsect_geom2, xsect_geom3, xsect_geom4, xsect_curve, "
                 "has_flap_gate, tag FROM links WHERE simulation_id='default' AND link_id=" +
                 q);
    exec(db, "INSERT INTO conduits (simulation_id, link_id, roughness, length, xsect_barrels, "
             "xsect_culvert, loss_inlet, loss_outlet, loss_avg, seep_rate) SELECT simulation_id, " +
                 n +
                 ", roughness, length, xsect_barrels, xsect_culvert, loss_inlet, loss_outlet, "
                 "loss_avg, seep_rate FROM conduits WHERE simulation_id='default' AND link_id=" +
                 q);
    exec(db, "INSERT INTO node_links (simulation_id, link_id, from_node, to_node, link_type, "
             "direction) SELECT simulation_id, " +
                 n +
                 ", from_node, to_node, link_type, direction FROM node_links WHERE "
                 "simulation_id='default' AND link_id=" +
                 q);
}

/// Remove a link from the working copy (its subtype row goes with it).
inline void removeLink(sqlite3* db, const std::string& id) {
    exec(db, "DELETE FROM links WHERE simulation_id='default' AND link_id='" + id + "'");
    exec(db, "DELETE FROM node_links WHERE simulation_id='default' AND link_id='" + id + "'");
    exec(db, "DELETE FROM model_properties WHERE simulation_id='default' AND scope IN "
             "('link','weir') AND object_id='" +
                 id + "'");
}

/// The models the scenario tests cover: every .inp under provenance/, container_roundtrip/,
/// inp_roundtrip/ and the repository's examples, plus the files listed, one a line, in the file
/// the environment variable OPENSWMM_SCENARIO_MODELS names.
inline std::vector<fs::path> corpusModels() {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const fs::path& dir : {fs::path("provenance"), fs::path("container_roundtrip"),
                                fs::path("inp_roundtrip"), fs::path("../../../../examples")}) {
        for (auto it = fs::recursive_directory_iterator(dir, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string text = it->path().generic_string();
            if (it->path().filename().string().front() == '_' ||
                text.find(".resources/") != std::string::npos ||
                text.find(".scratch/") != std::string::npos)
                continue;
            if (it->is_regular_file(ec) && it->path().extension() == ".inp")
                out.push_back(it->path());
        }
    }
    std::sort(out.begin(), out.end());
    if (const char* list = std::getenv("OPENSWMM_SCENARIO_MODELS")) {
        std::ifstream in(list);
        for (std::string line; std::getline(in, line);)
            if (!line.empty())
                out.emplace_back(line);
    }
    return out;
}

/// A test-case and folder name for a model path.
inline std::string caseName(const fs::path& model) {
    std::string name = model.generic_string();
    while (name.rfind("../", 0) == 0)
        name.erase(0, 3);
    for (char& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    return name.size() > 120 ? name.substr(name.size() - 120) : name;
}

/// A JSON value as the PROV tests read it: an object with its members in order, a string, or
/// any other value kept as its text. Arrays are not read: PROV-JSON documents here have none.
struct JsonValue {
    // Defaulted after the class: an implicit default constructor here has libstdc++ complete
    // std::pair<std::string, JsonValue> while JsonValue is still incomplete, which clang rejects.
    JsonValue();

    enum class Kind { Object, String, Other } kind = Kind::Other;
    std::string text;
    std::vector<std::pair<std::string, JsonValue>> members;

    const JsonValue* get(const std::string& key) const {
        for (const auto& [k, v] : members)
            if (k == key)
                return &v;
        return nullptr;
    }
    std::vector<std::string> keys() const {
        std::vector<std::string> out;
        for (const auto& member : members)
            out.push_back(member.first);
        return out;
    }
};

inline JsonValue::JsonValue() = default;

/// A strict reader for JsonValue; throws std::runtime_error naming the offset of an error.
class JsonReader {
public:
    explicit JsonReader(const std::string& text) : t_(text) {}

    JsonValue document() {
        JsonValue v = value();
        space();
        if (i_ != t_.size())
            fail("text after the document");
        return v;
    }

private:
    [[noreturn]] void fail(const std::string& what) const {
        throw std::runtime_error("JSON at offset " + std::to_string(i_) + ": " + what);
    }
    void space() {
        while (i_ < t_.size() && std::isspace(static_cast<unsigned char>(t_[i_])))
            ++i_;
    }
    char peek() {
        space();
        if (i_ >= t_.size())
            fail("end of text");
        return t_[i_];
    }
    JsonValue value() {
        const char c = peek();
        JsonValue v;
        if (c == '{')
            return object();
        if (c == '"') {
            v.kind = JsonValue::Kind::String;
            v.text = string();
            return v;
        }
        if (c == '[')
            fail("arrays are not read");
        const std::size_t start = i_;
        while (i_ < t_.size() && (std::isalnum(static_cast<unsigned char>(t_[i_])) ||
                                  t_[i_] == '-' || t_[i_] == '+' || t_[i_] == '.'))
            ++i_;
        if (start == i_)
            fail("unexpected character");
        v.text = t_.substr(start, i_ - start);
        return v;
    }
    JsonValue object() {
        JsonValue v;
        v.kind = JsonValue::Kind::Object;
        ++i_;
        if (peek() == '}') {
            ++i_;
            return v;
        }
        for (;;) {
            if (peek() != '"')
                fail("expected a key");
            std::string key = string();
            if (peek() != ':')
                fail("expected ':'");
            ++i_;
            JsonValue member = value();
            v.members.emplace_back(std::move(key), std::move(member));
            const char next = peek();
            ++i_;
            if (next == '}')
                return v;
            if (next != ',')
                fail("expected ',' or '}'");
        }
    }
    std::string string() {
        ++i_;
        std::string out;
        while (i_ < t_.size() && t_[i_] != '"') {
            const char c = t_[i_++];
            if (static_cast<unsigned char>(c) < 0x20)
                fail("control character in a string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i_ >= t_.size())
                fail("end of text");
            const char e = t_[i_++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                out += e;
                break;
            case 'n':
                out += '\n';
                break;
            case 't':
                out += '\t';
                break;
            case 'r':
                out += '\r';
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'u': {
                if (i_ + 4 > t_.size())
                    fail("short \\u escape");
                const unsigned code =
                    static_cast<unsigned>(std::stoul(t_.substr(i_, 4), nullptr, 16));
                i_ += 4;
                if (code >= 0xD800 && code <= 0xDFFF)
                    fail("surrogate escapes are not read");
                if (code < 0x80)
                    out += static_cast<char>(code);
                else if (code < 0x800) {
                    out += static_cast<char>(0xC0 | (code >> 6));
                    out += static_cast<char>(0x80 | (code & 0x3F));
                } else {
                    out += static_cast<char>(0xE0 | (code >> 12));
                    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                    out += static_cast<char>(0x80 | (code & 0x3F));
                }
                break;
            }
            default:
                fail(std::string("bad escape \\") + e);
            }
        }
        if (i_ >= t_.size())
            fail("unterminated string");
        ++i_;
        return out;
    }

    const std::string& t_;
    std::size_t i_ = 0;
};

inline JsonValue parseJson(const std::string& text) {
    return JsonReader(text).document();
}

/**
 * @brief Where a PROV-JSON document differs in shape from one hydrocouple.platform's
 *        `Provenance.to_prov()` wrote (provenance/platform_to_prov_*.json).
 *
 * @details Keys are compared, not values: the top-level keys in order (with @p whole), the
 *          prefixes, and the keys of every record of each relation both documents have.
 *          Descriptions of entities and agents may leave out keys the reference has (a run
 *          keeps no .inp file name) but add none, except `prov:type` of a software agent.
 *          Without @p whole, entities are not compared.
 * @return One line per difference; empty when the shapes agree.
 */
inline std::vector<std::string> provShapeDifferences(const JsonValue& doc, const JsonValue& ref,
                                                     bool whole) {
    auto joined = [](const std::vector<std::string>& keys) {
        std::string out = "[";
        for (const auto& k : keys)
            out += (out.size() > 1 ? ", " : "") + k;
        return out + "]";
    };
    std::vector<std::string> out;
    if (whole && doc.keys() != ref.keys())
        out.push_back("top-level keys " + joined(doc.keys()) + ", reference " + joined(ref.keys()));
    for (const auto& [name, ref_relation] : ref.members) {
        const JsonValue* relation = doc.get(name);
        if (!relation || (!whole && name == "entity"))
            continue;
        if (name == "prefix") {
            if (relation->keys() != ref_relation.keys())
                out.push_back("prefixes " + joined(relation->keys()));
            continue;
        }
        std::set<std::string> allowed;
        for (const auto& record : ref_relation.members)
            for (const auto& key : record.second.keys())
                allowed.insert(key);
        const std::vector<std::string> expected = ref_relation.members.empty()
                                                      ? std::vector<std::string>{}
                                                      : ref_relation.members.front().second.keys();
        for (const auto& [id, record] : relation->members) {
            if (name == "entity" || name == "agent") {
                for (const auto& key : record.keys())
                    if (!allowed.count(key) && !(name == "agent" && key == "prov:type"))
                        out.push_back(name + " " + id + " has " + key);
            } else if (record.keys() != expected)
                out.push_back(name + " " + id + " " + joined(record.keys()) + ", reference " +
                              joined(expected));
        }
    }
    return out;
}

} // namespace openswmm::scn_test

#endif // OPENSWMM_TEST_SCENARIO_SUPPORT_HPP
