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
 * @file      ScenarioApply.cpp
 * @brief     Checking a patch against a working copy and applying it.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioApply.hpp"
#include "GeoPackageReader.hpp"
#include "ModelSupplement.hpp"
#include "ProvenanceSchema.hpp"
#include "ScenarioCodec.hpp"
#include "ScenarioCompare.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioMerge.hpp"
#include "ScenarioRegistry.hpp"
#include "ScenarioRows.hpp"
#include "core/FileIO.hpp"
#include "core/InputPluginPreload.hpp"
#include "core/SimulationOptions.hpp"
#include "core/UnitConversion.hpp"
#include "data/LinkData.hpp"
#include "edit/UnitsChange.hpp"

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <sstream>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

constexpr const char* kGeoPackagePlugin = "org.hydrocouple.openswmm.plugins.geopackage";
/// The partition an apply keeps the working copy in until the result loads.
constexpr const char* kBackup = "apply:backup";
/// The partition a three-way apply builds theirs in: the patch applied to its from revision.
constexpr const char* kTheirs = "apply:theirs";

// ---- Values ---------------------------------------------------------------------------------

bool isNumber(const PatchValue& v) {
    return v.type == PatchValue::Type::Integer || v.type == PatchValue::Type::Real;
}

/// A legacy NULL read as its default (plan: Canonical model hash).
PatchValue orDefault(const PatchValue& v, const char* null_default) {
    if (v.type != PatchValue::Type::Null || !null_default)
        return v;
    PatchValue d;
    d.type = null_default[0] == 'I' ? PatchValue::Type::Integer : PatchValue::Type::Real;
    d.text = null_default + 1;
    return d;
}

/// True when two values are the same; @p tolerant lets numbers differ in their last digits, as a
/// value converted to other units does.
bool sameValue(const PatchValue& a, const PatchValue& b, const char* null_default = nullptr,
               bool tolerant = false) {
    const PatchValue x = orDefault(a, null_default), y = orDefault(b, null_default);
    if (isNumber(x) && isNumber(y)) {
        const double u = std::strtod(x.text.c_str(), nullptr);
        const double v = std::strtod(y.text.c_str(), nullptr);
        return u == v ||
               (tolerant && std::fabs(u - v) <= 1e-12 * std::max(std::fabs(u), std::fabs(v)));
    }
    return x.type == y.type && x.text == y.text;
}

/// A value as the report shows it.
std::string shown(const PatchValue& v) {
    switch (v.type) {
    case PatchValue::Type::Null:
        return "null";
    case PatchValue::Type::Blob:
        return "blob " + sha256Hex(v.text).substr(0, 12);
    default:
        return v.text;
    }
}

void bindValue(sqlite3_stmt* s, int i, const PatchValue& v, std::int32_t srs_id) {
    switch (v.type) {
    case PatchValue::Type::Null:
        sqlite3_bind_null(s, i);
        break;
    case PatchValue::Type::Integer:
        sqlite3_bind_int64(s, i, std::strtoll(v.text.c_str(), nullptr, 10));
        break;
    case PatchValue::Type::Real:
        sqlite3_bind_double(s, i, std::strtod(v.text.c_str(), nullptr));
        break;
    case PatchValue::Type::Text:
        sqlite3_bind_text(s, i, v.text.data(), static_cast<int>(v.text.size()), SQLITE_TRANSIENT);
        break;
    case PatchValue::Type::Blob:
        sqlite3_bind_blob(s, i, v.text.data(), static_cast<int>(v.text.size()), SQLITE_TRANSIENT);
        break;
    case PatchValue::Type::Geometry:
        if (const auto blob = codec::wktToGpkg(v.text, srs_id))
            sqlite3_bind_blob(s, i, blob->data(), static_cast<int>(blob->size()), SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(s, i);
        break;
    }
}

/// A value a person typed, read like the value it replaces: a number where one fits.
PatchValue typedValue(const std::string& text, const PatchValue& like) {
    PatchValue v;
    if (text == "null")
        return v;
    if (like.type != PatchValue::Type::Text && !text.empty()) {
        char* end = nullptr;
        std::strtod(text.c_str(), &end);
        if (end && *end == '\0') {
            const bool integral = text.find_first_of(".eEnN") == std::string::npos;
            v.type = like.type == PatchValue::Type::Integer && integral ? PatchValue::Type::Integer
                                                                        : PatchValue::Type::Real;
            v.text = text;
            return v;
        }
    }
    v.type = PatchValue::Type::Text;
    v.text = text;
    return v;
}

bool isIdentifier(const char* expr) {
    if (!*expr)
        return false;
    for (const char* p = expr; *p; ++p)
        if (!std::isalnum(static_cast<unsigned char>(*p)) && *p != '_')
            return false;
    return true;
}

std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts)
        out += (out.empty() ? "" : ",") + p;
    return out;
}

/// One coordinate of a geometry, without Z or M.
struct Point {
    double x = 0, y = 0;
};

double distance(const Point& a, const Point& b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}

/// Every coordinate of a WKT text, in order.
std::vector<Point> coordinates(const std::string& wkt) {
    const auto open = wkt.find('(');
    if (open == std::string::npos)
        return {};
    const std::string head = wkt.substr(0, open);
    const std::size_t stride =
        head.find("ZM") != std::string::npos                                             ? 4
        : (head.find(" Z") != std::string::npos || head.find(" M") != std::string::npos) ? 3
                                                                                         : 2;
    std::vector<double> numbers;
    const char* p = wkt.c_str() + open;
    while (*p) {
        if (std::isdigit(static_cast<unsigned char>(*p)) || *p == '-' || *p == '+' || *p == '.') {
            char* end = nullptr;
            numbers.push_back(std::strtod(p, &end));
            p = end > p ? end : p + 1;
        } else {
            ++p;
        }
    }
    std::vector<Point> out;
    for (std::size_t i = 0; i + 1 < numbers.size(); i += stride)
        out.push_back({numbers[i], numbers[i + 1]});
    return out;
}

/// The vertices of a WKT point or line string; empty for another geometry or text that is not
/// WKT.
std::vector<Point> vertices(const std::string& wkt) {
    const bool point = wkt.rfind("POINT", 0) == 0, line = wkt.rfind("LINESTRING", 0) == 0;
    if ((!point && !line) || !codec::wktToGpkg(wkt, 0))
        return {};
    return coordinates(wkt);
}

/// True when two geometries have as many vertices, each within @p tolerance of its pair.
bool nearGeometry(const PatchValue& a, const PatchValue& b, double tolerance) {
    if (a.type != PatchValue::Type::Geometry || b.type != PatchValue::Type::Geometry)
        return sameValue(a, b);
    const std::vector<Point> p = coordinates(a.text), q = coordinates(b.text);
    if (p.empty() || p.size() != q.size())
        return sameValue(a, b);
    for (std::size_t i = 0; i < p.size(); ++i)
        if (distance(p[i], q[i]) > tolerance)
            return false;
    return true;
}

/// A distance as a message shows it.
std::string approx(double v) {
    char text[32];
    std::snprintf(text, sizeof text, v >= 1000 ? "%.0f" : "%.3g", v);
    return text;
}

/// Grow an item's extent by every coordinate of a WKT text.
void growExtent(ApplyItem& item, const std::string& wkt) {
    for (const Point& c : coordinates(wkt)) {
        const double x = c.x, y = c.y;
        if (!item.has_extent) {
            item.min_x = item.max_x = x;
            item.min_y = item.max_y = y;
            item.has_extent = true;
        }
        item.min_x = std::min(item.min_x, x);
        item.max_x = std::max(item.max_x, x);
        item.min_y = std::min(item.min_y, y);
        item.max_y = std::max(item.max_y, y);
    }
}

std::string scalarText(sqlite3* db, const std::string& sql, const std::string& p1 = {},
                       const std::string& p2 = {}) {
    auto s = prepare(db, sql);
    const int n = sqlite3_bind_parameter_count(s.get());
    if (n >= 1)
        bind_text(s.get(), 1, p1);
    if (n >= 2)
        bind_text(s.get(), 2, p2);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

/// "US" or "SI", from a partition's FLOW_UNITS (stored as the FlowUnits enum value).
std::string unitsOf(sqlite3* db, const std::string& partition) {
    const int flow = std::atoi(
        scalarText(db, "SELECT value FROM options WHERE simulation_id = ?1 AND key = 'FLOW_UNITS'",
                   partition)
            .c_str());
    return flow == static_cast<int>(FlowUnits::CMS) || flow == static_cast<int>(FlowUnits::LPS) ||
                   flow == static_cast<int>(FlowUnits::MLD)
               ? "SI"
               : "US";
}

/// The file's CRS, such as "EPSG:2229"; empty when undefined.
std::string crsOf(sqlite3* db) {
    if (!existingTables(db).count("gpkg_geometry_columns"))
        return {};
    auto s = prepare(db, "SELECT r.organization, r.organization_coordsys_id FROM "
                         "gpkg_geometry_columns g JOIN gpkg_spatial_ref_sys r ON r.srs_id = "
                         "g.srs_id WHERE g.table_name = 'nodes' AND g.srs_id > 0");
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return {};
    const std::string org = textOf(s.get(), 0);
    return org.empty() || org == "NONE"
               ? std::string()
               : org + ":" + std::to_string(sqlite3_column_int64(s.get(), 1));
}

// ---- The target -----------------------------------------------------------------------------

/// The working copy a patch is checked against, and how the patch's values map onto it.
struct Target {
    sqlite3* db = nullptr;
    std::string partition = kWorkingCopy; ///< Read and written: the working copy, or theirs.
    std::vector<TableReader> readers;
    std::set<std::string> tables;
    std::map<std::string, std::set<std::string>> columns; ///< Physical columns per table.
    std::map<std::string, std::int32_t> srs;              ///< srs_id per feature table.
    IdMap id_map;                                         ///< The caller's.
    IdMap located; ///< (kind, patch ID) to target ID, matched by location.
    std::map<std::string, std::set<std::string>> reference_kinds; ///< "table.column" of every
                                                                  ///< reference: kinds it names.
    double tolerance = 0;       ///< Match by location within it; 0 does not.
    bool skip_geometry = false; ///< The CRS differs.
    bool convert_units = false; ///< The unit system differs.
    double length_ratio = 1.0, depth_ratio = 1.0;
    bool darcy_weisbach = false;

    /// The ID an object of this kind has in the target: matched by location, else through the
    /// ID map, else its own.
    std::string mapped(const std::string& kind, const std::string& id) const {
        for (const auto* m : {&located, &id_map})
            if (const auto found = m->find({kind, id}); found != m->end())
                return found->second;
        const auto found = id_map.find({std::string(), id});
        return found == id_map.end() ? id : found->second;
    }

    /// How mapped() finds an object: "location", "map" or "id".
    std::string how(const std::string& kind, const std::string& id) const {
        if (located.count({kind, id}))
            return "location";
        return id_map.count({kind, id}) || id_map.count({std::string(), id}) ? "map" : "id";
    }

    bool isReference(const std::string& table, const std::string& column) const {
        return reference_kinds.count(table + "." + column) > 0;
    }

    /// A referenced ID as the target names it, for a reference to any of the column's kinds.
    std::string mappedReference(const std::string& table, const std::string& column,
                                const std::string& id) const {
        const auto kinds = reference_kinds.find(table + "." + column);
        if (kinds == reference_kinds.end())
            return id;
        for (const auto& kind : kinds->second)
            if (const std::string to = mapped(kind, id); to != id)
                return to;
        return id;
    }

    /// True when two geometries are the same: within the tolerance when matching by location.
    bool sameGeometry(const PatchValue& a, const PatchValue& b) const {
        return tolerance > 0 ? nearGeometry(a, b, tolerance) : sameValue(a, b);
    }

    bool hasColumn(const std::string& table, const std::string& column) const {
        const auto found = columns.find(table);
        return found != columns.end() && found->second.count(column);
    }

    /// A patch value as the target stores it: a referenced ID through the matches and the ID
    /// map, a cross-section size in the target's units.
    PatchValue local(const std::string& table, const std::string& column, PatchValue v,
                     const std::string& shape) const {
        if (v.type == PatchValue::Type::Text && isReference(table, column))
            v.text = mappedReference(table, column, v.text);
        if (convert_units && isNumber(v) && table == "links" &&
            column.rfind("xsect_geom", 0) == 0 && column.size() == 11) {
            const int k = column[10] - '0';
            const auto q =
                edit::units::xsectGeomQuantity(gpkg::parse_xsect_shape(shape), k, darcy_weisbach);
            const double ratio = q == edit::units::Quantity::Length      ? length_ratio
                                 : q == edit::units::Quantity::RainDepth ? depth_ratio
                                                                         : 1.0;
            if (ratio != 1.0) {
                v.type = PatchValue::Type::Real;
                v.text = codec::formatReal(std::strtod(v.text.c_str(), nullptr) * ratio);
            }
        }
        return v;
    }

    std::vector<TableReader*> readersFor(const std::string& kind) {
        std::vector<TableReader*> out;
        for (auto& r : readers) {
            const std::string k = literalKind(*r.spec);
            if (k.empty() || k == kind)
                out.push_back(&r);
        }
        return out;
    }

    TableReader* reader(const std::string& table, bool ordered) {
        for (auto& r : readers)
            if (table == r.spec->table && (std::string(r.spec->compare) == "ordered") == ordered)
                return &r;
        return nullptr;
    }
};

/// An object's rows in the target's partition, by table.
using ObjectRows = std::map<const TableReader*, Rows>;

ObjectRows readObject(Target& t, const std::string& kind, const std::string& id) {
    ObjectRows out;
    for (auto* r : t.readersFor(kind)) {
        Rows rows = r->read(t.partition, kind, id);
        if (!rows.values.empty())
            out.emplace(r, std::move(rows));
    }
    return out;
}

/// The value of a column in one row; geometry for "geom".
PatchValue cell(const TableReader& r, const Rows& rows, std::size_t row, const std::string& col) {
    if (col == "geom")
        return row < rows.geoms.size() ? rows.geoms[row] : PatchValue{};
    const auto c = std::find(r.columns.begin(), r.columns.end(), col);
    return c == r.columns.end() ? PatchValue{} : rows.values[row][c - r.columns.begin()];
}

const char* nullDefault(const TableReader& r, const std::string& col) {
    const auto c = std::find(r.columns.begin(), r.columns.end(), col);
    return c == r.columns.end() ? nullptr : r.defaults[c - r.columns.begin()];
}

/// The row of an object with this key (the key columns' values as a patch writes them).
std::optional<std::size_t> findRow(const TableReader& r, const Rows& rows,
                                   const std::vector<std::string>& key) {
    for (std::size_t i = 0; i < rows.values.size(); ++i) {
        bool match = key.size() == r.key.size();
        for (std::size_t k = 0; match && k < r.key.size(); ++k)
            match = displayOf(cell(r, rows, i, r.key[k])) == key[k];
        if (match)
            return i;
    }
    return std::nullopt;
}

/// The rows of one table of a whole object, as a patch carries them.
struct PatchRows {
    std::vector<std::vector<std::pair<std::string, PatchValue>>> rows;
    std::vector<PatchValue> geoms;
    std::vector<std::string> columns;            ///< An ordered list's columns.
    std::vector<std::vector<PatchValue>> tuples; ///< An ordered list's rows.
};

std::string fieldText(const std::vector<std::pair<std::string, PatchValue>>& fields,
                      const std::string& name) {
    for (const auto& [n, v] : fields)
        if (n == name)
            return v.text;
    return {};
}

/// Map a row's referenced IDs and convert its cross-section sizes.
void localize(const Target& t, const std::string& table,
              std::vector<std::pair<std::string, PatchValue>>& fields) {
    const std::string shape = fieldText(fields, "xsect_shape");
    for (auto& [name, value] : fields)
        value = t.local(table, name, value, shape);
}

/// The whole object a block adds (or removes, with @p older), by table; "#list" marks a list.
std::map<std::string, PatchRows> patchObject(const Target& t, const PatchBlock& b, bool older) {
    std::map<std::string, PatchRows> out;
    std::string list_table;
    PatchRows* last = nullptr;
    for (const auto& line : b.lines) {
        switch (line.kind) {
        case PatchLine::Kind::Row: {
            PatchRows& p = out[line.table];
            auto fields = line.fields;
            localize(t, line.table, fields);
            p.rows.push_back(std::move(fields));
            p.geoms.emplace_back();
            last = &p;
            break;
        }
        case PatchLine::Kind::Geometry:
            if (last && !last->geoms.empty())
                last->geoms.back() = line.new_value;
            break;
        case PatchLine::Kind::Columns:
            list_table = line.table;
            out[list_table + "#list"].columns = line.columns;
            break;
        case PatchLine::Kind::OldList:
        case PatchLine::Kind::NewList:
            if ((line.kind == PatchLine::Kind::OldList) == older) {
                PatchRows& p = out[list_table + "#list"];
                for (auto tuple : line.tuples) {
                    for (std::size_t c = 0; c < tuple.size() && c < p.columns.size(); ++c)
                        tuple[c] = t.local(list_table, p.columns[c], tuple[c], {});
                    p.tuples.push_back(std::move(tuple));
                }
            }
            break;
        default:
            break;
        }
    }
    return out;
}

/// An object as another partition of the file holds it, in the shape patchObject() gives.
std::map<std::string, PatchRows> partitionObject(Target& t, const std::string& partition,
                                                 const std::string& kind, const std::string& id) {
    std::map<std::string, PatchRows> out;
    for (auto* r : t.readersFor(kind)) {
        const Rows rows = r->read(partition, kind, id);
        if (rows.values.empty())
            continue;
        const bool ordered = std::string(r->spec->compare) == "ordered";
        PatchRows& p = out[std::string(r->spec->table) + (ordered ? "#list" : "")];
        if (ordered) {
            p.columns = r->columns;
            p.tuples = rows.values;
            continue;
        }
        for (std::size_t i = 0; i < rows.values.size(); ++i) {
            std::vector<std::pair<std::string, PatchValue>> fields;
            for (std::size_t c = 0; c < r->columns.size(); ++c)
                fields.emplace_back(r->columns[c], rows.values[i][c]);
            p.rows.push_back(std::move(fields));
            p.geoms.push_back(i < rows.geoms.size() ? rows.geoms[i] : PatchValue{});
        }
    }
    return out;
}

/// An ordered list of the target as tuples in the patch's column order.
std::vector<std::vector<PatchValue>> listOf(const TableReader& r, const Rows& rows,
                                            const std::vector<std::string>& columns) {
    std::vector<std::vector<PatchValue>> out;
    for (std::size_t i = 0; i < rows.values.size(); ++i) {
        std::vector<PatchValue> tuple;
        for (const auto& c : columns)
            tuple.push_back(cell(r, rows, i, c));
        out.push_back(std::move(tuple));
    }
    return out;
}

bool sameList(const Target& t, const TableReader& r, const std::vector<std::vector<PatchValue>>& a,
              const std::vector<std::vector<PatchValue>>& b,
              const std::vector<std::string>& columns) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        for (std::size_t c = 0; c < columns.size() && c < a[i].size() && c < b[i].size(); ++c)
            if (!sameValue(a[i][c], b[i][c], nullDefault(r, columns[c]), t.convert_units))
                return false;
    return true;
}

/// True when one target row holds every field of a patch row (and its geometry, when used).
bool sameRow(const Target& t, const TableReader& r, const Rows& rows, std::size_t i,
             const std::vector<std::pair<std::string, PatchValue>>& fields,
             const PatchValue& geom) {
    for (const auto& [name, value] : fields)
        if (std::find(r.columns.begin(), r.columns.end(), name) != r.columns.end() &&
            !sameValue(cell(r, rows, i, name), value, nullDefault(r, name), t.convert_units))
            return false;
    return t.skip_geometry || r.geom < 0 || t.sameGeometry(cell(r, rows, i, "geom"), geom);
}

/// True when the target's object is the patch's: the same rows in every table of its kind.
bool sameObject(Target& t, const std::string& kind, const ObjectRows& target,
                const std::map<std::string, PatchRows>& patch) {
    for (auto* r : t.readersFor(kind)) {
        const bool ordered = std::string(r->spec->compare) == "ordered";
        const auto have = target.find(r);
        const auto want = patch.find(std::string(r->spec->table) + (ordered ? "#list" : ""));
        const std::size_t n_have = have == target.end() ? 0 : have->second.values.size();
        const std::size_t n_want =
            want == patch.end() ? 0
                                : (ordered ? want->second.tuples.size() : want->second.rows.size());
        if (n_have != n_want)
            return false;
        if (n_have == 0)
            continue;
        if (ordered) {
            if (!sameList(t, *r, listOf(*r, have->second, want->second.columns),
                          want->second.tuples, want->second.columns))
                return false;
            continue;
        }
        std::vector<bool> used(n_have, false);
        for (std::size_t p = 0; p < n_want; ++p) {
            bool found = false;
            for (std::size_t i = 0; i < n_have && !found; ++i)
                if (!used[i] &&
                    sameRow(t, *r, have->second, i, want->second.rows[p], want->second.geoms[p]))
                    used[i] = found = true;
            if (!found)
                return false;
        }
    }
    return true;
}

// ---- Writing --------------------------------------------------------------------------------

/// The columns that name a new row's object: what the registry leaves out of its row text.
std::vector<std::pair<std::string, PatchValue>>
idColumns(Target& t, const TableSpec& spec, const std::string& id,
          const std::vector<std::pair<std::string, PatchValue>>& fields) {
    auto text = [](const std::string& s) { return PatchValue{PatchValue::Type::Text, s}; };
    auto integer = [](const std::string& s) {
        return PatchValue{PatchValue::Type::Integer, s.empty() ? "0" : s};
    };
    const std::string table = spec.table;
    if (table == "model_properties") {
        static const std::set<std::string> objects = {"node",     "link", "weir",
                                                      "subcatch", "gage", "pollutant"};
        const std::string scope = fieldText(fields, "scope");
        return {{"object_id", text(objects.count(scope) ? id : id.substr(id.find(':') + 1))}};
    }
    if (table.rfind("routing_interface_", 0) == 0) {
        const auto colon = id.find(':');
        return {{"role", text(id.substr(0, colon))},
                {"direction", text(colon == std::string::npos ? "" : id.substr(colon + 1))}};
    }
    if (table == "external_input_files")
        return {{"name", text(id)},
                {"file_index", integer(scalarText(t.db,
                                                  "SELECT COALESCE(MAX(file_index) + 1, 0) FROM "
                                                  "external_input_files WHERE simulation_id = ?1",
                                                  t.partition))}};
    if (table == "control_rules")
        return {{"ordinal", integer(scalarText(t.db,
                                               "SELECT COALESCE(MAX(ordinal) + 1, 0) FROM "
                                               "control_rules WHERE simulation_id = ?1",
                                               t.partition))}};
    if (isIdentifier(spec.id_expr))
        return {{spec.id_expr, text(id)}};
    return {};
}

/// The file_index of an input file the target holds under this name.
PatchValue fileIndex(Target& t, const std::string& name) {
    const std::string index = scalarText(
        t.db, "SELECT file_index FROM external_input_files WHERE simulation_id = ?1 AND name = ?2",
        t.partition, name);
    return index.empty() ? PatchValue{} : PatchValue{PatchValue::Type::Integer, index};
}

void insertRow(Target& t, const TableReader& r, const std::string& id,
               std::vector<std::pair<std::string, PatchValue>> fields, const PatchValue& geom,
               int ordinal) {
    const std::string table = r.spec->table;
    std::vector<std::pair<std::string, PatchValue>> values = {
        {"simulation_id", PatchValue{PatchValue::Type::Text, t.partition}}};
    for (auto& v : idColumns(t, *r.spec, id, fields))
        values.push_back(std::move(v));
    if (table == "external_input_refs")
        for (auto& [name, value] : fields)
            if (name == "file_name") {
                name = "file_index";
                value = fileIndex(t, value.text);
            }
    for (auto& [name, value] : fields)
        if (t.hasColumn(table, name) &&
            std::none_of(values.begin(), values.end(),
                         [&](const auto& v) { return v.first == name; }))
            values.emplace_back(name, value);
    if (r.geom >= 0 && !t.skip_geometry && geom.type != PatchValue::Type::Null)
        values.emplace_back("geom", geom);
    if (ordinal >= 0 && t.hasColumn(table, "ordinal") &&
        std::none_of(values.begin(), values.end(),
                     [](const auto& v) { return v.first == "ordinal"; }))
        values.emplace_back("ordinal",
                            PatchValue{PatchValue::Type::Integer, std::to_string(ordinal)});
    std::string names, marks;
    for (std::size_t i = 0; i < values.size(); ++i) {
        names += (i ? ", \"" : "\"") + values[i].first + "\"";
        marks += i ? ", ?" : "?";
    }
    auto s = prepare(t.db, "INSERT INTO \"" + table + "\" (" + names + ") VALUES (" + marks + ")");
    const auto srs = t.srs.count(table) ? t.srs.at(table) : 0;
    for (std::size_t i = 0; i < values.size(); ++i)
        bindValue(s.get(), static_cast<int>(i + 1), values[i].second, srs);
    checked_model_step(t.db, s.get());
}

/// "simulation_id = ?1 AND (kind) = ?2 AND (id) = ?3" and the key columns from ?4.
std::string objectWhere(const TableReader& r, bool keyed) {
    std::string where = std::string("simulation_id = ?1 AND (") + r.spec->kind_expr +
                        ") = ?2 AND (" + r.spec->id_expr + ") = ?3";
    if (keyed)
        for (std::size_t k = 0; k < r.key.size(); ++k)
            where += " AND \"" + r.key[k] + "\" = ?" + std::to_string(4 + k);
    return where;
}

void bindObject(sqlite3_stmt* s, int first, const std::string& partition, const std::string& kind,
                const std::string& id, const std::vector<std::string>& key) {
    bind_text(s, first, partition);
    bind_text(s, first + 1, kind);
    bind_text(s, first + 2, id);
    for (std::size_t k = 0; k < key.size(); ++k)
        bind_text(s, first + 3 + static_cast<int>(k), key[k]);
}

void deleteRows(Target& t, const TableReader& r, const std::string& kind, const std::string& id,
                const std::vector<std::string>* key) {
    const std::string table = r.spec->table;
    if (std::string(r.spec->source) != table) {
        // A list read through a query: the input-file references are rows of their own table;
        // the order of the rules is a column of the rules.
        if (table == "external_input_refs") {
            auto s = prepare(t.db, "DELETE FROM external_input_refs WHERE simulation_id = ?1 AND "
                                   "ref_key = ?2");
            bind_text(s.get(), 1, t.partition);
            bind_text(s.get(), 2, id);
            checked_model_step(t.db, s.get());
        }
        return;
    }
    auto s = prepare(t.db, "DELETE FROM \"" + table + "\" WHERE " + objectWhere(r, key != nullptr));
    // The parameters after ?3 are numbered from ?4 whatever the binding order.
    bindObject(s.get(), 1, t.partition, kind, id, key ? *key : std::vector<std::string>{});
    checked_model_step(t.db, s.get());
}

void deleteObject(Target& t, const std::string& kind, const std::string& id) {
    for (auto* r : t.readersFor(kind))
        deleteRows(t, *r, kind, id, nullptr);
}

void insertObject(Target& t, const std::string& kind, const std::string& id,
                  const std::map<std::string, PatchRows>& object) {
    for (auto* r : t.readersFor(kind)) {
        const bool ordered = std::string(r->spec->compare) == "ordered";
        const auto found = object.find(std::string(r->spec->table) + (ordered ? "#list" : ""));
        // A list read through a query is written as its own table's rows; the input-file
        // references are the one such table an object adds.
        const bool own_table = std::string(r->spec->source) == r->spec->table ||
                               std::string(r->spec->table) == "external_input_refs";
        if (found == object.end() || !own_table)
            continue;
        const PatchRows& p = found->second;
        if (ordered) {
            for (std::size_t i = 0; i < p.tuples.size(); ++i) {
                std::vector<std::pair<std::string, PatchValue>> fields;
                for (std::size_t c = 0; c < p.columns.size() && c < p.tuples[i].size(); ++c)
                    fields.emplace_back(p.columns[c], p.tuples[i][c]);
                insertRow(t, *r, id, std::move(fields), {}, static_cast<int>(i));
            }
        } else {
            for (std::size_t i = 0; i < p.rows.size(); ++i)
                insertRow(t, *r, id, p.rows[i], p.geoms[i], -1);
        }
    }
}

void updateValue(Target& t, const TableReader& r, const std::string& kind, const std::string& id,
                 const std::vector<std::string>& key, std::string column, PatchValue value) {
    const std::string table = r.spec->table;
    if (table == "external_input_refs") {
        if (column == "file_name") {
            column = "file_index";
            value = fileIndex(t, value.text);
        }
        auto s = prepare(t.db, "UPDATE external_input_refs SET \"" + column +
                                   "\" = ?3 WHERE simulation_id = ?1 AND ref_key = ?2");
        bind_text(s.get(), 1, t.partition);
        bind_text(s.get(), 2, id);
        bindValue(s.get(), 3, value, 0);
        checked_model_step(t.db, s.get());
        return;
    }
    const int value_at = 4 + static_cast<int>(r.key.size());
    auto s = prepare(t.db, "UPDATE \"" + table + "\" SET \"" + column + "\" = ?" +
                               std::to_string(value_at) + " WHERE " + objectWhere(r, true));
    bindObject(s.get(), 1, t.partition, kind, id, key);
    bindValue(s.get(), value_at, value, t.srs.count(table) ? t.srs.at(table) : 0);
    checked_model_step(t.db, s.get());
}

void replaceList(Target& t, const TableReader& r, const std::string& kind, const std::string& id,
                 const std::vector<std::string>& columns,
                 const std::vector<std::vector<PatchValue>>& tuples) {
    if (std::string(r.spec->source) != r.spec->table) {
        // The order of the rules: each rule's ordinal is its position in the list.
        if (std::string(r.spec->table) == "control_rules") {
            auto s = prepare(t.db, "UPDATE control_rules SET ordinal = ?2 WHERE simulation_id = "
                                   "?1 AND scn_rule_name(rule_text) = ?3");
            for (std::size_t i = 0; i < tuples.size(); ++i) {
                sqlite3_reset(s.get());
                bind_text(s.get(), 1, t.partition);
                sqlite3_bind_int64(s.get(), 2, static_cast<sqlite3_int64>(i));
                bindValue(s.get(), 3, tuples[i].empty() ? PatchValue{} : tuples[i][0], 0);
                checked_model_step(t.db, s.get());
            }
        }
        return;
    }
    deleteRows(t, r, kind, id, nullptr);
    for (std::size_t i = 0; i < tuples.size(); ++i) {
        std::vector<std::pair<std::string, PatchValue>> fields;
        for (std::size_t c = 0; c < columns.size() && c < tuples[i].size(); ++c)
            fields.emplace_back(columns[c], tuples[i][c]);
        insertRow(t, r, id, std::move(fields), {}, static_cast<int>(i));
    }
}

/// Give an object a new ID: its own rows and every reference to it.
void renameObject(Target& t, const std::string& kind, const std::string& from,
                  const std::string& to) {
    for (auto* r : t.readersFor(kind)) {
        if (std::string(r->spec->source) != r->spec->table)
            continue;
        std::string column;
        if (isIdentifier(r->spec->id_expr))
            column = r->spec->id_expr;
        else if (std::string(r->spec->table) == "model_properties")
            column = "object_id";
        else
            continue;
        auto s = prepare(t.db, "UPDATE \"" + std::string(r->spec->table) + "\" SET \"" + column +
                                   "\" = ?4 WHERE " + objectWhere(*r, false));
        bindObject(s.get(), 1, t.partition, kind, from, {});
        bind_text(s.get(), 4, to);
        checked_model_step(t.db, s.get());
    }
    for (const auto& ref : references()) {
        if (kind != ref.kind || !t.hasColumn(ref.table, ref.column))
            continue;
        std::string sql = std::string("UPDATE \"") + ref.table + "\" SET \"" + ref.column +
                          "\" = ?3 WHERE simulation_id = ?1 AND \"" + ref.column + "\" = ?2";
        if (*ref.where)
            sql += std::string(" AND (") + ref.where + ")";
        auto s = prepare(t.db, sql);
        bind_text(s.get(), 1, t.partition);
        bind_text(s.get(), 2, from);
        bind_text(s.get(), 3, to);
        checked_model_step(t.db, s.get());
    }
}

// ---- Text sections --------------------------------------------------------------------------

/// A text table's `sections` text in order: what comes before the first header, then each
/// section's name and body.
struct SectionText {
    struct Section {
        std::string name, header, body; ///< The header line as written, without its line end.
    };
    bool has_row = false;
    std::string prefix;
    std::vector<Section> sections;

    std::string text() const {
        std::string out = prefix;
        for (const auto& s : sections)
            out += s.header + "\n" + s.body;
        return out;
    }
};

SectionText readSections(sqlite3* db, const std::string& partition, const std::string& table) {
    SectionText out;
    auto s = prepare(db, "SELECT sections FROM \"" + table + "\" WHERE simulation_id = ?1");
    bind_text(s.get(), 1, partition);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return out;
    out.has_row = true;
    std::istringstream in(textOf(s.get(), 0));
    std::string line;
    bool started = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.front() == '[') {
            out.sections.push_back({line.substr(1, line.find(']') - 1), line, {}});
            started = true;
        } else if (started) {
            out.sections.back().body += line + "\n";
        } else {
            out.prefix += line + "\n";
        }
    }
    return out;
}

/// Set one section's body; std::nullopt removes the section.
void writeSection(Target& t, const std::string& table, const std::string& name,
                  const std::optional<std::string>& body) {
    SectionText text = readSections(t.db, t.partition, table);
    auto found = std::find_if(text.sections.begin(), text.sections.end(),
                              [&](const auto& s) { return s.name == name; });
    if (!body) {
        if (found != text.sections.end())
            text.sections.erase(found);
    } else if (found != text.sections.end()) {
        found->body = *body;
    } else {
        text.sections.push_back({name, "[" + name + "]", *body});
    }
    // A new row of the supplement says which version of its format the text is in.
    const bool versioned = t.hasColumn(table, "version");
    auto s = prepare(
        t.db, text.has_row ? "UPDATE \"" + table + "\" SET sections = ?2 WHERE simulation_id = ?1"
              : versioned
                  ? "INSERT INTO \"" + table +
                        "\" (simulation_id, sections, version) VALUES (?1, "
                        "?2, ?3)"
                  : "INSERT INTO \"" + table + "\" (simulation_id, sections) VALUES (?1, ?2)");
    bind_text(s.get(), 1, t.partition);
    bind_text(s.get(), 2, text.text());
    if (!text.has_row && versioned)
        sqlite3_bind_int(s.get(), 3, gpkg::kModelSupplementVersion);
    checked_model_step(t.db, s.get());
}

} // namespace

// ---- Classifying ----------------------------------------------------------------------------

namespace {

/// What writing one change does. Called in write order with nullptr for the patch's value, or
/// with the value a person gave.
struct Writer {
    std::function<void(const PatchValue*)> write;
    bool can_take = false;  ///< A conflict can take the patch's value.
    bool can_value = false; ///< A conflict can take a value a person gives.
    PatchValue like;        ///< The value a given one replaces, for its type.
};

/// What matching by location found for one block.
struct BlockMatch {
    double distance = -1; ///< From the patch's location to the target object's; -1 unmeasured.
    std::string conflict; ///< Why the block is one conflict: candidates to choose from.
    std::vector<MatchCandidate> candidates; ///< An ambiguous match's, for the report.
};

/// A patch checked against the working copy.
struct Plan {
    std::unique_ptr<Target> target;
    Patch patch;
    ApplyReport report;
    std::vector<Writer> writers;     ///< One per report item.
    std::vector<BlockMatch> matches; ///< One per block.
    bool three_way = false;          ///< The patch's from state is the common ancestor.
    std::string theirs; ///< Three-way: the partition of the patch's to state, or empty.
};

/// Write order of the kinds: what other objects refer to comes first.
int priority(const std::string& kind) {
    static const std::map<std::string, int> order = {
        {"option", 0},   {"curve", 1},   {"timeseries", 1},   {"pattern", 1},
        {"transect", 1}, {"street", 1},  {"input_file", 1},   {"pollutant", 2},
        {"landuse", 2},  {"lid", 2},     {"hydrograph", 2},   {"snowpack", 2},
        {"inlet", 2},    {"climate", 2}, {"adjustment", 2},   {"gage", 3},
        {"node", 4},     {"link", 5},    {"subcatchment", 5}, {"input_ref", 6},
        {"rule", 6},     {"section", 6}, {"property", 7},     {"hotstart", 7},
        {"interface", 7}};
    const auto found = order.find(kind);
    return found == order.end() ? 6 : found->second;
}

/// The order blocks are written in: renames, adds and edits with the kinds others refer to
/// first, then removes with the referring kinds first.
std::vector<int> blockOrder(const Patch& patch) {
    std::vector<int> keep, gone;
    for (int i = 0; i < static_cast<int>(patch.blocks.size()); ++i)
        (patch.blocks[i].change == "remove" ? gone : keep).push_back(i);
    auto rank = [&](int i) {
        const std::string& c = patch.blocks[i].change;
        return std::make_pair(priority(patch.blocks[i].kind), c == "rename" ? 0
                                                              : c == "add"  ? 1
                                                                            : 2);
    };
    std::stable_sort(keep.begin(), keep.end(), [&](int a, int b) { return rank(a) < rank(b); });
    std::stable_sort(gone.begin(), gone.end(), [&](int a, int b) {
        return priority(patch.blocks[a].kind) > priority(patch.blocks[b].kind);
    });
    keep.insert(keep.end(), gone.begin(), gone.end());
    return keep;
}

/// True when this engine knows the schema a patch was made with: the same or an older one.
bool schemaKnown(const std::string& schema) {
    auto parts = [](const std::string& v) {
        std::array<int, 3> out{0, 0, 0};
        std::sscanf(v.c_str(), "%d.%d.%d", &out[0], &out[1], &out[2]);
        return out;
    };
    return parts(schema) <= parts(gpkg::kSchemaVersion);
}

/// A long text as the report shows it: its first line and how many lines it has.
std::string brief(const std::string& text) {
    const auto eol = text.find('\n');
    if (eol == std::string::npos || eol + 1 == text.size())
        return text.substr(0, eol);
    return text.substr(0, eol) + " ... (" +
           std::to_string(std::count(text.begin(), text.end(), '\n')) + " lines)";
}

std::string rowsText(std::size_t n) {
    return std::to_string(n) + (n == 1 ? " row" : " rows");
}

/// A row key as the target stores it: a referenced ID through the matches and the ID map.
std::vector<std::string> localKey(const Target& t, const TableReader& r,
                                  const std::vector<std::string>& key) {
    std::vector<std::string> out = key;
    for (std::size_t k = 0; k < out.size() && k < r.key.size(); ++k)
        out[k] = t.mappedReference(r.spec->table, r.key[k], out[k]);
    return out;
}

/// True when a patch can rename objects of this kind: their ID is a column of their own table.
bool renamable(Target& t, const std::string& kind) {
    for (auto* r : t.readersFor(kind))
        if (literalKind(*r->spec) == kind && std::string(r->spec->source) == r->spec->table &&
            isIdentifier(r->spec->id_expr))
            return true;
    return false;
}

/// Grow an extent by the geometry of an object's rows in the target.
void growByRows(ApplyItem& extent, const ObjectRows& rows) {
    for (const auto& [reader, r] : rows)
        for (const auto& g : r.geoms)
            if (g.type == PatchValue::Type::Geometry)
                growExtent(extent, g.text);
}

/// Classify the changes of one block of a model object.
void classifyObject(Plan& p, int bi) {
    Target& t = *p.target;
    Target* tp = &t;
    const PatchBlock& b = p.patch.blocks[bi];
    const std::string kind = b.kind;
    const std::string id = t.mapped(kind, b.id);
    const std::size_t first = p.report.items.size();
    // The ID the target's object was found by; empty when the target has no such object.
    std::string found_by;
    ApplyItem extent;
    for (const auto& line : b.lines) {
        if (line.kind == PatchLine::Kind::Geometry)
            growExtent(extent, line.new_value.text);
        if (line.kind == PatchLine::Kind::Value && line.column == "geom") {
            growExtent(extent, line.old_value.text);
            growExtent(extent, line.new_value.text);
        }
    }
    auto start = [&](const std::string& table, const std::string& column, const std::string& at) {
        ApplyItem it;
        it.block = bi;
        it.kind = kind;
        it.id = b.id;
        it.target_id = at;
        it.change = b.change;
        it.table = table;
        it.column = column;
        return it;
    };
    auto push = [&](ApplyItem it, const char* status, const std::string& reason, Writer w) {
        it.status = status;
        it.reason = reason;
        p.report.items.push_back(std::move(it));
        p.writers.push_back(std::move(w));
    };
    auto finish = [&] {
        for (std::size_t i = first; i < p.report.items.size(); ++i) {
            ApplyItem& it = p.report.items[i];
            it.has_extent = extent.has_extent;
            it.min_x = extent.min_x, it.min_y = extent.min_y;
            it.max_x = extent.max_x, it.max_y = extent.max_y;
            it.matched_by = found_by.empty() ? std::string() : t.how(kind, found_by);
            it.match_distance = p.matches[bi].distance;
        }
    };

    // Matching by location found several candidates, or a node to add near one: one conflict.
    // Take adds the node all the same; nothing picks a candidate.
    if (!p.matches[bi].conflict.empty()) {
        ApplyItem it = start({}, {}, id);
        if (b.change == "add" || b.change == "remove")
            it.patch = b.change;
        Writer w;
        if (b.change == "add") {
            auto object =
                std::make_shared<const std::map<std::string, PatchRows>>(patchObject(t, b, false));
            w.can_take = true;
            w.write = [tp, kind, id, object](const PatchValue*) {
                insertObject(*tp, kind, id, *object);
            };
        }
        it.candidates = p.matches[bi].candidates;
        push(std::move(it), "conflict", p.matches[bi].conflict, std::move(w));
        finish();
        return;
    }

    // An added or removed object is one change.
    if (b.change == "add" || b.change == "remove") {
        const bool adding = b.change == "add";
        auto object =
            std::make_shared<const std::map<std::string, PatchRows>>(patchObject(t, b, !adding));
        const ObjectRows have = readObject(t, kind, id);
        if (!have.empty())
            found_by = b.id;
        growByRows(extent, have);
        const bool same = !have.empty() && sameObject(t, kind, have, *object);
        ApplyItem it = start({}, {}, id);
        it.patch = b.change;
        it.target = have.empty() ? "" : same ? "the same object" : "a different object";
        auto insert = [tp, kind, id, object](const PatchValue*) {
            insertObject(*tp, kind, id, *object);
        };
        auto erase = [tp, kind, id](const PatchValue*) { deleteObject(*tp, kind, id); };
        Writer w;
        if (adding && have.empty()) {
            w.write = insert;
            push(std::move(it), "clean", {}, std::move(w));
        } else if (adding && same) {
            push(std::move(it), "already", {}, std::move(w));
        } else if (adding) {
            // Take replaces the model's object; in three-way mode a value is a new ID for the
            // patch's object, so that both are kept.
            w.can_take = true;
            w.can_value = p.three_way;
            w.like = PatchValue{PatchValue::Type::Text, id};
            w.write = [insert, erase, tp, kind, object](const PatchValue* v) {
                if (v) {
                    insertObject(*tp, kind, v->text, *object);
                    return;
                }
                erase(v);
                insert(v);
            };
            push(std::move(it), "conflict", "the ID is used by a different object", std::move(w));
        } else if (have.empty()) {
            push(std::move(it), "already", {}, std::move(w));
        } else {
            w.write = erase;
            w.can_take = !same;
            push(std::move(it), same ? "clean" : "conflict", same ? "" : "the object was edited",
                 std::move(w));
        }
        finish();
        return;
    }

    // Three-way: an object the model removed and the patch changes is one conflict. Keep leaves
    // it removed; take writes the patch's to state of the whole object.
    if (p.three_way) {
        const std::string theirs_id = b.change == "rename" ? b.new_id : b.id;
        const std::string to = t.mapped(kind, theirs_id);
        if (readObject(t, kind, id).empty() && readObject(t, kind, to).empty()) {
            ApplyItem it = start({}, {}, id);
            it.patch = b.change;
            Writer w;
            if (!p.theirs.empty()) {
                auto object = std::make_shared<const std::map<std::string, PatchRows>>(
                    partitionObject(t, p.theirs, kind, theirs_id));
                if (!object->empty()) {
                    w.can_take = true;
                    w.write = [tp, kind, to, object](const PatchValue*) {
                        insertObject(*tp, kind, to, *object);
                    };
                }
            }
            push(std::move(it), "conflict", "the model removed the object, which the patch changes",
                 std::move(w));
            finish();
            return;
        }
    }

    // A rename comes first; the block's values are then written under the ID the object has.
    auto live = std::make_shared<std::string>(id);
    std::string at = id;
    if (b.change == "rename") {
        const std::string to = t.mapped(kind, b.new_id);
        const ObjectRows old_rows = readObject(t, kind, id), new_rows = readObject(t, kind, to);
        growByRows(extent, old_rows);
        growByRows(extent, new_rows);
        const bool has_old = !old_rows.empty(), has_new = !new_rows.empty();
        ApplyItem it = start({}, "id", id);
        it.expected = id;
        it.patch = to;
        it.target = has_old && has_new ? id + " and " + to : has_old ? id : has_new ? to : "";
        Writer w;
        if (!renamable(t, kind)) {
            push(std::move(it), "skip", "a patch does not rename objects of this kind",
                 std::move(w));
        } else if (has_old && !has_new) {
            w.write = [tp, kind, id, to, live](const PatchValue*) {
                renameObject(*tp, kind, id, to);
                *live = to;
            };
            push(std::move(it), "clean", {}, std::move(w));
        } else if (has_new && !has_old) {
            push(std::move(it), "already", {}, std::move(w));
        } else {
            push(std::move(it), "conflict",
                 has_old ? "both IDs are in use" : "the object is missing", std::move(w));
        }
        if (has_new && !has_old)
            at = to;
        *live = at;
    }

    const ObjectRows have = readObject(t, kind, at);
    if (!have.empty())
        found_by = at == id ? b.id : b.new_id;
    growByRows(extent, have);
    // The cross-section shape the patch's sizes are measured for, before and after.
    std::string shape_old, shape_new;
    if (TableReader* links = t.reader("links", false)) {
        const auto found = have.find(links);
        if (found != have.end() && !found->second.values.empty())
            shape_old = displayOf(cell(*links, found->second, 0, "xsect_shape"));
    }
    for (const auto& line : b.lines)
        if (line.kind == PatchLine::Kind::Value && line.table == "links" &&
            line.column == "xsect_shape") {
            shape_old = line.old_value.text;
            shape_new = line.new_value.text;
        }
    if (shape_new.empty())
        shape_new = shape_old;

    for (std::size_t li = 0; li < b.lines.size(); ++li) {
        const PatchLine& line = b.lines[li];
        Writer w;
        if (line.kind == PatchLine::Kind::Value) {
            ApplyItem it = start(line.table, line.column, at);
            it.key = joined(line.key);
            it.expected = shown(line.old_value);
            it.patch = shown(line.new_value);
            TableReader* r = t.reader(line.table, false);
            const bool geom = line.column == "geom";
            if (!r || (!geom && !t.hasColumn(line.table, line.column))) {
                push(std::move(it), "skip",
                     "the model has no column " + line.table + "." + line.column, std::move(w));
                continue;
            }
            if (geom && t.skip_geometry) {
                push(std::move(it), "skip", "the patch's CRS is not the model's", std::move(w));
                continue;
            }
            if (have.empty()) {
                push(std::move(it), "conflict", "the object is missing", std::move(w));
                continue;
            }
            const std::vector<std::string> key = localKey(t, *r, line.key);
            const auto rows = have.find(r);
            const auto row = rows == have.end() ? std::nullopt : findRow(*r, rows->second, key);
            if (!row) {
                push(std::move(it), "conflict", "the row is missing", std::move(w));
                continue;
            }
            const PatchValue current = cell(*r, rows->second, *row, line.column);
            const PatchValue older = t.local(line.table, line.column, line.old_value, shape_old);
            const PatchValue newer = t.local(line.table, line.column, line.new_value, shape_new);
            const char* null_default = nullDefault(*r, line.column);
            it.target = shown(current);
            it.expected = shown(older);
            it.patch = shown(newer);
            const std::string column = line.column;
            w.like = current;
            w.write = [tp, r, kind, live, key, column, newer](const PatchValue* v) {
                updateValue(*tp, *r, kind, *live, key, column, v ? *v : newer);
            };
            // Three-way: a text both sides changed (a rule) is merged line by line.
            const bool text = p.three_way && std::string(r->spec->compare) == "text" &&
                              current.type == PatchValue::Type::Text &&
                              older.type == PatchValue::Type::Text &&
                              newer.type == PatchValue::Type::Text;
            std::optional<std::string> merged;
            auto same = [&](const PatchValue& a, const PatchValue& c) {
                return geom ? t.sameGeometry(a, c) : sameValue(a, c, null_default, t.convert_units);
            };
            if (same(current, older)) {
                push(std::move(it), "clean", {}, std::move(w));
            } else if (same(current, newer)) {
                push(std::move(it), "already", {}, std::move(w));
            } else if (text && (merged = mergeLines(older.text, current.text, newer.text))) {
                const PatchValue combined{PatchValue::Type::Text, *merged};
                w.write = [tp, r, kind, live, key, column, combined](const PatchValue* v) {
                    updateValue(*tp, *r, kind, *live, key, column, v ? *v : combined);
                };
                push(std::move(it), "clean", "merged by line", std::move(w));
            } else {
                w.can_take = true;
                w.can_value = !geom;
                push(std::move(it), "conflict",
                     text ? "both sides changed the same lines" : "the model holds another value",
                     std::move(w));
            }
        } else if (line.kind == PatchLine::Kind::AddedRow ||
                   line.kind == PatchLine::Kind::RemovedRow) {
            const bool adding = line.kind == PatchLine::Kind::AddedRow;
            ApplyItem it = start(line.table, "row", at);
            it.patch = adding ? "added" : "removed";
            TableReader* r = t.reader(line.table, false);
            if (!r) {
                push(std::move(it), "skip", "the model has no table " + line.table, std::move(w));
                continue;
            }
            auto fields = line.fields;
            localize(t, line.table, fields);
            PatchValue geom;
            if (li + 1 < b.lines.size() && b.lines[li + 1].kind == PatchLine::Kind::Geometry)
                geom = t.local(line.table, "geom", b.lines[li + 1].new_value, {});
            std::vector<std::string> key;
            for (const auto& k : r->key) {
                PatchValue v;
                for (const auto& [name, value] : fields)
                    if (name == k)
                        v = value;
                key.push_back(displayOf(v));
            }
            it.key = joined(key);
            const auto rows = have.find(r);
            const auto row = rows == have.end() ? std::nullopt : findRow(*r, rows->second, key);
            const bool same = row && sameRow(t, *r, rows->second, *row, fields, geom);
            it.target = !row ? "" : same ? "the same row" : "another row";
            auto put = [tp, r, live, fields, geom](const PatchValue*) {
                insertRow(*tp, *r, *live, fields, geom, -1);
            };
            auto drop = [tp, r, kind, live, key](const PatchValue*) {
                deleteRows(*tp, *r, kind, *live, &key);
            };
            if (adding && have.empty()) {
                w.can_take = true;
                w.write = put;
                push(std::move(it), "conflict", "the object is missing", std::move(w));
            } else if (adding && !row) {
                w.write = put;
                push(std::move(it), "clean", {}, std::move(w));
            } else if (adding && same) {
                push(std::move(it), "already", {}, std::move(w));
            } else if (adding) {
                w.can_take = true;
                w.write = [put, drop](const PatchValue* v) {
                    drop(v);
                    put(v);
                };
                push(std::move(it), "conflict", "a row with this key holds other values",
                     std::move(w));
            } else if (!row) {
                push(std::move(it), "already", {}, std::move(w));
            } else {
                w.write = drop;
                w.can_take = !same;
                push(std::move(it), same ? "clean" : "conflict", same ? "" : "the row was edited",
                     std::move(w));
            }
        } else if (line.kind == PatchLine::Kind::Columns) {
            const PatchLine* before = nullptr;
            const PatchLine* after = nullptr;
            for (std::size_t k = li + 1; k < b.lines.size() && k <= li + 2; ++k) {
                if (b.lines[k].kind == PatchLine::Kind::OldList)
                    before = &b.lines[k];
                else if (b.lines[k].kind == PatchLine::Kind::NewList)
                    after = &b.lines[k];
                else
                    break;
            }
            ApplyItem it = start(line.table, "rows", at);
            TableReader* r = t.reader(line.table, true);
            if (!r) {
                push(std::move(it), "skip", "the model has no table " + line.table, std::move(w));
                continue;
            }
            auto localList = [&](const PatchLine* l) {
                std::vector<std::vector<PatchValue>> out;
                if (l)
                    for (auto tuple : l->tuples) {
                        for (std::size_t c = 0; c < tuple.size() && c < line.columns.size(); ++c)
                            tuple[c] = t.local(line.table, line.columns[c], tuple[c], {});
                        out.push_back(std::move(tuple));
                    }
                return out;
            };
            const auto older = localList(before), newer = localList(after);
            const auto rows = have.find(r);
            const auto current = rows == have.end() ? std::vector<std::vector<PatchValue>>{}
                                                    : listOf(*r, rows->second, line.columns);
            it.expected = rowsText(older.size());
            it.patch = rowsText(newer.size());
            it.target = rowsText(current.size());
            const std::vector<std::string> columns = line.columns;
            w.write = [tp, r, kind, live, columns, newer](const PatchValue*) {
                replaceList(*tp, *r, kind, *live, columns, newer);
            };
            if (sameList(t, *r, current, older, columns)) {
                push(std::move(it), "clean", {}, std::move(w));
            } else if (sameList(t, *r, current, newer, columns)) {
                push(std::move(it), "already", {}, std::move(w));
            } else {
                w.can_take = true;
                push(std::move(it), "conflict", "the list was edited", std::move(w));
            }
        }
    }
    finish();
}

/// Classify the changes of one block of a text section.
void classifySection(Plan& p, int bi) {
    Target& t = *p.target;
    Target* tp = &t;
    const PatchBlock& b = p.patch.blocks[bi];
    const std::string name = b.id;
    for (const auto& line : b.lines) {
        if (line.kind != PatchLine::Kind::Value && line.kind != PatchLine::Kind::Row)
            continue;
        ApplyItem it;
        it.block = bi;
        it.kind = b.kind;
        it.id = it.target_id = name;
        it.change = b.change;
        it.table = line.table;
        it.column = "sections";
        Writer w;
        bool found_any = false;
        auto push = [&](const char* status, const std::string& reason) {
            it.status = status;
            it.reason = reason;
            it.matched_by = found_any ? "id" : "";
            p.report.items.push_back(std::move(it));
            p.writers.push_back(std::move(w));
        };
        if (name.empty()) {
            push("skip", "the text before the first section is not applied");
            continue;
        }
        if (!t.tables.count(line.table)) {
            push("skip", "the model has no table " + line.table);
            continue;
        }
        const auto have = readTextTable(t.db, line.table, t.partition);
        const auto found = have.find(name);
        const bool present = found != have.end();
        found_any = present;
        const std::string current = present ? found->second : std::string();
        const std::string table = line.table;
        it.target = present ? brief(current) : "";
        if (line.kind == PatchLine::Kind::Value) {
            const std::string older = line.old_value.text, newer = line.new_value.text;
            it.expected = brief(older);
            it.patch = brief(newer);
            w.like = PatchValue{PatchValue::Type::Text, current};
            w.write = [tp, table, name, newer](const PatchValue* v) {
                writeSection(*tp, table, name, v ? v->text : newer);
            };
            std::optional<std::string> merged;
            if (present && current == older) {
                push("clean", {});
            } else if (present && current == newer) {
                push("already", {});
            } else if (present && p.three_way && (merged = mergeLines(older, current, newer))) {
                const std::string combined = *merged;
                w.write = [tp, table, name, combined](const PatchValue* v) {
                    writeSection(*tp, table, name, v ? v->text : combined);
                };
                push("clean", "merged by line");
            } else {
                w.can_take = w.can_value = true;
                push("conflict", !present      ? "the section is missing"
                                 : p.three_way ? "both sides changed the same lines"
                                               : "the section holds other text");
            }
            continue;
        }
        // A whole section: added unless the block removes it.
        const bool adding = b.change != "remove";
        const std::string body =
            line.fields.empty() ? std::string() : line.fields.front().second.text;
        it.patch = adding ? brief(body) : "removed";
        if (adding) {
            w.write = [tp, table, name, body](const PatchValue*) {
                writeSection(*tp, table, name, body);
            };
            if (!present) {
                push("clean", {});
            } else if (current == body) {
                push("already", {});
            } else {
                w.can_take = true;
                push("conflict", "the section holds other text");
            }
        } else {
            it.expected = brief(body);
            w.write = [tp, table, name](const PatchValue*) {
                writeSection(*tp, table, name, std::nullopt);
            };
            if (!present) {
                push("already", {});
            } else if (current == body) {
                push("clean", {});
            } else {
                w.can_take = true;
                push("conflict", "the section was edited");
            }
        }
    }
}

void tally(ApplyReport& r) {
    r.clean = r.already = r.conflicts = r.skipped = 0;
    for (const auto& it : r.items) {
        if (it.status == "clean")
            ++r.clean;
        else if (it.status == "already")
            ++r.already;
        else if (it.status == "conflict")
            ++r.conflicts;
        else
            ++r.skipped;
    }
}

// ---- Matching by location -------------------------------------------------------------------

/// Every node of the target, with its point when it has one.
std::map<std::string, std::optional<Point>> targetNodes(Target& t) {
    std::map<std::string, std::optional<Point>> out;
    if (!t.tables.count("nodes"))
        return out;
    auto s = prepare(t.db, "SELECT node_id, geom FROM nodes WHERE simulation_id = ?1");
    bind_text(s.get(), 1, heldBy(t.db, t.partition, "nodes"));
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        std::optional<Point> at;
        if (const void* blob = sqlite3_column_blob(s.get(), 1)) {
            const auto wkt = codec::gpkgToWkt(
                std::string_view(static_cast<const char*>(blob),
                                 static_cast<std::size_t>(sqlite3_column_bytes(s.get(), 1))));
            const std::vector<Point> points = wkt ? coordinates(*wkt) : std::vector<Point>{};
            if (!points.empty())
                at = points.front();
        }
        out.emplace(textOf(s.get(), 0), at);
    }
    return out;
}

/// Every link of the target, with its end nodes.
std::map<std::string, std::pair<std::string, std::string>> targetLinks(Target& t) {
    std::map<std::string, std::pair<std::string, std::string>> out;
    if (!t.tables.count("links"))
        return out;
    auto s =
        prepare(t.db, "SELECT link_id, from_node, to_node FROM links WHERE simulation_id = ?1");
    bind_text(s.get(), 1, heldBy(t.db, t.partition, "links"));
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out.emplace(textOf(s.get(), 0), std::make_pair(textOf(s.get(), 1), textOf(s.get(), 2)));
    return out;
}

/// A value of a block: the field of its row in @p table, else the old value of its change to
/// @p column; empty when the block has neither.
std::string blockField(const PatchBlock& b, const std::string& table, const std::string& column) {
    for (const auto& line : b.lines) {
        if (line.kind == PatchLine::Kind::Row && line.table == table)
            return fieldText(line.fields, column);
        if (line.kind == PatchLine::Kind::Value && line.table == table && line.column == column)
            return line.old_value.text;
    }
    return {};
}

/// A node's or link's location in a block: the geometry the block carries (an add's or a
/// remove's row, a move's old value), else its `# at` comment; empty when it has none. A `# at`
/// comment that is not a point or a line string is a warning, and stays a comment.
std::vector<Point> blockLocation(const PatchBlock& b, std::vector<std::string>& warnings) {
    const std::string table = b.kind == "node" ? "nodes" : "links";
    for (std::size_t i = 0; i < b.lines.size(); ++i) {
        const PatchLine& line = b.lines[i];
        if (line.kind == PatchLine::Kind::Value && line.table == table && line.column == "geom")
            return vertices(line.old_value.text);
        if (line.kind == PatchLine::Kind::Row && line.table == table && i + 1 < b.lines.size() &&
            b.lines[i + 1].kind == PatchLine::Kind::Geometry)
            return vertices(b.lines[i + 1].new_value.text);
    }
    for (const auto& comment : b.comments) {
        if (comment.rfind(kAtComment, 0) != 0)
            continue;
        std::vector<Point> at = vertices(comment.substr(kAtComment.size()));
        if (!at.empty())
            return at;
        warnings.push_back(b.kind + " " + b.id + ": the comment \"# " + comment +
                           "\" is not a location; it is kept as a comment.");
    }
    return {};
}

/// Candidates within the tolerance: distance and target ID, nearest first.
using Candidates = std::vector<std::pair<double, std::string>>;

std::string listed(const Candidates& c) {
    std::string out;
    for (const auto& [d, id] : c)
        out += (out.empty() ? "" : ", ") + id + " (" + approx(d) + " away)";
    return out;
}

/// Match by location the nodes and links the ID and the map do not find (see the file comment
/// of ScenarioApply.hpp). Each match goes in the target's located map; a block whose candidates
/// cannot be told apart, or a node added near a target node, gets a conflict.
void matchByLocation(Plan& p) {
    Target& t = *p.target;
    const double tol = t.tolerance;
    const auto& blocks = p.patch.blocks;
    const auto nodes = targetNodes(t);
    const auto links = targetLinks(t);
    std::vector<std::vector<Point>> where(blocks.size());
    std::set<std::string> node_blocks, added_nodes;
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
        const PatchBlock& b = blocks[bi];
        if (b.kind != "node" && b.kind != "link")
            continue;
        where[bi] = blockLocation(b, p.report.warnings);
        if (b.kind == "node") {
            node_blocks.insert(b.id);
            if (b.change == "add")
                added_nodes.insert(b.id);
        }
    }
    auto nearNodes = [&](const Point& at, const std::set<std::string>& skip) {
        Candidates out;
        for (const auto& [id, point] : nodes)
            if (point && !skip.count(id))
                if (const double d = distance(at, *point); d <= tol)
                    out.emplace_back(d, id);
        std::sort(out.begin(), out.end());
        return out;
    };
    // An ID or map match farther from the patch's location than the tolerance is a warning.
    auto measured = [&](std::size_t bi, const std::string& to, double d) {
        const PatchBlock& b = blocks[bi];
        p.matches[bi].distance = d;
        if (d > tol)
            p.report.warnings.push_back(
                b.kind + " " + b.id +
                (t.how(b.kind, b.id) == "map" ? " is matched through the ID map to " + to
                                              : " is matched by its ID") +
                ", which lies " + approx(d) + " from the patch's location (tolerance " +
                approx(tol) + ").");
    };
    // A match is a block's one candidate that no other block lists; else the block conflicts.
    auto choose = [&](const std::string& kind, const std::map<std::size_t, Candidates>& wanted) {
        std::map<std::string, std::vector<std::size_t>> claims;
        for (const auto& [bi, c] : wanted)
            for (const auto& candidate : c)
                claims[candidate.second].push_back(bi);
        for (const auto& [bi, c] : wanted) {
            if (c.empty())
                continue; // Missing, as without matching.
            const PatchBlock& b = blocks[bi];
            if (c.size() == 1 && claims[c.front().second].size() == 1) {
                t.located[{kind, b.id}] = c.front().second;
                p.matches[bi].distance = c.front().first;
                continue;
            }
            std::string rivals;
            for (const auto& candidate : c)
                for (const std::size_t other : claims[candidate.second])
                    if (other != bi && rivals.find(blocks[other].id) == std::string::npos)
                        rivals += (rivals.empty() ? "" : ", ") + blocks[other].id;
            p.matches[bi].conflict =
                "ambiguous match by location: " + listed(c) +
                (rivals.empty() ? std::string()
                                : "; the patch's " + kind + " " + rivals + " is as near");
            for (const auto& [d, target] : c)
                p.matches[bi].candidates.push_back({kind, b.id, target, d});
        }
    };

    // Nodes: the ID and the map first, then the free target nodes within the tolerance.
    std::set<std::string> taken;
    std::vector<std::size_t> unfound;
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
        const PatchBlock& b = blocks[bi];
        if (b.kind != "node")
            continue;
        const std::string id = t.mapped("node", b.id);
        if (const auto have = nodes.find(id); have != nodes.end()) {
            taken.insert(id);
            if (!where[bi].empty() && have->second)
                measured(bi, id, distance(where[bi].front(), *have->second));
            continue;
        }
        if (where[bi].empty() || (b.change == "rename" && nodes.count(t.mapped("node", b.new_id))))
            continue;
        if (b.change == "add") {
            const Candidates near = nearNodes(where[bi].front(), {});
            if (!near.empty())
                p.matches[bi].conflict = "the node may already exist as " + listed(near);
            continue;
        }
        unfound.push_back(bi);
    }
    std::map<std::size_t, Candidates> wanted;
    for (const std::size_t bi : unfound)
        wanted[bi] = nearNodes(where[bi].front(), taken);
    choose("node", wanted);

    // A link's end node: by ID or the map (or a node block's match), else the one target node
    // within the tolerance of the link's vertex, kept in @p near; several there are listed in
    // @p unsure (the first end that has several). A patch node no block names, found by a
    // vertex, is matched too, so that references to it follow.
    auto endNode = [&](const std::string& patch_node, const std::vector<Point>& line, bool first,
                       std::string& unsure, Candidates& near) -> std::string {
        if (!patch_node.empty())
            if (const std::string id = t.mapped("node", patch_node); nodes.count(id))
                return id;
        if (line.empty() || added_nodes.count(patch_node))
            return {};
        near = nearNodes(first ? line.front() : line.back(), {});
        if (near.size() > 1 && unsure.empty())
            unsure = std::string("the link's ") + (first ? "first" : "last") +
                     " vertex lies near " + listed(near);
        if (near.size() != 1)
            return {};
        if (!patch_node.empty() && !node_blocks.count(patch_node))
            t.located.emplace(std::make_pair(std::string("node"), patch_node), near.front().second);
        return near.front().second;
    };
    auto endsDistance = [&](const std::vector<Point>& line, const std::string& from,
                            const std::string& to) {
        const auto a = nodes.find(from), z = nodes.find(to);
        if (line.empty() || a == nodes.end() || z == nodes.end() || !a->second || !z->second)
            return -1.0;
        return std::max(distance(line.front(), *a->second), distance(line.back(), *z->second));
    };

    // The target nodes an end may be: the one found, else those near its vertex.
    auto endSet = [](const std::string& found, const Candidates& near) {
        std::set<std::string> out;
        if (!found.empty())
            out.insert(found);
        else
            for (const auto& candidate : near)
                out.insert(candidate.second);
        return out;
    };

    // Links: the ID and the map first, then the free target link that joins the end nodes.
    std::set<std::string> taken_links;
    std::map<std::size_t, std::pair<std::string, std::string>> ends;
    std::map<std::size_t, std::pair<std::set<std::string>, std::set<std::string>>> unsure_ends;
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
        const PatchBlock& b = blocks[bi];
        if (b.kind != "link")
            continue;
        std::string unsure;
        Candidates near_from, near_to;
        const std::string from_node = blockField(b, "links", "from_node");
        const std::string to_node = blockField(b, "links", "to_node");
        const std::string from = endNode(from_node, where[bi], true, unsure, near_from);
        const std::string to = endNode(to_node, where[bi], false, unsure, near_to);
        const std::string id = t.mapped("link", b.id);
        if (const auto have = links.find(id); have != links.end()) {
            taken_links.insert(id);
            if (const double d = endsDistance(where[bi], have->second.first, have->second.second);
                d >= 0)
                measured(bi, id, d);
            continue;
        }
        if (b.change == "rename" && links.count(t.mapped("link", b.new_id)))
            continue;
        // An end the location cannot decide is a conflict; an added link's too, as its
        // reference to that node could not follow. An added link's candidates are the nodes
        // near that end, which a map entry for the node it names picks; another link's are
        // the target links joining its ends' candidates, below.
        if (!unsure.empty()) {
            p.matches[bi].conflict = "ambiguous match by location: " + unsure;
            if (b.change == "add") {
                const bool first = near_from.size() > 1;
                const std::string& named = first ? from_node : to_node;
                if (!named.empty())
                    for (const auto& [d, target] : first ? near_from : near_to)
                        p.matches[bi].candidates.push_back({"node", named, target, d});
            } else {
                unsure_ends[bi] = {endSet(from, near_from), endSet(to, near_to)};
            }
        } else if (b.change != "add" && !from.empty() && !to.empty())
            ends[bi] = {from, to};
    }
    for (const auto& [bi, sets] : unsure_ends) {
        Candidates c;
        for (const auto& [id, link] : links)
            if (!taken_links.count(id) && sets.first.count(link.first) &&
                sets.second.count(link.second))
                c.emplace_back(std::max(0.0, endsDistance(where[bi], link.first, link.second)), id);
        std::sort(c.begin(), c.end());
        for (const auto& [d, target] : c)
            p.matches[bi].candidates.push_back({"link", blocks[bi].id, target, d});
    }
    std::map<std::size_t, Candidates> wanted_links;
    for (const auto& [bi, end] : ends) {
        Candidates& c = wanted_links[bi];
        for (const auto& [id, link] : links)
            if (!taken_links.count(id) && link == end)
                c.emplace_back(std::max(0.0, endsDistance(where[bi], end.first, end.second)), id);
    }
    choose("link", wanted_links);
    for (const auto& [bi, end] : ends)
        if (t.located.count({"link", blocks[bi].id}))
            p.matches[bi].distance = endsDistance(where[bi], end.first, end.second);
}

/// Write an ID map that reproduces the matches: the caller's map, then every match made by
/// location, one "kind,source,target" line each.
void writeIdMap(const std::string& path, const Target& t) {
    std::ofstream out(io::utf8_path(path), std::ios::binary | std::ios::trunc);
    if (!out)
        throw HistoryError(Error::Invalid, "cannot write the ID map " + path);
    out << "kind,source,target\n";
    for (const auto& [key, to] : t.id_map)
        out << key.first << ',' << key.second << ',' << to << '\n';
    if (!t.located.empty())
        out << "# matched by location within " << approx(t.tolerance) << '\n';
    for (const auto& [key, to] : t.located)
        out << key.first << ',' << key.second << ',' << to << '\n';
    if (!out)
        throw HistoryError(Error::Invalid, "cannot write the ID map " + path);
}

/// Read a patch and classify each of its changes against the working copy.
Plan makePlan(sqlite3* db, std::string_view text, const ApplyOptions& o,
              const std::string& partition = kWorkingCopy) {
    Plan p;
    try {
        p.patch = readPatch(text);
    } catch (const PatchError& e) {
        throw HistoryError(Error::Invalid, std::string("not a patch: ") + e.what());
    }
    if (!patchIdVerifies(text))
        throw HistoryError(Error::Invalid, "the patch-id does not match the patch's changes: the "
                                           "file was edited after it was made");
    const PatchHeader& h = p.patch.header;
    if (h.hash_version > gpkg::kHashVersion)
        throw HistoryError(Error::Invalid,
                           "the patch uses hash version " + std::to_string(h.hash_version) +
                               "; this engine knows up to " + std::to_string(gpkg::kHashVersion));
    if (!schemaKnown(h.schema))
        throw HistoryError(Error::Invalid, "the patch was made with schema " + h.schema +
                                               "; this engine knows up to " + gpkg::kSchemaVersion);
    if (o.reverse) {
        p.patch = reversePatch(p.patch);
        p.patch.header.patch_id = readPatch(writePatch(p.patch)).header.patch_id;
    }

    auto t = std::make_unique<Target>();
    t->db = db;
    t->partition = partition;
    t->tables = existingTables(db);
    if (!t->tables.count("options") ||
        scalarText(db, "SELECT 1 FROM options WHERE simulation_id = ?1 LIMIT 1", partition).empty())
        throw HistoryError(Error::NoWorkingCopy, "the file has no saved model to apply a patch to");
    registerFunctions(db);
    t->readers = tableReaders(db);
    for (const auto& table : t->tables) {
        auto s = prepare(db, "SELECT name FROM pragma_table_info(?1)");
        bind_text(s.get(), 1, table);
        auto& columns = t->columns[table];
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            columns.insert(textOf(s.get(), 0));
    }
    if (t->tables.count("gpkg_geometry_columns")) {
        auto s = prepare(db, "SELECT table_name, srs_id FROM gpkg_geometry_columns");
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            t->srs[textOf(s.get(), 0)] = sqlite3_column_int(s.get(), 1);
    }
    for (const auto& ref : references())
        t->reference_kinds[std::string(ref.table) + "." + ref.column].insert(ref.kind);
    if (!o.id_map_path.empty())
        t->id_map = readIdMap(o.id_map_path);
    if (!std::isfinite(o.match_tolerance) || o.match_tolerance < 0)
        throw HistoryError(Error::Invalid, "the match tolerance must be a distance of 0 or more");

    ApplyReport& r = p.report;
    r.header = p.patch.header;
    const std::string crs = crsOf(db);
    if (!h.crs.empty() && !crs.empty() && h.crs != crs) {
        if (o.match_tolerance > 0)
            throw HistoryError(Error::Invalid, "matching by location needs the patch's CRS, " +
                                                   h.crs + ", to be the model's, " + crs);
        t->skip_geometry = true;
        r.warnings.push_back("The patch's CRS is " + h.crs + " and the model's is " + crs +
                             ": the patch's geometry is not applied.");
    }
    t->tolerance = o.match_tolerance;
    const std::string units = unitsOf(db, partition);
    if (!h.units.empty() && h.units != units) {
        t->convert_units = true;
        const int from = h.units == "SI" ? 1 : 0, to = units == "SI" ? 1 : 0;
        t->length_ratio = ucf::Ucf[ucf::LENGTH][to] / ucf::Ucf[ucf::LENGTH][from];
        t->depth_ratio = ucf::Ucf[ucf::RAINDEPTH][to] / ucf::Ucf[ucf::RAINDEPTH][from];
        r.warnings.push_back("The patch is in " + h.units + " units and the model in " + units +
                             ": cross-section sizes are converted to the model's units.");
    }
    t->darcy_weisbach = scalarText(db,
                                   "SELECT value FROM options WHERE simulation_id = ?1 AND key "
                                   "= 'FORCE_MAIN_EQN'",
                                   partition) == "1";
    if (!h.omitted.empty())
        r.warnings.push_back("The patch leaves out the changed " + h.omitted + ".");
    if (t->tables.count("prov_applied_patches")) {
        r.applied_in = scalarText(db,
                                  "SELECT revision_id FROM prov_applied_patches WHERE patch_id = "
                                  "?1 ORDER BY applied_at DESC LIMIT 1",
                                  p.patch.header.patch_id);
        if (!r.applied_in.empty())
            r.warnings.push_back("This patch was applied before, in revision " +
                                 r.applied_in.substr(0, 12) + ".");
    }
    p.target = std::move(t);
    p.three_way = o.mode == ApplyMode::ThreeWay;
    p.theirs = o.theirs_partition;
    p.matches.assign(p.patch.blocks.size(), {});
    if (p.target->tolerance > 0)
        matchByLocation(p);
    if (!o.write_map_path.empty())
        writeIdMap(o.write_map_path, *p.target);
    for (int i = 0; i < static_cast<int>(p.patch.blocks.size()); ++i) {
        if (p.patch.blocks[i].kind == "section")
            classifySection(p, i);
        else
            classifyObject(p, i);
    }
    for (std::size_t i = 0; i < r.items.size(); ++i) {
        r.items[i].can_take = p.writers[i].can_take;
        r.items[i].can_value = p.writers[i].can_value;
    }
    tally(r);
    return p;
}

/// Decide what each change does; the number of conflicts left without an answer.
int decide(Plan& p, const ApplyOptions& o) {
    auto& items = p.report.items;
    std::map<int, const Resolution*> answers;
    for (const auto& a : o.resolutions) {
        const std::string n = std::to_string(a.item);
        if (a.item < 0 || a.item >= static_cast<int>(items.size()) ||
            items[static_cast<std::size_t>(a.item)].status != "conflict")
            throw HistoryError(Error::Invalid, "change " + n + " is not a conflict");
        const Writer& w = p.writers[static_cast<std::size_t>(a.item)];
        if (a.choice == Resolution::Choice::TakePatch && !w.can_take)
            throw HistoryError(Error::Invalid, "change " + n + " cannot take the patch's value");
        if (a.choice == Resolution::Choice::Value && !w.can_value)
            throw HistoryError(Error::Invalid, "change " + n + " cannot take another value");
        // A new ID for an added object must be free.
        const ApplyItem& it = items[static_cast<std::size_t>(a.item)];
        if (a.choice == Resolution::Choice::Value && it.change == "add" && it.column.empty() &&
            (a.value.empty() || a.value == "null" ||
             !readObject(*p.target, it.kind, a.value).empty()))
            throw HistoryError(Error::Invalid, "change " + n + " needs an ID no " + it.kind +
                                                   " has: '" + a.value + "' is in use or empty");
        answers[a.item] = &a;
    }
    int open = 0;
    p.report.resolved = p.report.overwritten = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        ApplyItem& it = items[i];
        it.written.clear();
        if (it.status == "clean") {
            it.action = "write";
            continue;
        }
        if (it.status != "conflict") {
            it.action = "none";
            continue;
        }
        const auto a = answers.find(static_cast<int>(i));
        if (o.mode == ApplyMode::Force) {
            it.action = p.writers[i].can_take ? "take" : "keep";
        } else if ((o.mode == ApplyMode::Interactive || o.mode == ApplyMode::ThreeWay) &&
                   a != answers.end()) {
            switch (a->second->choice) {
            case Resolution::Choice::KeepTarget:
                it.action = "keep";
                break;
            case Resolution::Choice::TakePatch:
                it.action = "take";
                break;
            case Resolution::Choice::Value:
                it.action = "value";
                it.written = a->second->value;
                break;
            }
        } else {
            it.action = "none";
            ++open;
            continue;
        }
        ++p.report.resolved;
        if (it.action != "keep")
            ++p.report.overwritten;
    }
    return open;
}

bool writes(const ApplyItem& it) {
    return it.action == "write" || it.action == "take" || it.action == "value";
}

/// Write every decided change in write order; the number written.
int writeAll(Plan& p) {
    std::map<int, std::vector<std::size_t>> by_block;
    for (std::size_t i = 0; i < p.report.items.size(); ++i)
        by_block[p.report.items[i].block].push_back(i);
    int written = 0;
    for (const int b : blockOrder(p.patch))
        for (const std::size_t i : by_block[b]) {
            const ApplyItem& it = p.report.items[i];
            const Writer& w = p.writers[i];
            if (!writes(it) || !w.write)
                continue;
            if (it.action == "value") {
                const PatchValue v = typedValue(it.written, w.like);
                w.write(&v);
            } else {
                w.write(nullptr);
            }
            ++written;
        }
    return written;
}

/// An engine handle, closed and destroyed on scope exit.
struct EngineHandle {
    SWMM_Engine e = swmm_engine_create();
    EngineHandle() = default;
    EngineHandle(const EngineHandle&) = delete;
    EngineHandle& operator=(const EngineHandle&) = delete;
    ~EngineHandle() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }
    std::string why(int rc) const {
        const char* m = e ? swmm_get_last_error_msg(e) : nullptr;
        return m && *m ? std::string(m) : std::string(swmm_error_message(rc));
    }
};

/// Load a GeoPackage's working copy through the engine, as a run would, and keep what it said.
bool loadModel(const std::string& path, std::vector<std::string>& errors,
               std::vector<std::string>& warnings) {
    EngineHandle h;
    if (!h.e) {
        errors.emplace_back("the engine could not be created");
        return false;
    }
    const int rc = swmm_engine_open(h.e, path.c_str(), nullptr, nullptr, kGeoPackagePlugin);
    if (rc != SWMM_OK)
        errors.push_back(h.why(rc));
    for (int i = 0, n = swmm_get_warning_count(h.e); i < n; ++i)
        if (const char* w = swmm_get_warning_at(h.e, i))
            warnings.emplace_back(w);
    return rc == SWMM_OK;
}

std::string jsonString(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

/// The objects an apply wrote, as a journal entry's object references: a renamed object also
/// names its old ID, so compare pairs it whatever else changed.
std::string writtenRefs(const Plan& p) {
    std::set<std::pair<std::string, std::string>> seen;
    std::string out;
    for (const auto& it : p.report.items) {
        if (!writes(it))
            continue;
        const PatchBlock& b = p.patch.blocks[static_cast<std::size_t>(it.block)];
        const bool renamed = b.change == "rename" && it.column == "id";
        const std::string id = renamed ? it.patch : it.target_id;
        if (!seen.insert({it.kind, id}).second)
            continue;
        out += (out.empty() ? "" : ", ") + std::string("{\"kind\": ") + jsonString(it.kind) +
               ", \"id\": " + jsonString(id) +
               (renamed ? ", \"renamed_from\": " + jsonString(it.target_id) : std::string()) + "}";
    }
    return "[" + out + "]";
}

/// What a three-way write is checked for: references to objects the working copy does not
/// have (errors), and nodes no link ends at (warnings), each as the report says it.
struct Findings {
    std::set<std::string> dangling, orphans;
};

Findings findings(Target& t) {
    Findings out;
    std::set<std::pair<std::string, std::string>> objects;
    for (const auto& [key, hash] : hashPartition(t.db, t.partition))
        objects.insert(key);
    for (const auto& ref : references()) {
        if (!t.hasColumn(ref.table, ref.column))
            continue;
        // The object a row belongs to, when its table names it in a column of its own.
        std::string owner_kind, owner_id = "NULL";
        for (const auto& spec : registry())
            if (ref.table == std::string(spec.table) && std::string(spec.source) == spec.table &&
                isLiteral(spec.kind_expr) && isIdentifier(spec.id_expr)) {
                owner_kind = literalKind(spec);
                owner_id = std::string("\"") + spec.id_expr + "\"";
                break;
            }
        const std::string column = std::string("\"") + ref.column + "\"";
        std::string sql = "SELECT DISTINCT " + owner_id + ", " + column + " FROM \"" + ref.table +
                          "\" WHERE simulation_id = ?1 AND " + column + " IS NOT NULL AND " +
                          column + " NOT IN ('', '*')";
        if (*ref.where)
            sql += std::string(" AND (") + ref.where + ")";
        auto s = prepare(t.db, sql);
        bind_text(s.get(), 1, t.partition);
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            const std::string named = textOf(s.get(), 1);
            if (objects.count({ref.kind, named}))
                continue;
            const std::string who =
                owner_kind.empty() ? std::string(ref.table) : owner_kind + " " + textOf(s.get(), 0);
            out.dangling.insert(who + " names " + ref.kind + " " + named + " (" + ref.column +
                                "), which the model does not have");
        }
    }
    if (t.tables.count("nodes") && t.tables.count("links")) {
        auto s = prepare(t.db, "SELECT node_id FROM nodes WHERE simulation_id = ?1 AND node_id "
                               "NOT IN (SELECT from_node FROM links WHERE simulation_id = ?1 "
                               "UNION SELECT to_node FROM links WHERE simulation_id = ?1)");
        bind_text(s.get(), 1, t.partition);
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            out.orphans.insert("Node " + textOf(s.get(), 0) + " is joined to no link.");
    }
    return out;
}

/// Check, write, load through the engine, and commit a revision of @p kind when asked.
ApplyReport applyCore(sqlite3* db, std::string_view text, const ApplyOptions& o,
                      const std::string& kind = "patch") {
    if (kind != "merge" && mergeInProgress(db))
        throw HistoryError(Error::Invalid, "a merge is in progress: commit it, or switch with "
                                           "DISCARD to end it");
    if (o.commit) {
        if (o.who.author.empty())
            throw HistoryError(Error::Invalid, "a revision needs an author");
        enable(db);
    }
    Plan p = makePlan(db, text, o);
    ApplyReport& r = p.report;
    if (decide(p, o) > 0) {
        r.refused = "conflict";
        return std::move(r);
    }
    if (std::none_of(r.items.begin(), r.items.end(), writes))
        return std::move(r);
    const char* file = sqlite3_db_filename(db, "main");
    if (!file || !*file)
        throw HistoryError(Error::Invalid, "a patch is applied to a model file on disk");
    const std::string path = file;
    const std::string title = p.patch.header.title;
    if (o.commit) {
        const Status s = status(db);
        if (s.dirty && !s.base_revision_id.empty())
            throw HistoryError(Error::Dirty, "commit or discard the working copy's changes before "
                                             "applying a patch as a revision");
        if (s.base_revision_id.empty())
            commit(db, "Model before applying patch: " + title, o.who, "import");
    }

    // Write the changes, keeping the working copy until the result loads. A three-way write
    // must leave no reference dangling that the model did not have before.
    int written = 0;
    {
        gpkg::Transaction tx(db);
        exec(db, "PRAGMA defer_foreign_keys = ON");
        clearPartition(db, kBackup);
        ensureSimulationRow(db, kBackup, "model", "");
        copyPartition(db, kWorkingCopy, kBackup);
        const Findings before = p.three_way ? findings(*p.target) : Findings{};
        written = writeAll(p);
        if (p.three_way) {
            const Findings after = findings(*p.target);
            for (const auto& d : after.dangling)
                if (!before.dangling.count(d))
                    r.model_errors.push_back(d);
            for (const auto& orphan : after.orphans)
                if (!before.orphans.count(orphan))
                    r.warnings.push_back(orphan);
        }
        tx.commit();
    }
    const bool loads = r.model_errors.empty() && loadModel(path, r.model_errors, r.model_warnings);
    {
        gpkg::Transaction tx(db);
        exec(db, "PRAGMA defer_foreign_keys = ON");
        if (!loads) {
            clearPartition(db, kWorkingCopy);
            copyPartition(db, kBackup, kWorkingCopy);
        }
        clearPartition(db, kBackup);
        auto s = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?1");
        bind_text(s.get(), 1, kBackup);
        checked_model_step(db, s.get());
        tx.commit();
    }
    if (!loads) {
        r.refused = "model";
        return std::move(r);
    }
    r.applied = true;
    r.written = written;

    // Say what was done in the journal, when the file keeps one and the caller is named.
    const bool revert = kind == "revert";
    if (!o.who.author.empty() && existingTables(db).count("prov_journal"))
        journalAppend(db, kind + ":" + p.patch.header.patch_id.substr(0, 12),
                      revert ? o.message
                             : (o.reverse ? "Reverse patch: " : "Apply patch: ") + title,
                      writtenRefs(p), o.who);
    if (o.commit) {
        const std::string message = !o.message.empty() ? o.message
                                    : o.reverse        ? "Reverse patch: " + title
                                                       : "Apply patch: " + title;
        const CommitResult c = commit(db, message, o.who, kind);
        if (c.created)
            r.revision_id = c.revision_id;
        if (c.created && !revert) {
            const PatchHeader& h = p.patch.header;
            recordAppliedPatch(db, h, c.revision_id, r);
        }
    }
    return std::move(r);
}

/// Where swmm_model_write_staged() writes each file before it is moved into place.
struct Staging {
    std::deque<std::pair<std::string, std::string>> files; ///< Final path and staged path.
};

const char* stageOutput(void* user, const char* final_path, int) {
    try {
        auto* s = static_cast<Staging*>(user);
        s->files.emplace_back(final_path, std::string(final_path) + ".apply");
        return s->files.back().second.c_str();
    } catch (...) {
        return nullptr;
    }
}

/// Fill the partition theirs for a three-way apply, inside the caller's transaction: the
/// snapshot of the revision the patch was made from, with the patch applied strictly. A patch
/// whose from revision this file's history does not hold is refused (choice C3-2).
void fillTheirs(sqlite3* db, std::string_view text, const ApplyOptions& o) {
    PatchHeader h;
    try {
        h = readPatch(text).header;
    } catch (const PatchError& e) {
        throw HistoryError(Error::Invalid, std::string("not a patch: ") + e.what());
    }
    const std::string from = o.reverse ? h.to_revision : h.from_revision;
    const std::string snapshot =
        from.empty() || !existingTables(db).count("prov_revisions")
            ? std::string()
            : scalarText(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1", from);
    if (snapshot.empty())
        throw HistoryError(Error::Invalid,
                           "three-way needs the patch's from revision in this project");
    exec(db, "PRAGMA defer_foreign_keys = ON");
    clearPartition(db, kTheirs);
    ensureSimulationRow(db, kTheirs, "model", "");
    copyPartition(db, snapshot, kTheirs);
    ApplyOptions strict;
    strict.reverse = o.reverse;
    Plan p = makePlan(db, text, strict, kTheirs);
    if (decide(p, strict) > 0)
        throw HistoryError(Error::Invalid,
                           "the patch does not apply to its from revision " + from.substr(0, 12));
    writeAll(p);
}

/// Remove the partition theirs and its simulations row.
void dropTheirs(sqlite3* db) {
    gpkg::Transaction tx(db);
    exec(db, "PRAGMA defer_foreign_keys = ON");
    clearPartition(db, kTheirs);
    auto s = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?1");
    bind_text(s.get(), 1, kTheirs);
    checked_model_step(db, s.get());
    tx.commit();
}

/// A three-way apply of a patch, as opposed to a merge's, which names theirs itself.
bool threeWayPatch(const ApplyOptions& o) {
    return o.mode == ApplyMode::ThreeWay && o.theirs_partition.empty();
}

/// A new folder `<beside><suffix>`, into which an open restores the model's input files;
/// removed with everything in it when the guard goes.
struct UnpackFolder {
    std::filesystem::path folder;
    UnpackFolder(const std::string& beside, const std::string& suffix) {
        for (int n = 0;; ++n) {
            folder = io::utf8_path(beside + suffix + (n ? "-" + std::to_string(n) : ""));
            std::error_code ec;
            if (std::filesystem::create_directory(folder, ec))
                break;
            if (ec || n == 99)
                throw HistoryError(Error::Invalid, "cannot make a folder beside " + beside);
        }
    }
    UnpackFolder(const UnpackFolder&) = delete;
    UnpackFolder& operator=(const UnpackFolder&) = delete;
    ~UnpackFolder() {
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }
};

/// Open one partition of the project on disk through the engine, without moving the working
/// copy.
int openPartition(EngineHandle& h, const std::string& file, const std::string& partition,
                  const UnpackFolder& unpack) {
    int rc = h.e ? preloadInputPlugin(h.e, kGeoPackagePlugin,
                                      {partition, "0", io::path_utf8(unpack.folder)})
                 : SWMM_ERR_BADHANDLE;
    if (rc == SWMM_OK)
        rc = swmm_engine_open(h.e, file.c_str(), nullptr, nullptr, kGeoPackagePlugin);
    return rc;
}

} // namespace

Patch reversePatch(const Patch& patch) {
    Patch out = patch;
    std::swap(out.header.from_revision, out.header.to_revision);
    std::swap(out.header.from_model, out.header.to_model);
    for (auto& b : out.blocks) {
        if (b.change == "add")
            b.change = "remove";
        else if (b.change == "remove")
            b.change = "add";
        else if (b.change == "rename")
            std::swap(b.id, b.new_id);
        for (auto& line : b.lines) {
            switch (line.kind) {
            case PatchLine::Kind::Value:
                std::swap(line.old_value, line.new_value);
                break;
            case PatchLine::Kind::AddedRow:
                line.kind = PatchLine::Kind::RemovedRow;
                break;
            case PatchLine::Kind::RemovedRow:
                line.kind = PatchLine::Kind::AddedRow;
                break;
            case PatchLine::Kind::OldList:
                line.kind = PatchLine::Kind::NewList;
                break;
            case PatchLine::Kind::NewList:
                line.kind = PatchLine::Kind::OldList;
                break;
            default:
                break;
            }
        }
        // A list's rows before come first.
        for (std::size_t i = 0; i + 1 < b.lines.size(); ++i)
            if (b.lines[i].kind == PatchLine::Kind::NewList &&
                b.lines[i + 1].kind == PatchLine::Kind::OldList)
                std::swap(b.lines[i], b.lines[i + 1]);
    }
    return out;
}

IdMap readIdMap(const std::string& path) {
    std::ifstream in(io::utf8_path(path), std::ios::binary);
    if (!in)
        throw HistoryError(Error::Invalid, "cannot read the ID map " + path);
    auto trim = [](std::string s) {
        s.erase(0, s.find_first_not_of(" \t\r"));
        s.erase(s.find_last_not_of(" \t\r") + 1);
        return s;
    };
    IdMap out;
    std::string line;
    int number = 0;
    bool first = true, kinds = false;
    while (std::getline(in, line)) {
        ++number;
        line = trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        const auto comma = line.find(',');
        if (comma == std::string::npos)
            throw HistoryError(Error::Invalid,
                               "line " + std::to_string(number) + " of the ID map has no comma");
        std::string kind, from = trim(line.substr(0, comma)), to = trim(line.substr(comma + 1));
        const bool header = first && (from == "source" || from == "source_id") &&
                            (to == "target" || to == "target_id");
        if (first && from == "kind" && to.find(',') != std::string::npos &&
            trim(to.substr(0, to.find(','))) == "source" &&
            trim(to.substr(to.find(',') + 1)) == "target") {
            first = false;
            kinds = true;
            continue;
        }
        first = false;
        if (header)
            continue;
        if (kinds) {
            const auto second = to.find(',');
            if (second == std::string::npos)
                throw HistoryError(Error::Invalid, "line " + std::to_string(number) +
                                                       " of the ID map has no target: it needs "
                                                       "kind,source,target");
            kind = from;
            from = trim(to.substr(0, second));
            to = trim(to.substr(second + 1));
        }
        if (from.empty() || to.empty())
            throw HistoryError(Error::Invalid,
                               "line " + std::to_string(number) + " of the ID map names no ID");
        out[{kind, from}] = to;
    }
    return out;
}

ApplyReport checkPatch(sqlite3* db, std::string_view text, const ApplyOptions& options) {
    if (threeWayPatch(options)) {
        // Theirs is built for the check and rolled back with it: a check writes nothing.
        gpkg::Transaction tx(db);
        fillTheirs(db, text, options);
        ApplyOptions o = options;
        o.theirs_partition = kTheirs;
        Plan p = makePlan(db, text, o);
        decide(p, o);
        return std::move(p.report);
    }
    Plan p = makePlan(db, text, options);
    decide(p, options);
    return std::move(p.report);
}

ApplyReport applyPatch(sqlite3* db, std::string_view text, const ApplyOptions& options) {
    if (!threeWayPatch(options))
        return applyCore(db, text, options);
    {
        gpkg::Transaction tx(db);
        fillTheirs(db, text, options);
        tx.commit();
    }
    struct Drop {
        sqlite3* db;
        ~Drop() {
            try {
                dropTheirs(db);
            } catch (...) {
                // Left behind, theirs is cleared by the next three-way apply.
            }
        }
    } drop{db};
    ApplyOptions o = options;
    o.theirs_partition = kTheirs;
    return applyCore(db, text, o);
}

ApplyReport applyMerge(sqlite3* db, std::string_view text, const ApplyOptions& options) {
    ApplyOptions o = options;
    o.mode = ApplyMode::ThreeWay;
    o.commit = false;
    o.who = {};
    return applyCore(db, text, o, "merge");
}

ApplyReport applyToPartition(sqlite3* db, std::string_view text, const ApplyOptions& options,
                             const std::string& partition, int first_item) {
    Plan p = makePlan(db, text, options, partition);
    ApplyReport& r = p.report;
    // The answers that name this patch's changes.
    ApplyOptions o = options;
    o.resolutions.clear();
    const int n = static_cast<int>(r.items.size());
    for (Resolution a : options.resolutions)
        if (a.item >= first_item && a.item < first_item + n) {
            a.item -= first_item;
            o.resolutions.push_back(std::move(a));
        }
    if (decide(p, o) > 0) {
        r.refused = "conflict";
        return std::move(r);
    }
    const Findings before = findings(*p.target);
    r.written = writeAll(p);
    const Findings after = findings(*p.target);
    for (const auto& d : after.dangling)
        if (!before.dangling.count(d))
            r.model_errors.push_back(d);
    for (const auto& orphan : after.orphans)
        if (!before.orphans.count(orphan))
            r.warnings.push_back(orphan);
    return std::move(r);
}

bool loadPartition(sqlite3* db, const std::string& partition, std::vector<std::string>& errors,
                   std::vector<std::string>& warnings) {
    const char* file = sqlite3_db_filename(db, "main");
    if (!file || !*file)
        throw HistoryError(Error::Invalid, "the project is not a file");
    const UnpackFolder unpack(file, ".check");
    EngineHandle h;
    if (!h.e) {
        errors.emplace_back("the engine could not be created");
        return false;
    }
    const int rc = openPartition(h, file, partition, unpack);
    if (rc != SWMM_OK)
        errors.push_back(h.why(rc));
    for (int i = 0, n = swmm_get_warning_count(h.e); i < n; ++i)
        if (const char* w = swmm_get_warning_at(h.e, i))
            warnings.emplace_back(w);
    return rc == SWMM_OK;
}

ApplyReport revert(sqlite3* db, const std::string& ref, const std::string& message,
                   const Actor& who) {
    if (who.author.empty())
        throw HistoryError(Error::Invalid, "a revision needs an author");
    const std::string id = resolve(db, ref), name = id.substr(0, 12);
    const std::string parent = scalarText(db,
                                          "SELECT parent_id FROM prov_revision_parents WHERE "
                                          "revision_id = ?1 ORDER BY ordinal LIMIT 1",
                                          id);
    if (parent.empty())
        throw HistoryError(Error::Invalid,
                           "revision " + name + " is the first: there is nothing before it");
    if (status(db).dirty)
        throw HistoryError(Error::Dirty, "commit or discard the working copy's changes before "
                                         "undoing a revision");
    const std::string said =
        scalarText(db, "SELECT message FROM prov_revisions WHERE revision_id = ?1", id);
    PatchFilter filter;
    filter.title = said.empty() ? "revision " + name : said.substr(0, said.find('\n'));
    filter.who = who;
    const Patch patch = createPatch(db, parent, id, filter);
    if (!patch.header.omitted.empty())
        throw HistoryError(Error::Invalid, "revision " + name + " changed the 2D " +
                                               patch.header.omitted +
                                               ", which undoing it cannot take back");
    ApplyOptions o;
    o.reverse = true;
    o.commit = true;
    o.who = who;
    o.message = message.empty() ? "Revert \"" + filter.title + "\"" : message;
    const std::string text = writePatch(patch);
    for (const auto& it : checkPatch(db, text, o).items)
        if (it.status == "skip")
            throw HistoryError(Error::Invalid, "undoing revision " + name + " cannot take back " +
                                                   it.kind + " " + it.id + ": " + it.reason);
    return applyCore(db, text, o, "revert");
}

ApplyReport applyPatchToInp(const std::string& inp_in, std::string_view text,
                            const std::string& inp_out, const ApplyOptions& options) {
    namespace fs = std::filesystem;
    ApplyOptions o = options;
    o.commit = false;
    const std::string work = inp_out + ".apply.gpkg";
    auto removeWork = [&] {
        std::error_code ec;
        for (const char* end : {"", "-wal", "-shm", "-journal"})
            fs::remove(io::utf8_path(work + end), ec);
    };
    removeWork();
    {
        EngineHandle h;
        int rc = h.e ? swmm_engine_open(h.e, inp_in.c_str(), nullptr, nullptr, nullptr)
                     : SWMM_ERR_BADHANDLE;
        if (rc != SWMM_OK)
            throw HistoryError(Error::Invalid, "the model cannot be read: " + h.why(rc));
        int restored = 0;
        swmm_links_restore_authored_orientation(h.e, &restored);
        rc = swmm_model_write_with_plugin(h.e, work.c_str(), kGeoPackagePlugin);
        if (rc != SWMM_OK) {
            const std::string why = h.why(rc);
            removeWork();
            throw HistoryError(Error::Invalid, "the model cannot be kept as a GeoPackage: " + why);
        }
    }
    ApplyReport report;
    Staging staged;
    try {
        {
            auto db = gpkg::open_database(work);
            report = applyCore(db.get(), text, o);
        }
        if (report.applied) {
            EngineHandle h;
            int rc = h.e ? swmm_engine_open(h.e, work.c_str(), nullptr, nullptr, kGeoPackagePlugin)
                         : SWMM_ERR_BADHANDLE;
            if (rc != SWMM_OK)
                throw HistoryError(Error::Invalid,
                                   "the patched model cannot be read: " + h.why(rc));
            int restored = 0;
            swmm_links_restore_authored_orientation(h.e, &restored);
            rc = swmm_model_write_staged(h.e, inp_out.c_str(), stageOutput, &staged);
            if (rc != SWMM_OK)
                throw HistoryError(Error::Invalid,
                                   "the patched model cannot be written: " + h.why(rc));
            // Keep the file it replaces, then move each written file into place.
            if (fs::exists(io::utf8_path(inp_out)))
                fs::rename(io::utf8_path(inp_out), io::utf8_path(inp_out + ".orig"));
            for (const auto& [final_path, staged_path] : staged.files)
                fs::rename(io::utf8_path(staged_path), io::utf8_path(final_path));
            staged.files.clear();
        }
    } catch (...) {
        std::error_code ec;
        for (const auto& f : staged.files)
            fs::remove(io::utf8_path(f.second), ec);
        removeWork();
        throw;
    }
    removeWork();
    return report;
}

/// Write a revision's model, or the working copy's, with the writer of a plugin; NULL for .inp.
static void writeRevision(sqlite3* db, const std::string& ref, const std::string& path,
                          const char* plugin) {
    // The reference first: one that names nothing writes nothing.
    std::string partition = kWorkingCopy;
    if (!ref.empty()) {
        const std::string revision = resolve(db, ref);
        partition = scalarText(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1",
                               revision);
        if (partition.empty())
            throw HistoryError(Error::Corrupt, "revision " + revision + " has no stored model");
        requireStored(db, partition);
    }
    const char* file = sqlite3_db_filename(db, "main");
    if (!file || !*file)
        throw HistoryError(Error::Invalid, "the project is not a file");
    // The model's input files are restored into a folder of the export's own, not the working
    // copy's <project>.resources: the written .inp takes copies beside itself, and the folder goes
    // when the export is done.
    const UnpackFolder unpack(path, ".unpack");
    EngineHandle h;
    if (plugin)
        swmm_engine_set_lenient_open(h.e, 1);
    int rc = openPartition(h, file, partition, unpack);
    if (rc != SWMM_OK)
        throw HistoryError(Error::Invalid, "the model cannot be read: " + h.why(rc));
    rc = swmm_model_write_with_plugin(h.e, path.c_str(), plugin);
    if (rc != SWMM_OK)
        throw HistoryError(Error::Invalid, "the model cannot be written: " + h.why(rc));
}

void exportInp(sqlite3* db, const std::string& ref, const std::string& inp_path) {
    writeRevision(db, ref, inp_path, nullptr);
}

void exportModel(sqlite3* db, const std::string& ref, const std::string& path) {
    writeRevision(db, ref, path, "org.hydrocouple.openswmm.plugins.hdf5");
}

void recordAppliedPatch(sqlite3* db, const PatchHeader& h, const std::string& revision_id,
                        const ApplyReport& r) {
    auto s = prepare(db, "INSERT OR IGNORE INTO prov_applied_patches (patch_id, revision_id, "
                         "source_project, source_revision, title, applied_at, applied, skipped, "
                         "resolved, patch_author) VALUES (?1, ?2, NULLIF(?3, ''), NULLIF(?4, ''), "
                         "?5, strftime('%Y-%m-%dT%H:%M:%SZ','now'), ?6, ?7, ?8, NULLIF(?9, ''))");
    bind_text(s.get(), 1, h.patch_id);
    bind_text(s.get(), 2, revision_id);
    bind_text(s.get(), 3, h.source);
    bind_text(s.get(), 4, h.to_revision);
    bind_text(s.get(), 5, h.title);
    sqlite3_bind_int(s.get(), 6, r.written);
    sqlite3_bind_int(s.get(), 7, r.already + r.skipped);
    sqlite3_bind_int(s.get(), 8, r.resolved);
    bind_text(s.get(), 9, h.author);
    checked_model_step(db, s.get());
}

std::string fillTheirsPartition(sqlite3* db, std::string_view text, const ApplyOptions& options) {
    fillTheirs(db, text, options);
    return kTheirs;
}

void clearTheirsPartition(sqlite3* db) {
    clearPartition(db, kTheirs);
    auto s = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?1");
    bind_text(s.get(), 1, kTheirs);
    checked_model_step(db, s.get());
}

} // namespace openswmm::scn
