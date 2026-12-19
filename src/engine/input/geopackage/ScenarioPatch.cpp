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
 * @file      ScenarioPatch.cpp
 * @brief     The patch format's writer and reader, and a patch made from two states of a project.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioPatch.hpp"
#include "ProvenanceSchema.hpp"
#include "ScenarioCodec.hpp"
#include "ScenarioCompare.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioRegistry.hpp"
#include "core/SimulationOptions.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::prepare;

namespace {

const char* const kChanges[] = {"add", "remove", "modify", "rename", "move", "replace"};
const char* const kWktTypes[] = {
    "POINT",           "LINESTRING",   "POLYGON",           "MULTIPOINT",
    "MULTILINESTRING", "MULTIPOLYGON", "GEOMETRYCOLLECTION"};

bool isIdentifierChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool isInteger(std::string_view s) {
    std::size_t i = (!s.empty() && (s[0] == '-' || s[0] == '+')) ? 1 : 0;
    if (i == s.size())
        return false;
    for (; i < s.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(s[i])))
            return false;
    return true;
}

bool isReal(std::string_view s) {
    if (s.empty())
        return false;
    const std::string text(s);
    char* end = nullptr;
    std::strtod(text.c_str(), &end);
    return end == text.c_str() + text.size();
}

/// The WKT type keyword a text starts with, followed by Z, M or ZM and then "(" or EMPTY.
bool startsWithWkt(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size() && std::isupper(static_cast<unsigned char>(s[i])))
        ++i;
    const std::string_view word = s.substr(0, i);
    if (std::find(std::begin(kWktTypes), std::end(kWktTypes), word) == std::end(kWktTypes))
        return false;
    auto skipSpace = [&] {
        while (i < s.size() && s[i] == ' ')
            ++i;
    };
    skipSpace();
    for (const char* mod : {"ZM", "Z", "M"})
        if (s.compare(i, std::strlen(mod), mod) == 0 &&
            (i + std::strlen(mod) == s.size() || s[i + std::strlen(mod)] == ' ' ||
             s[i + std::strlen(mod)] == '(')) {
            i += std::strlen(mod);
            break;
        }
    skipSpace();
    return i < s.size() && (s[i] == '(' || s.compare(i, 5, "EMPTY") == 0);
}

/// A name (an ID, a key) as written: bare when it can be, else quoted.
std::string quote(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                char hex[8];
                std::snprintf(hex, sizeof hex, "\\x%02x", static_cast<unsigned char>(c));
                out += hex;
            } else
                out += c;
        }
    }
    return out + "\"";
}

bool needsQuotes(const std::string& text) {
    if (text.empty())
        return true;
    for (const char c : text)
        if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f || std::strchr("\"\\()[]", c))
            return true;
    return false;
}

std::string writeName(const std::string& text) {
    return needsQuotes(text) ? quote(text) : text;
}

std::string writeValue(const PatchValue& v) {
    switch (v.type) {
    case PatchValue::Type::Null:
        return "null";
    case PatchValue::Type::Integer:
    case PatchValue::Type::Real:
    case PatchValue::Type::Geometry:
        return v.text;
    case PatchValue::Type::Blob:
        return "blob:" + sha256Hex(v.text) + ":" + codec::base64Encode(v.text);
    case PatchValue::Type::Text:
        break;
    }
    const std::string& t = v.text;
    if (needsQuotes(t) || t == "null" || t == "->" || isInteger(t) || isReal(t) ||
        t.rfind("blob:", 0) == 0 || startsWithWkt(t))
        return quote(t);
    return t;
}

std::string oneLine(std::string text) {
    std::replace(text.begin(), text.end(), '\n', ' ');
    std::replace(text.begin(), text.end(), '\r', ' ');
    return text;
}

std::string pad(const std::string& text, std::size_t width) {
    return text.size() >= width ? text : text + std::string(width - text.size(), ' ');
}

std::string writeBlock(const PatchBlock& b) {
    std::string out = "@ " + writeName(b.kind) + " " + writeName(b.id) + " " + b.change;
    if (!b.new_id.empty())
        out += " " + writeName(b.new_id);
    out += "\n";
    std::size_t width = 0;
    for (const auto& line : b.lines)
        if (line.kind == PatchLine::Kind::Geometry)
            width = std::max<std::size_t>(width, 4);
        else if (line.kind == PatchLine::Kind::Row || line.kind == PatchLine::Kind::AddedRow ||
                 line.kind == PatchLine::Kind::RemovedRow)
            width = std::max(width, line.table.size());
    width += 2;
    auto fields = [](const PatchLine& line) {
        std::string out;
        for (const auto& [name, value] : line.fields)
            out += (out.empty() ? "" : " ") + name + "=" + writeValue(value);
        return out;
    };
    for (const auto& line : b.lines) {
        switch (line.kind) {
        case PatchLine::Kind::Value: {
            std::string path = line.table;
            if (!line.key.empty()) {
                path += "[";
                for (std::size_t i = 0; i < line.key.size(); ++i)
                    path += (i ? " " : "") + writeName(line.key[i]);
                path += "]";
            }
            path += "." + line.column;
            out += "  " + pad(path, 20) + " " + writeValue(line.old_value) + " -> " +
                   writeValue(line.new_value) + "\n";
            break;
        }
        case PatchLine::Kind::Row:
        case PatchLine::Kind::AddedRow:
        case PatchLine::Kind::RemovedRow: {
            const std::string sign = line.kind == PatchLine::Kind::Row        ? ""
                                     : line.kind == PatchLine::Kind::AddedRow ? "+ "
                                                                              : "- ";
            const std::string rest = fields(line);
            out += "  " + sign + (rest.empty() ? line.table : pad(line.table, width) + rest) + "\n";
            break;
        }
        case PatchLine::Kind::Geometry:
            out += "  " + pad("geom", width) + writeValue(line.new_value) + "\n";
            break;
        case PatchLine::Kind::Columns: {
            out += "  " + line.table + " (";
            for (std::size_t i = 0; i < line.columns.size(); ++i)
                out += (i ? " " : "") + line.columns[i];
            out += ")\n";
            break;
        }
        case PatchLine::Kind::OldList:
        case PatchLine::Kind::NewList: {
            out += line.kind == PatchLine::Kind::OldList ? "  -" : "  +";
            for (const auto& tuple : line.tuples) {
                out += " (";
                for (std::size_t i = 0; i < tuple.size(); ++i)
                    out += (i ? " " : "") + writeValue(tuple[i]);
                out += ")";
            }
            out += "\n";
            break;
        }
        }
    }
    for (const auto& comment : b.comments)
        out += "# " + oneLine(comment) + "\n";
    return out;
}

std::string body(const Patch& patch) {
    std::string out;
    for (std::size_t i = 0; i < patch.blocks.size(); ++i)
        out += (i ? "\n" : "") + writeBlock(patch.blocks[i]);
    return out;
}

/// The body: everything after the first blank line.
std::string_view bodyOf(std::string_view text) {
    const auto end = text.find("\n\n");
    return end == std::string_view::npos ? std::string_view() : text.substr(end + 2);
}

/// Reads one line of a block.
class LineReader {
public:
    LineReader(std::string_view line, int number) : s_(line), number_(number) {}

    [[noreturn]] void fail(const std::string& what) const { throw PatchError(number_, what); }

    void space() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t'))
            ++i_;
    }
    bool end() {
        space();
        return i_ >= s_.size();
    }
    char peek() {
        space();
        return i_ < s_.size() ? s_[i_] : '\0';
    }
    void expect(char c) {
        if (peek() != c)
            fail(std::string("expected '") + c + "'");
        ++i_;
    }
    bool take(std::string_view word) {
        space();
        if (s_.compare(i_, word.size(), word) != 0)
            return false;
        const std::size_t after = i_ + word.size();
        if (after < s_.size() && s_[after] != ' ' && s_[after] != '\t')
            return false;
        i_ = after;
        return true;
    }

    std::string identifier() {
        space();
        const std::size_t start = i_;
        while (i_ < s_.size() && isIdentifierChar(s_[i_]))
            ++i_;
        if (i_ == start)
            fail("expected a table or column name");
        return std::string(s_.substr(start, i_ - start));
    }

    std::string quoted() {
        ++i_; // the opening quote
        std::string out;
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_++];
            if (c == '\\') {
                if (i_ >= s_.size())
                    fail("unfinished escape");
                const char e = s_[i_++];
                switch (e) {
                case 'n':
                    c = '\n';
                    break;
                case 'r':
                    c = '\r';
                    break;
                case 't':
                    c = '\t';
                    break;
                case '"':
                case '\\':
                    c = e;
                    break;
                case 'x': {
                    if (i_ + 2 > s_.size() || !std::isxdigit(static_cast<unsigned char>(s_[i_])) ||
                        !std::isxdigit(static_cast<unsigned char>(s_[i_ + 1])))
                        fail("bad \\x escape");
                    c = static_cast<char>(
                        std::strtol(std::string(s_.substr(i_, 2)).c_str(), nullptr, 16));
                    i_ += 2;
                    break;
                }
                default:
                    fail(std::string("unknown escape \\") + e);
                }
            }
            out += c;
        }
        if (i_ >= s_.size())
            fail("unterminated quoted text");
        ++i_;
        return out;
    }

    /// A name: quoted, or bare up to white space or a character in @p stops.
    std::string name(const char* stops = "") {
        space();
        if (i_ < s_.size() && s_[i_] == '"')
            return quoted();
        const std::size_t start = i_;
        while (i_ < s_.size() && s_[i_] != ' ' && s_[i_] != '\t' && !std::strchr(stops, s_[i_]))
            ++i_;
        if (i_ == start)
            fail("expected a name");
        return std::string(s_.substr(start, i_ - start));
    }

    PatchValue value() {
        space();
        if (i_ >= s_.size())
            fail("expected a value");
        PatchValue v;
        if (s_[i_] == '"') {
            v.type = PatchValue::Type::Text;
            v.text = quoted();
            return v;
        }
        if (startsWithWkt(s_.substr(i_))) {
            const std::size_t start = i_;
            int depth = 0;
            while (i_ < s_.size()) {
                const char c = s_[i_];
                if (c == '(')
                    ++depth;
                else if (c == ')' && --depth == 0) {
                    ++i_;
                    break;
                } else if (depth == 0 && s_.compare(i_, 5, "EMPTY") == 0) {
                    i_ += 5;
                    break;
                }
                ++i_;
            }
            if (depth != 0)
                fail("unbalanced parentheses in WKT");
            v.type = PatchValue::Type::Geometry;
            v.text = std::string(s_.substr(start, i_ - start));
            if (!codec::wktToGpkg(v.text, 0))
                fail("not WKT: " + v.text);
            return v;
        }
        const std::size_t start = i_;
        while (i_ < s_.size() && s_[i_] != ' ' && s_[i_] != '\t' && s_[i_] != ')')
            ++i_;
        const std::string token(s_.substr(start, i_ - start));
        if (token.empty())
            fail("expected a value");
        if (token == "null")
            return v;
        if (token.rfind("blob:", 0) == 0) {
            const auto colon = token.find(':', 5);
            const auto bytes = colon == std::string::npos
                                   ? std::nullopt
                                   : codec::base64Decode(std::string_view(token).substr(colon + 1));
            if (!bytes)
                fail("bad blob value");
            if (sha256Hex(*bytes) != token.substr(5, colon - 5))
                fail("blob does not match its SHA-256");
            v.type = PatchValue::Type::Blob;
            v.text = *bytes;
            return v;
        }
        v.type = isInteger(token) ? PatchValue::Type::Integer
                 : isReal(token)  ? PatchValue::Type::Real
                                  : PatchValue::Type::Text;
        v.text = token;
        return v;
    }

    std::vector<std::pair<std::string, PatchValue>> fields() {
        std::vector<std::pair<std::string, PatchValue>> out;
        while (!end()) {
            std::string column = identifier();
            if (i_ >= s_.size() || s_[i_] != '=')
                fail("expected column=value");
            ++i_;
            if (i_ >= s_.size() || s_[i_] == ' ')
                fail("expected a value after '='");
            out.emplace_back(std::move(column), value());
        }
        return out;
    }

    std::vector<std::vector<PatchValue>> tuples() {
        std::vector<std::vector<PatchValue>> out;
        while (!end()) {
            expect('(');
            std::vector<PatchValue> tuple;
            while (peek() != ')') {
                if (end())
                    fail("unterminated list");
                tuple.push_back(value());
            }
            ++i_;
            out.push_back(std::move(tuple));
        }
        return out;
    }

    std::size_t at() const { return i_; }
    void seek(std::size_t i) { i_ = i; }
    std::string_view rest() const { return s_.substr(i_); }

private:
    std::string_view s_;
    std::size_t i_ = 0;
    int number_;
};

PatchLine readBodyLine(std::string_view text, int number) {
    LineReader r(text, number);
    PatchLine line;
    const char first = r.peek();
    if ((first == '-' || first == '+') &&
        (r.rest().size() == 1 || r.rest()[1] == ' ' || r.rest()[1] == '\t')) {
        r.seek(r.at() + 1);
        if (r.end() || r.peek() == '(') {
            line.kind = first == '-' ? PatchLine::Kind::OldList : PatchLine::Kind::NewList;
            line.tuples = r.tuples();
            return line;
        }
        line.kind = first == '-' ? PatchLine::Kind::RemovedRow : PatchLine::Kind::AddedRow;
        line.table = r.identifier();
        line.fields = r.fields();
        return line;
    }
    const std::string word = r.identifier();
    const std::size_t after = r.at();
    const char next = after < text.size() ? text[after] : '\0';
    if (next == '[' || next == '.') {
        line.kind = PatchLine::Kind::Value;
        line.table = word;
        if (next == '[') {
            r.seek(after + 1);
            while (r.peek() != ']') {
                if (r.end())
                    r.fail("unterminated key");
                line.key.push_back(r.name("]"));
            }
            r.seek(r.at() + 1);
        }
        if (r.rest().empty() || r.rest()[0] != '.')
            r.fail("expected '.' and a column");
        r.seek(r.at() + 1);
        line.column = r.identifier();
        line.old_value = r.value();
        if (!r.take("->"))
            r.fail("expected '->'");
        line.new_value = r.value();
        if (!r.end())
            r.fail("text after the new value");
        return line;
    }
    if (word == "geom") {
        line.kind = PatchLine::Kind::Geometry;
        line.new_value = r.value();
        if (line.new_value.type != PatchValue::Type::Geometry &&
            line.new_value.type != PatchValue::Type::Null)
            r.fail("expected WKT after geom");
        if (!r.end())
            r.fail("text after the geometry");
        return line;
    }
    line.table = word;
    if (r.peek() == '(') {
        line.kind = PatchLine::Kind::Columns;
        r.expect('(');
        while (r.peek() != ')') {
            if (r.end())
                r.fail("unterminated column list");
            line.columns.push_back(r.identifier());
        }
        r.seek(r.at() + 1);
        if (!r.end())
            r.fail("text after the column list");
        return line;
    }
    line.kind = PatchLine::Kind::Row;
    line.fields = r.fields();
    return line;
}

void readHeaderLine(PatchHeader& h, std::set<std::string>& seen, std::string_view text,
                    int number) {
    const auto colon = text.find(':');
    if (colon == std::string_view::npos)
        throw PatchError(number, "expected 'key: value' in the header");
    const std::string key(text.substr(0, colon));
    std::string value(text.substr(colon + 1));
    value.erase(0, value.find_first_not_of(" \t"));
    value.erase(value.find_last_not_of(" \t") + 1);
    if (!seen.insert(key).second)
        throw PatchError(number, "header key '" + key + "' twice");
    LineReader r(value, number);
    auto nullable = [](std::string v) { return v == "null" ? std::string() : v; };
    if (key == "patch-id")
        h.patch_id = value;
    else if (key == "title")
        h.title = value;
    else if (key == "author")
        h.author = value;
    else if (key == "agent")
        h.agent = value;
    else if (key == "created")
        h.created = value;
    else if (key == "source")
        h.source = value;
    else if (key == "from" || key == "to") {
        if (!r.take("rev"))
            r.fail("expected 'rev'");
        const std::string rev = nullable(r.name());
        if (!r.take("model"))
            r.fail("expected 'model'");
        const std::string model = nullable(r.name());
        if (!r.end())
            r.fail("text after the model hash");
        (key == "from" ? h.from_revision : h.to_revision) = rev;
        (key == "from" ? h.from_model : h.to_model) = model;
    } else if (key == "schema") {
        h.schema = r.name();
        if (!r.take("hash-version"))
            r.fail("expected 'hash-version'");
        const std::string version = r.name();
        if (!isInteger(version))
            r.fail("hash-version is not a number");
        h.hash_version = std::atoi(version.c_str());
    } else if (key == "units") {
        h.units = r.name();
        if (!r.take("crs"))
            r.fail("expected 'crs'");
        h.crs = nullable(r.name());
    } else if (key == "changes") {
        if (!isInteger(value))
            r.fail("changes is not a number");
        h.changes = std::atoi(value.c_str());
    } else if (key == "omitted")
        h.omitted = value;
    else
        throw PatchError(number, "unknown header key '" + key + "'");
}

// ---- Patch from two states ------------------------------------------------------------------

/// One table's rows of one object, in the table's order.
struct Rows {
    std::vector<std::vector<PatchValue>> values;
    std::vector<std::vector<std::string>> canonical; ///< As hashed: legacy NULLs read as defaults.
    std::vector<PatchValue> geoms;
};

/// What patch lines one registry entry needs, read once from the file.
struct TableReader {
    const TableSpec* spec = nullptr;
    std::vector<std::string> columns; ///< Physical order, without simulation_id, fid, ID, geom.
    std::vector<int> index;           ///< Their positions in SELECT *.
    std::vector<const char*> defaults;
    int geom = -1;                ///< Position of the object's geometry, or -1.
    std::vector<std::string> key; ///< Columns that name a row within its object.
    gpkg::StmtPtr select;

    Rows read(const std::string& partition, const std::string& kind, const std::string& id) {
        Rows out;
        sqlite3_reset(select.get());
        bind_text(select.get(), 1, partition);
        bind_text(select.get(), 2, kind);
        bind_text(select.get(), 3, id);
        while (sqlite3_step(select.get()) == SQLITE_ROW) {
            std::vector<PatchValue> row;
            std::vector<std::string> canon;
            for (std::size_t c = 0; c < index.size(); ++c) {
                row.push_back(valueOf(select.get(), index[c], false));
                canon.push_back(typed(select.get(), index[c], defaults[c]));
            }
            out.values.push_back(std::move(row));
            out.canonical.push_back(std::move(canon));
            if (geom >= 0)
                out.geoms.push_back(valueOf(select.get(), geom, true));
        }
        return out;
    }

    static PatchValue valueOf(sqlite3_stmt* s, int i, bool geometry) {
        PatchValue v;
        switch (sqlite3_column_type(s, i)) {
        case SQLITE_NULL:
            break;
        case SQLITE_INTEGER:
            v.type = PatchValue::Type::Integer;
            v.text = std::to_string(sqlite3_column_int64(s, i));
            break;
        case SQLITE_FLOAT:
            v.type = PatchValue::Type::Real;
            v.text = codec::formatReal(sqlite3_column_double(s, i));
            break;
        case SQLITE_TEXT:
            v.type = PatchValue::Type::Text;
            v.text = textOf(s, i);
            break;
        default: {
            const auto* p = static_cast<const char*>(sqlite3_column_blob(s, i));
            v.text.assign(p ? p : "", static_cast<std::size_t>(sqlite3_column_bytes(s, i)));
            v.type = PatchValue::Type::Blob;
            if (geometry)
                if (const auto wkt = codec::gpkgToWkt(v.text)) {
                    v.type = PatchValue::Type::Geometry;
                    v.text = *wkt;
                }
        }
        }
        return v;
    }
};

std::vector<TableReader> tableReaders(sqlite3* db) {
    std::vector<TableReader> out;
    const auto tables = existingTables(db);
    for (const auto& spec : registry()) {
        if (!tables.count(spec.table) || isMesh(spec))
            continue;
        TableReader t;
        t.spec = &spec;
        const auto excluded = splitList(spec.exclude);
        auto probe = prepare(db, std::string("SELECT * FROM ") + spec.source + " LIMIT 0");
        for (int c = 0; c < sqlite3_column_count(probe.get()); ++c) {
            const std::string name = sqlite3_column_name(probe.get(), c);
            if (name == "geom" && spec.feature)
                t.geom = c;
            else if (name != "simulation_id" && name != "fid" && !excluded.count(name) &&
                     !(std::string(spec.compare) == "ordered" && name == "ordinal")) {
                t.columns.push_back(name);
                t.index.push_back(c);
                const auto found = legacyNulls().find(std::string(spec.table) + "." + name);
                t.defaults.push_back(found == legacyNulls().end() ? nullptr : found->second);
            }
        }
        for (const auto& k : splitList(spec.order_by))
            if (std::find(t.columns.begin(), t.columns.end(), k) != t.columns.end())
                t.key.push_back(k);
        // splitList sorts; keep the registry's order of the key columns.
        std::stable_sort(t.key.begin(), t.key.end(), [&](const auto& a, const auto& b) {
            return std::string(spec.order_by).find(a) < std::string(spec.order_by).find(b);
        });
        std::string sql = std::string("SELECT * FROM ") + spec.source +
                          " WHERE simulation_id = ?1 AND (" + spec.kind_expr + ") = ?2 AND (" +
                          spec.id_expr + ") = ?3";
        if (spec.order_by[0])
            sql += std::string(" ORDER BY ") + spec.order_by;
        t.select = prepare(db, sql);
        out.push_back(std::move(t));
    }
    return out;
}

std::string literalKind(const TableSpec& spec) {
    const std::string kind = spec.kind_expr;
    return isLiteral(spec.kind_expr) ? kind.substr(1, kind.size() - 2) : std::string();
}

std::string displayOf(const PatchValue& v) {
    return v.type == PatchValue::Type::Null ? "null" : v.text;
}

/// Whole rows of an added or removed object.
void wholeRows(TableReader& t, const Rows& rows, bool added, PatchBlock& block) {
    if (rows.values.empty())
        return;
    if (std::string(t.spec->compare) == "ordered") {
        PatchLine columns;
        columns.kind = PatchLine::Kind::Columns;
        columns.table = t.spec->table;
        columns.columns = t.columns;
        block.lines.push_back(std::move(columns));
        PatchLine list;
        list.kind = added ? PatchLine::Kind::NewList : PatchLine::Kind::OldList;
        list.tuples = rows.values;
        block.lines.push_back(std::move(list));
        return;
    }
    for (std::size_t r = 0; r < rows.values.size(); ++r) {
        PatchLine row;
        row.kind = PatchLine::Kind::Row;
        row.table = t.spec->table;
        for (std::size_t c = 0; c < t.columns.size(); ++c)
            row.fields.emplace_back(t.columns[c], rows.values[r][c]);
        block.lines.push_back(std::move(row));
        if (t.geom >= 0) {
            PatchLine geom;
            geom.kind = PatchLine::Kind::Geometry;
            geom.new_value = rows.geoms[r];
            block.lines.push_back(std::move(geom));
        }
    }
}

/// The lines of one table of a changed object: values, rows in or out, or the list before and
/// after. A value that changed from an old ID to its new one is part of a rename.
void changedRows(TableReader& t, const Rows& before, const Rows& after,
                 const std::map<std::string, std::string>& rename_of, PatchBlock& block) {
    auto renamed = [&](const std::string& was, const std::string& now) {
        const auto found = rename_of.find(was);
        return found != rename_of.end() && found->second == now;
    };
    if (std::string(t.spec->compare) == "ordered") {
        bool same = before.values.size() == after.values.size();
        for (std::size_t r = 0; same && r < before.values.size(); ++r)
            for (std::size_t c = 0; same && c < t.columns.size(); ++c) {
                const auto& a = before.canonical[r][c];
                const auto& b = after.canonical[r][c];
                same = a == b ||
                       renamed(displayOf(before.values[r][c]), displayOf(after.values[r][c]));
            }
        if (same)
            return;
        PatchLine columns;
        columns.kind = PatchLine::Kind::Columns;
        columns.table = t.spec->table;
        columns.columns = t.columns;
        block.lines.push_back(std::move(columns));
        for (const bool older : {true, false}) {
            PatchLine list;
            list.kind = older ? PatchLine::Kind::OldList : PatchLine::Kind::NewList;
            list.tuples = (older ? before : after).values;
            block.lines.push_back(std::move(list));
        }
        return;
    }
    auto keyOf = [&](const Rows& rows, std::size_t r) {
        std::vector<std::string> key;
        for (const auto& k : t.key) {
            const auto c = static_cast<std::size_t>(
                std::find(t.columns.begin(), t.columns.end(), k) - t.columns.begin());
            key.push_back(displayOf(rows.values[r][c]));
        }
        return key;
    };
    std::map<std::vector<std::string>, std::size_t> old_rows;
    for (std::size_t r = 0; r < before.values.size(); ++r)
        old_rows.emplace(keyOf(before, r), r);
    auto rowLine = [&](const Rows& rows, std::size_t r, PatchLine::Kind kind) {
        PatchLine row;
        row.kind = kind;
        row.table = t.spec->table;
        for (std::size_t c = 0; c < t.columns.size(); ++c)
            row.fields.emplace_back(t.columns[c], rows.values[r][c]);
        block.lines.push_back(std::move(row));
        if (t.geom >= 0) {
            PatchLine geom;
            geom.kind = PatchLine::Kind::Geometry;
            geom.new_value = rows.geoms[r];
            block.lines.push_back(std::move(geom));
        }
    };
    for (std::size_t r = 0; r < after.values.size(); ++r) {
        const auto key = keyOf(after, r);
        const auto found = old_rows.find(key);
        if (found == old_rows.end()) {
            rowLine(after, r, PatchLine::Kind::AddedRow);
            continue;
        }
        const std::size_t o = found->second;
        for (std::size_t c = 0; c < t.columns.size(); ++c) {
            if (before.canonical[o][c] == after.canonical[r][c] ||
                renamed(displayOf(before.values[o][c]), displayOf(after.values[r][c])))
                continue;
            PatchLine value;
            value.kind = PatchLine::Kind::Value;
            value.table = t.spec->table;
            value.key = key;
            value.column = t.columns[c];
            value.old_value = before.values[o][c];
            value.new_value = after.values[r][c];
            block.lines.push_back(std::move(value));
        }
        if (t.geom >= 0 && before.geoms[o] != after.geoms[r]) {
            PatchLine value;
            value.kind = PatchLine::Kind::Value;
            value.table = t.spec->table;
            value.key = key;
            value.column = "geom";
            value.old_value = before.geoms[o];
            value.new_value = after.geoms[r];
            block.lines.push_back(std::move(value));
        }
        old_rows.erase(found);
    }
    std::vector<std::size_t> gone;
    for (const auto& [key, r] : old_rows)
        gone.push_back(r);
    std::sort(gone.begin(), gone.end());
    for (const std::size_t r : gone)
        rowLine(before, r, PatchLine::Kind::RemovedRow);
}

std::string scalarText(sqlite3* db, const std::string& sql, const std::string& p1 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) >= 1)
        bind_text(s.get(), 1, p1);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

} // namespace

std::string writePatch(const Patch& patch) {
    const PatchHeader& h = patch.header;
    const std::string text = body(patch);
    auto line = [](const char* key, const std::string& value) {
        return pad(std::string(key) + ":", 11) + oneLine(value) + "\n";
    };
    auto orNull = [](const std::string& v) { return v.empty() ? std::string("null") : v; };
    std::string out = std::string(kPatchMagic) + "\n";
    out += line("patch-id", sha256Hex(text));
    out += line("title", h.title);
    out += line("author", h.author);
    if (!h.agent.empty())
        out += line("agent", h.agent);
    out += line("created", h.created);
    out += line("source", h.source);
    out += line("from", "rev " + writeName(orNull(h.from_revision)) + "  model " +
                            writeName(orNull(h.from_model)));
    out += line("to", "rev " + writeName(orNull(h.to_revision)) + "  model " +
                          writeName(orNull(h.to_model)));
    out += line("schema", writeName(h.schema) + "  hash-version " + std::to_string(h.hash_version));
    out += line("units", writeName(h.units) + "  crs " + writeName(orNull(h.crs)));
    out += line("changes", std::to_string(patch.blocks.size()));
    if (!h.omitted.empty())
        out += line("omitted", h.omitted);
    return out + "\n" + text;
}

Patch readPatch(std::string_view input) {
    std::string text(input);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    Patch patch;
    std::set<std::string> seen;
    std::size_t pos = 0;
    int number = 0;
    bool in_header = true;
    PatchBlock* block = nullptr;
    while (pos < text.size()) {
        const std::size_t eol = std::min(text.find('\n', pos), text.size());
        const std::string_view line(text.data() + pos, eol - pos);
        pos = eol + 1;
        ++number;
        if (number == 1) {
            if (line != kPatchMagic)
                throw PatchError(1, std::string("expected '") + kPatchMagic + "'");
            continue;
        }
        if (in_header) {
            if (line.empty())
                in_header = false;
            else
                readHeaderLine(patch.header, seen, line, number);
            continue;
        }
        if (line.empty())
            continue;
        if (line[0] == '@') {
            LineReader r(line.substr(1), number);
            PatchBlock b;
            b.kind = r.name();
            b.id = r.name();
            b.change = r.name();
            if (std::find(std::begin(kChanges), std::end(kChanges), b.change) == std::end(kChanges))
                r.fail("unknown change '" + b.change + "'");
            if (b.change == "rename")
                b.new_id = r.name();
            if (!r.end())
                r.fail("text after the change");
            patch.blocks.push_back(std::move(b));
            block = &patch.blocks.back();
        } else if (line[0] == '#') {
            if (!block)
                throw PatchError(number, "a comment before the first block");
            std::string_view comment = line.substr(1);
            if (!comment.empty() && comment[0] == ' ')
                comment.remove_prefix(1);
            block->comments.emplace_back(comment);
        } else if (line[0] == ' ' || line[0] == '\t') {
            if (!block)
                throw PatchError(number, "a change line before the first block");
            block->lines.push_back(readBodyLine(line, number));
        } else
            throw PatchError(number, "expected '@', '#' or an indented line");
    }
    if (number == 0)
        throw PatchError(1, "empty file");
    if (in_header)
        throw PatchError(number, "the header has no blank line after it");
    for (const char* key : {"patch-id", "from", "to", "schema", "changes"})
        if (!seen.count(key))
            throw PatchError(number, std::string("header has no '") + key + "'");
    if (patch.header.changes != static_cast<int>(patch.blocks.size()))
        throw PatchError(number, "header says " + std::to_string(patch.header.changes) +
                                     " changes, the patch has " +
                                     std::to_string(patch.blocks.size()));
    return patch;
}

bool patchIdVerifies(std::string_view input) {
    std::string text(input);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    try {
        const Patch patch = readPatch(text);
        return patch.header.patch_id == sha256Hex(bodyOf(text));
    } catch (const PatchError&) {
        return false;
    }
}

Patch createPatch(sqlite3* db, const std::string& from_ref, const std::string& to_ref,
                  const PatchFilter& filter) {
    registerFunctions(db);
    const Status now = status(db);
    const std::string from = from_ref.empty() ? now.base_revision_id : resolve(db, from_ref);
    if (from.empty())
        throw HistoryError(Error::NotFound, "the project has no revision to start a patch from");
    // A working copy without changes is its base revision, whose title and author the patch takes.
    const std::string to = !to_ref.empty() ? resolve(db, to_ref)
                           : now.dirty     ? std::string()
                                           : now.base_revision_id;
    const std::vector<Change> changes = compare(db, from, to);

    auto revision = [&](const std::string& id) {
        RevisionInfo info;
        auto s = prepare(db, "SELECT r.snapshot_id, s.model_hash, r.message, r.author, "
                             "r.agent_session FROM prov_revisions r JOIN prov_snapshots s ON "
                             "s.snapshot_id = r.snapshot_id WHERE r.revision_id = ?1");
        bind_text(s.get(), 1, id);
        if (sqlite3_step(s.get()) == SQLITE_ROW) {
            info.revision_id = id;
            info.snapshot_id = textOf(s.get(), 0);
            info.model_hash = textOf(s.get(), 1);
            info.message = textOf(s.get(), 2);
            info.author = textOf(s.get(), 3);
            info.agent_session = textOf(s.get(), 4);
        }
        return info;
    };
    const RevisionInfo older = revision(from);
    const RevisionInfo newer = to.empty() ? RevisionInfo{} : revision(to);
    const std::string from_part = older.snapshot_id;
    const std::string to_part = to.empty() ? std::string(kWorkingCopy) : newer.snapshot_id;

    Patch patch;
    PatchHeader& h = patch.header;
    h.from_revision = from;
    h.from_model = older.model_hash;
    h.to_revision = to;
    h.to_model = to.empty() ? now.model_hash : newer.model_hash;
    h.schema = gpkg::kSchemaVersion;
    h.hash_version = gpkg::kHashVersion;
    h.created = scalarText(db, "SELECT strftime('%Y-%m-%dT%H:%M:%SZ','now')");
    const char* file = sqlite3_db_filename(db, "main");
    h.source = file && *file ? std::filesystem::path(file).filename().string() : std::string();
    // The store keeps FLOW_UNITS as the FlowUnits enum value; CMS, LPS and MLD are SI.
    const std::string flow_units = scalarText(
        db, "SELECT value FROM options WHERE simulation_id = ?1 AND key = 'FLOW_UNITS'", to_part);
    const int flow = std::atoi(flow_units.c_str());
    h.units = (flow == static_cast<int>(FlowUnits::CMS) ||
               flow == static_cast<int>(FlowUnits::LPS) || flow == static_cast<int>(FlowUnits::MLD))
                  ? "SI"
                  : "US";
    if (existingTables(db).count("gpkg_geometry_columns")) {
        auto s = prepare(db, "SELECT r.organization, r.organization_coordsys_id FROM "
                             "gpkg_geometry_columns g JOIN gpkg_spatial_ref_sys r ON r.srs_id = "
                             "g.srs_id WHERE g.table_name = 'nodes' AND g.srs_id > 0");
        if (sqlite3_step(s.get()) == SQLITE_ROW) {
            const std::string org = textOf(s.get(), 0);
            if (!org.empty() && org != "NONE")
                h.crs = org + ":" + std::to_string(sqlite3_column_int64(s.get(), 1));
        }
    }

    // Who and why: given, else the newest revision's, else the uncommitted journal's.
    std::vector<JournalEntry> entries;
    std::set<std::string> in_range;
    for (const auto& r : log(db, to.empty() ? now.base_revision_id : to))
        in_range.insert(r.revision_id);
    for (const auto& r : log(db, from))
        in_range.erase(r.revision_id);
    for (const auto& r : log(db, to.empty() ? now.base_revision_id : to)) // newest first
        if (in_range.count(r.revision_id)) {
            auto some = journal(db, r.revision_id);
            entries.insert(entries.begin(), some.begin(), some.end());
        }
    if (to.empty())
        for (const auto& e : journal(db, {}))
            if (!e.undone)
                entries.push_back(e);
    h.title = filter.title;
    if (h.title.empty())
        h.title = to.empty() ? journalDraft(db) : newer.message;
    h.title = h.title.substr(0, h.title.find('\n'));
    if (h.title.empty())
        h.title = "Changes from " + from.substr(0, 12) + " to " +
                  (to.empty() ? std::string("the working copy") : to.substr(0, 12));
    if (!filter.who.author.empty()) {
        h.author = filter.who.author;
        h.agent = filter.who.agent_session;
    } else if (!to.empty()) {
        h.author = newer.author;
        h.agent = newer.agent_session;
    } else {
        h.author = kEngineAuthor;
        for (const auto& e : entries)
            if (e.revision_id.empty())
                h.author = e.actor, h.agent = e.agent_session;
    }

    // The changed objects, in compare's order, and what happened to each.
    struct Object {
        std::string kind, id, renamed_from;
        std::set<std::string> changes;
    };
    std::vector<Object> objects;
    std::map<std::pair<std::string, std::string>, std::size_t> where;
    std::map<std::string, std::string> rename_of;
    for (const auto& c : changes) {
        if (c.kind == "mesh") {
            h.omitted = "mesh";
            continue;
        }
        const auto key = std::make_pair(c.kind, c.id);
        auto found = where.find(key);
        if (found == where.end()) {
            found = where.emplace(key, objects.size()).first;
            objects.push_back({c.kind, c.id, {}, {}});
        }
        Object& o = objects[found->second];
        o.changes.insert(c.change);
        if (c.change == "renamed") {
            o.renamed_from = c.renamed_from;
            rename_of[c.renamed_from] = c.id;
        }
    }

    std::vector<TableReader> readers = tableReaders(db);
    std::map<std::string, std::map<std::string, std::string>> text_before, text_after;
    const auto tables = existingTables(db);
    for (const auto& table : textTables())
        if (tables.count(table)) {
            text_before[table] = readTextTable(db, table, from_part);
            text_after[table] = readTextTable(db, table, to_part);
        }

    for (const Object& o : objects) {
        if (!filter.kinds.empty() && !filter.kinds.count(o.kind))
            continue;
        if (!filter.ids.empty() && !filter.ids.count(o.id) && !filter.ids.count(o.renamed_from))
            continue;
        PatchBlock block;
        block.kind = o.kind;
        const bool added = o.changes.count("added") > 0, removed = o.changes.count("removed") > 0;
        const std::string old_id = o.renamed_from.empty() ? o.id : o.renamed_from;
        block.id = old_id;
        if (added)
            block.change = "add";
        else if (removed)
            block.change = "remove";
        else if (!o.renamed_from.empty()) {
            block.change = "rename";
            block.new_id = o.id;
        } else
            block.change = o.changes.count("modified") ? "modify" : "move";

        if (o.kind == "section") {
            for (const auto& [table, before] : text_before) {
                const auto& after = text_after[table];
                const auto a = before.find(old_id), b = after.find(o.id);
                const bool had = a != before.end(), has = b != after.end();
                auto text = [](const std::string& t) {
                    return PatchValue{PatchValue::Type::Text, t};
                };
                if (!had && !has)
                    continue;
                PatchLine line;
                line.table = table;
                if (had && has) {
                    if (a->second == b->second)
                        continue;
                    line.kind = PatchLine::Kind::Value;
                    line.column = "sections";
                    line.old_value = text(a->second);
                    line.new_value = text(b->second);
                } else {
                    line.kind = PatchLine::Kind::Row;
                    line.fields.emplace_back("sections", text(had ? a->second : b->second));
                }
                block.lines.push_back(std::move(line));
            }
        } else {
            for (auto& t : readers) {
                const std::string kind = literalKind(*t.spec);
                if (!kind.empty() && kind != o.kind)
                    continue;
                if (added)
                    wholeRows(t, t.read(to_part, o.kind, o.id), true, block);
                else if (removed)
                    wholeRows(t, t.read(from_part, o.kind, old_id), false, block);
                else
                    changedRows(t, t.read(from_part, o.kind, old_id), t.read(to_part, o.kind, o.id),
                                rename_of, block);
            }
        }
        if (block.change == "modify" && !block.lines.empty() &&
            std::all_of(block.lines.begin(), block.lines.end(), [](const PatchLine& l) {
                return l.kind == PatchLine::Kind::Columns || l.kind == PatchLine::Kind::OldList ||
                       l.kind == PatchLine::Kind::NewList;
            }))
            block.change = "replace";

        for (const auto& e : entries) {
            const auto refs = parseObjectRefs(e.object_refs);
            if (!refs)
                continue;
            for (const auto& ref : *refs) {
                const auto kind = ref.find("kind"), id = ref.find("id");
                const auto from_id = ref.find("renamed_from");
                if (kind == ref.end() || kind->second != o.kind)
                    continue;
                const bool match =
                    (id != ref.end() && (id->second == o.id || id->second == old_id)) ||
                    (from_id != ref.end() && from_id->second == old_id);
                if (match) {
                    block.comments.push_back(e.description);
                    break;
                }
            }
        }
        patch.blocks.push_back(std::move(block));
    }
    h.changes = static_cast<int>(patch.blocks.size());
    return patch;
}

} // namespace openswmm::scn
