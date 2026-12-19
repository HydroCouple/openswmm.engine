// SPDX-License-Identifier: Apache-2.0
/**
 * @file      ScenarioSpike.cpp
 * @brief     Phase 0 prototype of scenario provenance (see ScenarioSpike.hpp).
 */
#include "ScenarioSpike.hpp"

#include "core/restart/Sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace openswmm::scn_spike {
namespace {

using restart::sha256Hex;

struct StmtDeleter {
    void operator()(sqlite3_stmt* s) const noexcept { sqlite3_finalize(s); }
};
using Stmt = std::unique_ptr<sqlite3_stmt, StmtDeleter>;

Stmt prepare(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
        throw std::runtime_error(std::string(sqlite3_errmsg(db)) + " in: " + sql);
    return Stmt(raw);
}

void bindText(sqlite3_stmt* s, int i, const std::string& v) {
    sqlite3_bind_text(s, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
}

std::string text(sqlite3_stmt* s, int i) {
    const auto* p = sqlite3_column_text(s, i);
    return p ? std::string(reinterpret_cast<const char*>(p),
                           static_cast<std::size_t>(sqlite3_column_bytes(s, i)))
             : std::string();
}

void stepDone(sqlite3* db, sqlite3_stmt* s) {
    if (sqlite3_step(s) != SQLITE_DONE)
        throw std::runtime_error(sqlite3_errmsg(db));
}

std::string rawOf(const std::string& hex) {
    std::string raw(hex.size() / 2, '\0');
    auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t i = 0; i < raw.size(); ++i)
        raw[i] = static_cast<char>(nibble(hex[2 * i]) * 16 + nibble(hex[2 * i + 1]));
    return raw;
}

/// SHA-256 of a long byte stream, folded a megabyte at a time so a mesh is never held whole.
class Digest {
public:
    void add(std::string_view bytes) {
        buffer_ += bytes;
        used_ = true;
        if (buffer_.size() >= (1u << 20)) {
            state_ = sha256Hex(state_ + buffer_);
            buffer_.clear();
        }
    }
    bool used() const { return used_; }
    std::string finish() {
        std::string out = sha256Hex(state_ + buffer_);
        state_.clear();
        buffer_.clear();
        used_ = false;
        return out;
    }

private:
    std::string state_, buffer_;
    bool used_ = false;
};

std::set<std::string> splitList(const char* list) {
    std::set<std::string> out;
    std::stringstream in(list ? list : "");
    std::string item;
    while (std::getline(in, item, ',')) {
        item.erase(0, item.find_first_not_of(' '));
        item.erase(item.find_last_not_of(' ') + 1);
        if (!item.empty())
            out.insert(item);
    }
    return out;
}

bool isLiteral(const char* expr) {
    return expr[0] == '\'';
}

/// Columns whose NULL, written by an older engine, means a default (plan: Canonical model hash).
const std::map<std::string, const char*>& legacyNulls() {
    static const std::map<std::string, const char*> map = {
        {"nodes.is_virtual", "I0"},
        {"nodes.is_inlet", "I0"},
        {"nodes.rim_depth", "R0"},
        {"curves.bulge", "R0"},
        {"pollutants.dwf_conc", "R0"},
        {"pollutants.init_conc", "R0"},
        {"pollutants.inflow_conc", "R0"},
        {"mesh_2d_vertex_coupling.coupling_cd_set", "I1"},
        {"mesh_2d_vertex_coupling.coupling_area_set", "I1"},
        {"mesh_2d_triangle_coupling.coupling_cd_set", "I1"},
        {"mesh_2d_triangle_coupling.coupling_area_set", "I1"},
    };
    return map;
}

/// A value with its type: N, I<int>, R<%.17g>, T<bytes>:<text>, B<sha256 of the blob>.
std::string typed(sqlite3_stmt* s, int i, const char* null_default) {
    char num[40];
    switch (sqlite3_column_type(s, i)) {
    case SQLITE_NULL:
        return null_default ? null_default : "N";
    case SQLITE_INTEGER:
        std::snprintf(num, sizeof num, "I%lld", static_cast<long long>(sqlite3_column_int64(s, i)));
        return num;
    case SQLITE_FLOAT:
        std::snprintf(num, sizeof num, "R%.17g", sqlite3_column_double(s, i));
        return num;
    case SQLITE_TEXT: {
        const std::string v = text(s, i);
        return "T" + std::to_string(v.size()) + ":" + v;
    }
    default: {
        const auto* p = static_cast<const char*>(sqlite3_column_blob(s, i));
        return "B" + sha256Hex(std::string_view(
                         p ? p : "", static_cast<std::size_t>(sqlite3_column_bytes(s, i))));
    }
    }
}

/// The WKB payload of a GeoPackage geometry blob: the bytes after its header and envelope.
std::string_view wkbPayload(std::string_view blob) {
    if (blob.size() < 8 || blob[0] != 'G' || blob[1] != 'P')
        return blob;
    static const std::size_t envelope[8] = {0, 32, 48, 48, 64, 0, 0, 0};
    const std::size_t header = 8 + envelope[(static_cast<unsigned char>(blob[3]) >> 1) & 7];
    return header <= blob.size() ? blob.substr(header) : blob;
}

/// True for a WKB collection, line or polygon that holds no part.
bool isEmptyWkb(std::string_view wkb) {
    return wkb.size() == 9 && wkb.substr(5) == std::string_view("\0\0\0\0", 4);
}

/// The lines of a section body in sorted order.
std::string sortedLines(const std::string& body) {
    std::vector<std::string> lines;
    std::istringstream in(body);
    for (std::string line; std::getline(in, line);)
        lines.push_back(line);
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const auto& line : lines)
        out += line + "\n";
    return out;
}

/// SQL function scn_rule_name(rule_text): the name after the RULE keyword.
void ruleName(sqlite3_context* ctx, int, sqlite3_value** argv) {
    const auto* p = sqlite3_value_text(argv[0]);
    std::istringstream in(p ? reinterpret_cast<const char*>(p) : "");
    std::string keyword, name;
    in >> keyword >> name;
    sqlite3_result_text(ctx, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
}

void registerFunctions(sqlite3* db) {
    sqlite3_create_function(db, "scn_rule_name", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
                            ruleName, nullptr, nullptr);
}

std::set<std::string> existingTables(sqlite3* db) {
    std::set<std::string> out;
    auto s = prepare(db, "SELECT name FROM sqlite_master WHERE type='table'");
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out.insert(text(s.get(), 0));
    return out;
}

bool g_skip_content_copies = false;

/// True for a table the storage experiment leaves out (see setSkipContentCopies).
bool skipped(const std::string& table) {
    return g_skip_content_copies && (table == "raingage_data" || table == "climate_data" ||
                                     table.rfind("routing_interface_", 0) == 0);
}

bool isMesh(const TableSpec& spec) {
    return std::strcmp(spec.kind_expr, "'mesh'") == 0;
}

/// The two tables whose content is [SECTION] text.
const char* const kTextTables[] = {"model_supplement", "surface_ownership_2d_input"};

/// Split saved-model text at its [SECTION] headers; text before the first header has the key "".
std::map<std::string, std::string> splitSections(const std::string& sections) {
    std::map<std::string, std::string> out;
    std::istringstream in(sections);
    std::string line, current;
    while (std::getline(in, line)) {
        if (!line.empty() && line.front() == '[') {
            current = line.substr(1, line.find(']') - 1);
            out[current];
        } else if (!current.empty() || line.find_first_not_of(" \t\r") != std::string::npos) {
            out[current] += line + "\n";
        }
    }
    return out;
}

/// Sections of one text table, plus its other columns under the key "".
std::map<std::string, std::string> readTextTable(sqlite3* db, const char* table,
                                                 const std::string& simulation) {
    std::map<std::string, std::string> out;
    auto s = prepare(db, std::string("SELECT * FROM ") + table + " WHERE simulation_id=?1");
    bindText(s.get(), 1, simulation);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return out;
    std::string preamble;
    for (int c = 0; c < sqlite3_column_count(s.get()); ++c) {
        const std::string name = sqlite3_column_name(s.get(), c);
        if (name == "sections")
            out = splitSections(text(s.get(), c));
        else if (name != "simulation_id")
            preamble += name + "=" + typed(s.get(), c, nullptr) + "\n";
    }
    if (!preamble.empty() || out.count(""))
        out[""] = preamble + out[""];
    return out;
}

/// The SELECT that streams one table's rows grouped by object, and its hashed columns.
struct TableQuery {
    std::string select_list; ///< "(kind) AS __kind, (id) AS __id, c1, c2, ..." with sorted columns.
    std::vector<std::string> columns; ///< c1, c2, ... sorted by name.
    bool has_geom = false;
};

TableQuery tableQuery(sqlite3* db, const TableSpec& spec) {
    TableQuery q;
    const auto excluded = splitList(spec.exclude);
    auto probe = prepare(db, std::string("SELECT * FROM ") + spec.source + " LIMIT 0");
    for (int c = 0; c < sqlite3_column_count(probe.get()); ++c) {
        const std::string name = sqlite3_column_name(probe.get(), c);
        if (name == "simulation_id" || name == "fid" || excluded.count(name))
            continue;
        if (name == "geom" && (spec.feature || isMesh(spec)))
            q.has_geom = true;
        else
            q.columns.push_back(name);
    }
    std::sort(q.columns.begin(), q.columns.end());
    q.select_list =
        std::string("(") + spec.kind_expr + ") AS __kind, (" + spec.id_expr + ") AS __id";
    for (const auto& c : q.columns)
        q.select_list += ", \"" + c + "\"";
    return q;
}

struct Parts {
    std::map<std::string, std::string> attr, geom; ///< table to digest.
};

std::string beCount(std::uint64_t n) {
    std::string out(8, '\0');
    for (int i = 7; i >= 0; --i, n >>= 8)
        out[static_cast<std::size_t>(i)] = static_cast<char>(n & 0xff);
    return out;
}

std::string display(const std::string& typed_value) {
    if (typed_value == "N")
        return "null";
    if (typed_value[0] == 'T')
        return typed_value.substr(typed_value.find(':') + 1);
    if (typed_value[0] == 'B')
        return "<blob " + typed_value.substr(1, 12) + ">";
    return typed_value.substr(1);
}

} // namespace

void setSkipContentCopies(bool skip) {
    g_skip_content_copies = skip;
}

void exec(sqlite3* db, const std::string& sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string message = err ? err : "SQLite error";
        sqlite3_free(err);
        throw std::runtime_error(message + " in: " + sql);
    }
}

const std::vector<TableSpec>& registry() {
    // table, source, kind, id, row order, excluded columns, compare as, in the plan's registry, feature
    static const std::vector<TableSpec> specs = {
        {"options", "options", "'option'", "key", "", "key", "columns", "yes", false},

        {"nodes", "nodes", "'node'", "node_id", "", "node_id", "columns", "yes", true},
        {"storages", "storages", "'node'", "node_id", "", "node_id", "columns", "yes", false},
        {"storage_polygons", "storage_polygons", "'node'", "node_id", "", "node_id", "columns",
         "no", true},
        {"outfalls", "outfalls", "'node'", "node_id", "", "node_id", "columns", "yes", false},
        {"dividers", "dividers", "'node'", "node_id", "", "node_id", "columns", "yes", false},
        {"inflows", "inflows", "'node'", "node_id", "constituent", "node_id", "rows", "yes", false},
        {"dwf_inflows", "dwf_inflows", "'node'", "node_id", "constituent", "node_id", "rows", "yes",
         false},
        {"treatment", "treatment", "'node'", "node_id", "pollutant_id", "node_id", "rows", "yes",
         false},
        {"rdii_assignments", "rdii_assignments", "'node'", "node_name", "uh_name", "node_name",
         "rows", "no", false},
        {"lid_nodes", "lid_nodes", "'node'", "node_id", "", "node_id", "columns", "no", false},
        {"node_2d_coupling", "node_2d_coupling", "'node'", "node_id", "", "node_id", "columns",
         "no", false},

        {"links", "links", "'link'", "link_id", "", "link_id", "columns", "yes", true},
        {"conduits", "conduits", "'link'", "link_id", "", "link_id", "columns", "yes", false},
        {"pumps", "pumps", "'link'", "link_id", "", "link_id", "columns", "yes", false},
        {"orifices", "orifices", "'link'", "link_id", "", "link_id", "columns", "yes", false},
        {"weirs", "weirs", "'link'", "link_id", "", "link_id", "columns", "yes", false},
        {"outlets", "outlets", "'link'", "link_id", "", "link_id", "columns", "yes", false},
        {"node_links", "node_links", "'link'", "link_id", "", "link_id", "columns", "no", false},
        {"lid_node_outlets", "lid_node_outlets", "'link'", "link_id", "", "link_id", "columns",
         "no", false},

        {"subcatchments", "subcatchments", "'subcatchment'", "subcatch_id", "", "subcatch_id",
         "columns", "yes", true},
        {"subcatch_routing", "subcatch_routing", "'subcatchment'", "subcatch_id", "", "subcatch_id",
         "columns", "yes", false},
        {"subcatch_coverages", "subcatch_coverages", "'subcatchment'", "subcatch_id", "landuse_id",
         "subcatch_id", "rows", "yes", false},
        {"subcatch_loadings", "subcatch_loadings", "'subcatchment'", "subcatch_id", "pollutant_id",
         "subcatch_id", "rows", "no", false},
        {"subcatch_adjustments", "subcatch_adjustments", "'subcatchment'", "subcatch_id",
         "adjust_type", "subcatch_id", "rows", "no", false},
        {"lid_usage", "lid_usage", "'subcatchment'", "subcatch_id", "fid", "subcatch_id", "ordered",
         "yes", false},

        {"rain_gages", "rain_gages", "'gage'", "gage_id", "", "gage_id", "columns", "no", true},
        {"raingage_data", "raingage_data", "'gage'", "gage_id", "record_time", "gage_id", "ordered",
         "no", false},

        {"curves", "curves", "'curve'", "curve_id", "ordinal", "curve_id", "ordered", "yes", false},
        {"input_timeseries", "input_timeseries", "'timeseries'", "series_id", "ordinal",
         "series_id", "ordered", "yes", false},
        {"patterns", "patterns", "'pattern'", "pattern_id", "ordinal", "pattern_id", "ordered",
         "yes", false},
        {"transects", "transects", "'transect'", "transect_id", "ordinal", "transect_id", "ordered",
         "yes", false},

        // One object per rule, by its RULE name; a second object keeps the order of the rules.
        {"control_rules", "control_rules", "'rule'", "scn_rule_name(rule_text)", "ordinal",
         "ordinal", "text", "yes", false},
        {"control_rules",
         "(SELECT simulation_id, ordinal, scn_rule_name(rule_text) AS rule FROM control_rules) AS x",
         "'rule'", "'#order'", "ordinal", "ordinal", "ordered", "no", false},

        {"evaporation", "evaporation", "'climate'", "'evaporation'", "", "", "columns", "no",
         false},
        {"climate_settings", "climate_settings", "'climate'", "'climate_settings'", "", "",
         "columns", "no", false},
        {"climate_data", "climate_data", "'climate'", "'climate_data'", "record_date", "",
         "ordered", "no", false},
        {"adjustments", "adjustments", "'adjustment'", "adjust_type", "", "adjust_type", "columns",
         "no", false},
        {"snowpacks", "snowpacks", "'snowpack'", "snowpack_id", "surface_type", "snowpack_id",
         "rows", "no", false},

        {"pollutants", "pollutants", "'pollutant'", "pollutant_id", "", "pollutant_id", "columns",
         "no", false},
        {"landuses", "landuses", "'landuse'", "landuse_id", "", "landuse_id", "columns", "no",
         false},
        {"buildup", "buildup", "'landuse'", "landuse_id", "pollutant_id", "landuse_id", "rows",
         "no", false},
        {"washoff", "washoff", "'landuse'", "landuse_id", "pollutant_id", "landuse_id", "rows",
         "no", false},

        {"lid_controls", "lid_controls", "'lid'", "lid_id", "layer_type", "lid_id", "rows", "no",
         false},
        {"lid_node_layers", "lid_node_layers", "'lid'", "lid_id", "ordinal", "lid_id", "ordered",
         "no", false},
        {"lid_layer_treatment", "lid_layer_treatment", "'lid'", "lid_id", "layer, pollutant",
         "lid_id", "rows", "no", false},
        {"lid_richards_options", "lid_richards_options", "'lid'", "lid_id", "", "lid_id", "columns",
         "no", false},
        {"lid_richards_materials", "lid_richards_materials", "'lid'", "lid_id", "layer", "lid_id",
         "rows", "no", false},

        {"unit_hydrographs", "unit_hydrographs", "'hydrograph'", "uh_name", "fid", "uh_name",
         "ordered", "no", false},
        {"rdii_decay", "rdii_decay", "'hydrograph'", "uh_name", "response", "uh_name", "rows", "no",
         false},

        {"streets", "streets", "'street'", "street_id", "fid", "street_id", "ordered", "no", false},
        {"inlets", "inlets", "'inlet'", "inlet_id", "fid", "inlet_id", "ordered", "no", false},
        {"inlet_usage", "inlet_usage", "CASE host_kind WHEN 1 THEN 'node' ELSE 'link' END",
         "host_id", "fid", "host_id", "ordered", "no", false},

        {"hotstart_slots", "hotstart_slots", "'hotstart'", "slot_name", "", "slot_name", "columns",
         "no", false},
        {"hotstart_node_state", "hotstart_node_state", "'hotstart'", "slot_name", "node_id",
         "slot_name", "rows", "no", false},
        {"hotstart_link_state", "hotstart_link_state", "'hotstart'", "slot_name", "link_id",
         "slot_name", "rows", "no", false},
        {"hotstart_subcatch_state", "hotstart_subcatch_state", "'hotstart'", "slot_name",
         "subcatch_id", "slot_name", "rows", "no", false},
        {"hotstart_node_pollutant_state", "hotstart_node_pollutant_state", "'hotstart'",
         "slot_name", "node_id, pollutant_id", "slot_name", "rows", "no", false},
        {"hotstart_link_pollutant_state", "hotstart_link_pollutant_state", "'hotstart'",
         "slot_name", "link_id, pollutant_id", "slot_name", "rows", "no", false},
        {"hotstart_subcatch_pollutant_state", "hotstart_subcatch_pollutant_state", "'hotstart'",
         "slot_name", "subcatch_id, pollutant_id", "slot_name", "rows", "no", false},

        {"routing_interface_node", "routing_interface_node", "'interface'",
         "role || ':' || direction", "node_id, record_time", "role, direction", "ordered", "no",
         false},
        {"routing_interface_subcatch", "routing_interface_subcatch", "'interface'",
         "role || ':' || direction", "subcatch_id, record_time", "role, direction", "ordered", "no",
         false},
        {"routing_interface_gage", "routing_interface_gage", "'interface'",
         "role || ':' || direction", "gage_id, record_time", "role, direction", "ordered", "no",
         false},
        {"routing_interface_node_pollutants", "routing_interface_node_pollutants", "'interface'",
         "role || ':' || direction", "node_id, record_time, pollutant_id", "role, direction",
         "ordered", "no", false},

        {"mesh_2d_vertices", "mesh_2d_vertices", "'mesh'", "'mesh'", "vertex_idx", "", "ordered",
         "yes", false},
        {"mesh_2d_triangles", "mesh_2d_triangles", "'mesh'", "'mesh'", "tri_idx", "", "ordered",
         "yes", false},
        {"mesh_2d_quads", "mesh_2d_quads", "'mesh'", "'mesh'", "quad_idx", "", "ordered", "yes",
         false},
        {"mesh_2d_boundary_conditions", "mesh_2d_boundary_conditions", "'mesh'", "'mesh'",
         "tri_idx, edge", "", "ordered", "yes", false},
        {"mesh_2d_edge_conveyance", "mesh_2d_edge_conveyance", "'mesh'", "'mesh'", "v_from, v_to",
         "", "ordered", "yes", false},
        {"mesh_2d_vertex_coupling", "mesh_2d_vertex_coupling", "'mesh'", "'mesh'", "vertex_idx", "",
         "ordered", "yes", false},
        {"mesh_2d_triangle_coupling", "mesh_2d_triangle_coupling", "'mesh'", "'mesh'", "fid", "",
         "ordered", "yes", false},

        // Comments and extra attributes join the object they describe; the rest stand alone.
        {"model_properties", "model_properties",
         "CASE scope WHEN 'node' THEN 'node' WHEN 'link' THEN 'link' WHEN 'weir' THEN 'link' "
         "WHEN 'subcatch' THEN 'subcatchment' WHEN 'gage' THEN 'gage' "
         "WHEN 'pollutant' THEN 'pollutant' ELSE 'property' END",
         "CASE WHEN scope IN ('node','link','weir','subcatch','gage','pollutant') THEN object_id "
         "ELSE scope || ':' || object_id END",
         "scope, property", "object_id", "rows", "yes", false},

        // A file is known by its name; its position in the list is not part of it.
        {"external_input_files", "external_input_files", "'input_file'", "name", "file_index",
         "name, file_index", "columns", "yes", false},
        {"external_input_refs",
         "(SELECT r.simulation_id, r.ref_key, r.column_name, r.path, (SELECT f.name FROM "
         "external_input_files f WHERE f.simulation_id = r.simulation_id AND "
         "f.file_index = r.file_index) AS file_name FROM external_input_refs r) AS x",
         "'input_ref'", "ref_key", "", "ref_key", "columns", "no", false},
    };
    return specs;
}

const std::vector<std::string>& runOutputTables() {
    static const std::vector<std::string> tables = {"simulations", "result_timeseries",
                                                    "result_summary", "restart_records",
                                                    "restart_record_chunks"};
    return tables;
}

ObjectHashes hashPartition(sqlite3* db, const std::string& simulation, const HashOptions& options) {
    registerFunctions(db);
    const auto tables = existingTables(db);
    std::map<std::pair<std::string, std::string>, Parts> parts;
    const bool capturing = options.capture_text != nullptr;

    int spec_index = 0;
    for (const auto& spec : registry()) {
        // Two specs may read one table: keep their digests apart.
        const std::string part = std::string(spec.table) + "#" + std::to_string(spec_index++);
        if (!tables.count(spec.table) || skipped(spec.table))
            continue;
        const TableQuery q = tableQuery(db, spec);
        std::string sql = "SELECT " + q.select_list + (q.has_geom ? ", geom" : "") + " FROM " +
                          spec.source + " WHERE simulation_id=?1 ORDER BY ";
        std::string order;
        for (const char* term : {isLiteral(spec.kind_expr) ? "" : "1",
                                 isLiteral(spec.id_expr) ? "" : "2", spec.order_by})
            if (*term)
                order += (order.empty() ? "" : ", ") + std::string(term);
        sql += order.empty() ? "1" : order;
        auto s = prepare(db, sql);
        bindText(s.get(), 1, simulation);

        std::vector<const char*> defaults;
        for (const auto& c : q.columns) {
            const auto found = legacyNulls().find(std::string(spec.table) + "." + c);
            defaults.push_back(found == legacyNulls().end() ? nullptr : found->second);
        }
        const int n = static_cast<int>(q.columns.size());
        const bool hash_geom = q.has_geom && (spec.feature || options.mesh_geometry);

        std::pair<std::string, std::string> current;
        bool open = false;
        Digest attr, geom;
        std::string row;
        auto flush = [&] {
            if (!open)
                return;
            auto& p = parts[current];
            p.attr[part] = attr.finish();
            if (geom.used())
                p.geom[part] = geom.finish();
        };
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            std::pair<std::string, std::string> key{text(s.get(), 0), text(s.get(), 1)};
            // 2D_MESH_FILE_SOURCE names the file a mesh was imported from; readers before #346
            // dropped it.
            if (options.skip_provenance_options && key.first == "option" &&
                key.second == "2D_MESH_FILE_SOURCE")
                continue;
            if (!open || key != current) {
                flush();
                current = std::move(key);
                open = true;
            }
            row.clear();
            for (int c = 0; c < n; ++c) {
                row += q.columns[static_cast<std::size_t>(c)];
                row += '=';
                row += typed(s.get(), c + 2, defaults[static_cast<std::size_t>(c)]);
                row += '\n';
            }
            row += '\x1e';
            attr.add(row);
            if (capturing && current == options.capture)
                *options.capture_text += "## " + part + "\n" + row + "\n";
            if (hash_geom && sqlite3_column_type(s.get(), n + 2) == SQLITE_BLOB) {
                const std::string_view blob(
                    static_cast<const char*>(sqlite3_column_blob(s.get(), n + 2)),
                    static_cast<std::size_t>(sqlite3_column_bytes(s.get(), n + 2)));
                if (!(options.empty_geometry_is_none && isEmptyWkb(wkbPayload(blob))))
                    geom.add(sha256Hex(wkbPayload(blob)));
            }
        }
        flush();
    }

    for (const char* table : kTextTables) {
        if (!tables.count(table))
            continue;
        for (const auto& [section, text_of] : readTextTable(db, table, simulation)) {
            const std::string body = options.sort_section_lines ? sortedLines(text_of) : text_of;
            parts[{"section", section}].attr[table] = sha256Hex(body);
            if (capturing &&
                options.capture == std::pair<std::string, std::string>{"section", section})
                *options.capture_text += std::string("## ") + table + "\n" + body + "\n";
        }
    }

    ObjectHashes out;
    for (auto& [key, p] : parts) {
        auto fold = [](const std::map<std::string, std::string>& tables_of) {
            std::string joined;
            for (const auto& [table, digest] : tables_of)
                joined += table + "=" + digest + "\n";
            return sha256Hex(joined);
        };
        out[key] = {p.geom.empty() ? std::string() : fold(p.geom), fold(p.attr)};
    }
    return out;
}

std::string modelHash(const ObjectHashes& objects) {
    // openswmm.mcp ledger/merkle.py without the salt: leaf = H(0x00 + line),
    // node = H(0x01 + left + right), an odd node is promoted, and the published root
    // commits to the leaf count: H(0x02 + count as 8 bytes big-endian + tree root).
    std::vector<std::string> level;
    level.reserve(objects.size());
    for (const auto& [key, h] : objects)
        level.push_back(rawOf(sha256Hex(std::string("\x00", 1) + key.first + "\x1f" + key.second +
                                        "\x1f" + h.geom + "\x1f" + h.attr)));
    while (level.size() > 1) {
        std::vector<std::string> next;
        for (std::size_t i = 0; i + 1 < level.size(); i += 2)
            next.push_back(rawOf(sha256Hex("\x01" + level[i] + level[i + 1])));
        if (level.size() % 2)
            next.push_back(level.back());
        level = std::move(next);
    }
    return sha256Hex("\x02" + beCount(objects.size()) + (level.empty() ? std::string() : level[0]));
}

void createSpikeSchema(sqlite3* db) {
    exec(db, R"SQL(
CREATE TABLE IF NOT EXISTS prov_snapshots (
  snapshot_id    TEXT PRIMARY KEY,
  model_hash     TEXT NOT NULL UNIQUE,
  schema_version TEXT NOT NULL,
  engine_version TEXT NOT NULL,
  object_count   INTEGER NOT NULL,
  created_at     TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS prov_object_hashes (
  snapshot_id TEXT NOT NULL REFERENCES prov_snapshots(snapshot_id) ON DELETE CASCADE,
  object_kind TEXT NOT NULL,
  object_id   TEXT NOT NULL,
  geom_hash   TEXT,
  attr_hash   TEXT NOT NULL,
  PRIMARY KEY (snapshot_id, object_kind, object_id)
) WITHOUT ROWID;
)SQL");
}

CommitResult commit(sqlite3* db, const std::string& simulation, int id_hex) {
    createSpikeSchema(db);
    const ObjectHashes objects = hashPartition(db, simulation);
    CommitResult result;
    result.model_hash = modelHash(objects);
    result.snapshot_id = "m:" + result.model_hash.substr(0, static_cast<std::size_t>(id_hex));
    result.objects = static_cast<int>(objects.size());
    {
        auto known = prepare(db, "SELECT 1 FROM prov_snapshots WHERE snapshot_id=?1");
        bindText(known.get(), 1, result.snapshot_id);
        if (sqlite3_step(known.get()) == SQLITE_ROW) {
            result.reused = true;
            return result;
        }
    }

    exec(db, "BEGIN IMMEDIATE");
    try {
        exec(db, "PRAGMA defer_foreign_keys=ON");
        // Hot start slots and climate rows reference their simulations row.
        auto parent =
            prepare(db, "INSERT INTO simulations (simulation_id, name, created_at, engine_version, "
                        "status) VALUES (?1, ?1, strftime('%Y-%m-%dT%H:%M:%SZ','now'), "
                        "coalesce((SELECT engine_version FROM simulations WHERE simulation_id=?2), "
                        "'unknown'), 'snapshot')");
        bindText(parent.get(), 1, result.snapshot_id);
        bindText(parent.get(), 2, simulation);
        stepDone(db, parent.get());

        const auto tables = existingTables(db);
        std::set<std::string> copied;
        std::vector<std::string> physical;
        for (const auto& spec : registry())
            physical.push_back(spec.table);
        for (const char* table : kTextTables)
            physical.push_back(table);
        for (const auto& table : physical) {
            if (!tables.count(table) || skipped(table) || !copied.insert(table).second)
                continue;
            std::string columns;
            auto info = prepare(db, "PRAGMA table_info(" + table + ")");
            while (sqlite3_step(info.get()) == SQLITE_ROW) {
                const std::string name = text(info.get(), 1);
                if (name != "fid" && name != "simulation_id")
                    columns += ", \"" + name + "\"";
            }
            auto copy = prepare(db, "INSERT INTO " + table + " (simulation_id" + columns +
                                        ") SELECT ?1" + columns + " FROM " + table +
                                        " WHERE simulation_id=?2 ORDER BY rowid");
            bindText(copy.get(), 1, result.snapshot_id);
            bindText(copy.get(), 2, simulation);
            stepDone(db, copy.get());
            result.rows += sqlite3_changes(db);
        }

        auto snapshot =
            prepare(db, "INSERT INTO prov_snapshots (snapshot_id, model_hash, schema_version, "
                        "hash_version, engine_version, object_count, created_at) "
                        "VALUES (?1, ?2, 'none', 1, "
                        "(SELECT engine_version FROM simulations WHERE simulation_id=?1), "
                        "?3, strftime('%Y-%m-%dT%H:%M:%SZ','now'))");
        bindText(snapshot.get(), 1, result.snapshot_id);
        bindText(snapshot.get(), 2, result.model_hash);
        sqlite3_bind_int(snapshot.get(), 3, result.objects);
        stepDone(db, snapshot.get());
        auto object = prepare(db, "INSERT INTO prov_object_hashes VALUES (?1, ?2, ?3, ?4, ?5)");
        for (const auto& [key, h] : objects) {
            sqlite3_reset(object.get());
            bindText(object.get(), 1, result.snapshot_id);
            bindText(object.get(), 2, key.first);
            bindText(object.get(), 3, key.second);
            if (h.geom.empty())
                sqlite3_bind_null(object.get(), 4);
            else
                bindText(object.get(), 4, h.geom);
            bindText(object.get(), 5, h.attr);
            stepDone(db, object.get());
        }
        exec(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    return result;
}

namespace {

/// Stored hashes of a snapshot partition, or a fresh scan of any other partition.
ObjectHashes hashesOf(sqlite3* db, const std::string& simulation) {
    if (existingTables(db).count("prov_object_hashes")) {
        auto s = prepare(db, "SELECT object_kind, object_id, geom_hash, attr_hash FROM "
                             "prov_object_hashes WHERE snapshot_id=?1");
        bindText(s.get(), 1, simulation);
        ObjectHashes out;
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            out[{text(s.get(), 0), text(s.get(), 1)}] = {text(s.get(), 2), text(s.get(), 3)};
        if (!out.empty())
            return out;
    }
    return hashPartition(db, simulation);
}

/// One differing row: its object, its sub-key and its typed column values.
struct Row {
    std::string kind, id, sub_key;
    std::vector<std::string> values;
};

} // namespace

std::vector<Change> compare(sqlite3* db, const std::string& from_id, const std::string& to_id) {
    registerFunctions(db);
    const ObjectHashes from = hashesOf(db, from_id), to = hashesOf(db, to_id);
    std::vector<Change> changes;
    std::vector<std::pair<std::string, std::string>> removed, added, modified;
    for (const auto& [key, h] : from) {
        const auto other = to.find(key);
        if (other == to.end()) {
            removed.push_back(key);
            continue;
        }
        if (other->second.geom != h.geom)
            changes.push_back({key.first, key.second, "moved", "", "geom", "", "", ""});
        if (other->second.attr != h.attr)
            modified.push_back(key);
    }
    for (const auto& [key, h] : to)
        if (!from.count(key))
            added.push_back(key);

    // A removal and an addition of one kind with identical hashes are a rename.
    for (auto r = removed.begin(); r != removed.end();) {
        const auto& old_hash = from.at(*r);
        auto match = added.end();
        int matches = 0;
        for (auto a = added.begin(); a != added.end(); ++a)
            if (a->first == r->first && to.at(*a).attr == old_hash.attr &&
                to.at(*a).geom == old_hash.geom) {
                match = a;
                ++matches;
            }
        if (matches == 1) {
            changes.push_back({match->first, match->second, "renamed", "", "", "", "", r->second});
            added.erase(match);
            r = removed.erase(r);
        } else {
            ++r;
        }
    }
    for (const auto& key : removed)
        changes.push_back({key.first, key.second, "removed", "", "", "", "", ""});
    for (const auto& key : added)
        changes.push_back({key.first, key.second, "added", "", "", "", "", ""});
    if (modified.empty())
        return changes;

    exec(db, "CREATE TEMP TABLE IF NOT EXISTS scn_mod (scn_kind TEXT NOT NULL, scn_id TEXT NOT "
             "NULL, PRIMARY KEY (scn_kind, scn_id)) WITHOUT ROWID");
    exec(db, "DELETE FROM temp.scn_mod");
    {
        auto insert = prepare(db, "INSERT INTO temp.scn_mod VALUES (?1, ?2)");
        for (const auto& key : modified) {
            sqlite3_reset(insert.get());
            bindText(insert.get(), 1, key.first);
            bindText(insert.get(), 2, key.second);
            stepDone(db, insert.get());
        }
    }

    const auto tables = existingTables(db);
    for (const auto& spec : registry()) {
        if (!tables.count(spec.table) || skipped(spec.table))
            continue;
        const TableQuery q = tableQuery(db, spec);
        const std::set<std::string> sub_key = splitList(spec.order_by);
        // Rows of the modified objects that the other side does not hold, by natural key.
        const std::string side = "SELECT " + q.select_list + " FROM " + spec.source +
                                 ", temp.scn_mod WHERE simulation_id=%s AND scn_kind=(" +
                                 spec.kind_expr + ") AND scn_id=(" + spec.id_expr + ")";
        auto differing = [&](const char* a, const char* b) {
            std::string sql = side;
            sql.replace(sql.find("%s"), 2, a);
            std::string other = side;
            other.replace(other.find("%s"), 2, b);
            auto s = prepare(db, sql + " EXCEPT " + other);
            bindText(s.get(), 1, from_id);
            bindText(s.get(), 2, to_id);
            std::vector<Row> rows;
            while (sqlite3_step(s.get()) == SQLITE_ROW) {
                Row row{text(s.get(), 0), text(s.get(), 1), "", {}};
                for (std::size_t c = 0; c < q.columns.size(); ++c) {
                    const auto found =
                        legacyNulls().find(std::string(spec.table) + "." + q.columns[c]);
                    row.values.push_back(
                        typed(s.get(), static_cast<int>(c) + 2,
                              found == legacyNulls().end() ? nullptr : found->second));
                    if (sub_key.count(q.columns[c]))
                        row.sub_key += display(row.values.back()) + " ";
                }
                rows.push_back(std::move(row));
            }
            return rows;
        };
        const std::vector<Row> old_rows = differing("?1", "?2"), new_rows = differing("?2", "?1");
        if (old_rows.empty() && new_rows.empty())
            continue;

        const std::string how = spec.compare;
        if (how == "ordered" || how == "text") {
            // One change per object: the row counts, or the text itself for a rule.
            std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> per;
            auto count = prepare(db, std::string("SELECT count(*) FROM ") + spec.source +
                                         " WHERE simulation_id=?1 AND (" + spec.kind_expr +
                                         ")=?2 AND (" + spec.id_expr + ")=?3");
            auto rows_of = [&](const std::string& simulation, const Row& row) {
                sqlite3_reset(count.get());
                bindText(count.get(), 1, simulation);
                bindText(count.get(), 2, row.kind);
                bindText(count.get(), 3, row.id);
                sqlite3_step(count.get());
                return std::to_string(sqlite3_column_int64(count.get(), 0)) + " rows";
            };
            for (const auto& row : old_rows)
                per[{row.kind, row.id}].first =
                    how == "text" ? display(row.values[0]) : rows_of(from_id, row);
            for (const auto& row : new_rows)
                per[{row.kind, row.id}].second =
                    how == "text" ? display(row.values[0]) : rows_of(to_id, row);
            for (const auto& [key, values] : per)
                changes.push_back({key.first, key.second, "modified", spec.table, "", values.first,
                                   values.second, ""});
            continue;
        }

        // Keyed rows: pair them by object and sub-key, then report each differing column.
        std::map<std::tuple<std::string, std::string, std::string>, const Row*> old_by_key;
        for (const auto& row : old_rows)
            old_by_key[{row.kind, row.id, row.sub_key}] = &row;
        for (const auto& row : new_rows) {
            const auto found = old_by_key.find({row.kind, row.id, row.sub_key});
            const std::string where = row.sub_key.empty() ? "" : "[" + row.sub_key + "] ";
            if (found == old_by_key.end()) {
                changes.push_back(
                    {row.kind, row.id, "modified", spec.table, where + "(row added)", "", "", ""});
                continue;
            }
            for (std::size_t c = 0; c < q.columns.size(); ++c)
                if (found->second->values[c] != row.values[c])
                    changes.push_back({row.kind, row.id, "modified", spec.table,
                                       where + q.columns[c], display(found->second->values[c]),
                                       display(row.values[c]), ""});
            old_by_key.erase(found);
        }
        for (const auto& [key, row] : old_by_key)
            changes.push_back(
                {row->kind, row->id, "modified", spec.table,
                 (row->sub_key.empty() ? "" : "[" + row->sub_key + "] ") + "(row removed)", "", "",
                 ""});
    }

    for (const char* table : kTextTables) {
        if (!tables.count(table))
            continue;
        const auto before = readTextTable(db, table, from_id),
                   after = readTextTable(db, table, to_id);
        auto lines = [](const std::string& body) {
            return std::to_string(std::count(body.begin(), body.end(), '\n')) + " lines";
        };
        for (const auto& key : modified) {
            if (key.first != "section")
                continue;
            const auto a = before.find(key.second), b = after.find(key.second);
            const std::string old_text = a == before.end() ? "" : a->second;
            const std::string new_text = b == after.end() ? "" : b->second;
            if (old_text != new_text)
                changes.push_back({"section", key.second, "modified", table, "", lines(old_text),
                                   lines(new_text), ""});
        }
    }
    return changes;
}

std::vector<std::string> unclassifiedTables(sqlite3* db) {
    std::set<std::string> known(runOutputTables().begin(), runOutputTables().end());
    for (const auto& spec : registry())
        known.insert(spec.table);
    for (const char* table : kTextTables)
        known.insert(table);
    std::vector<std::string> out;
    for (const auto& table : existingTables(db)) {
        if (known.count(table) || table.rfind("prov_", 0) == 0)
            continue;
        auto info = prepare(db, "PRAGMA table_info(\"" + table + "\")");
        while (sqlite3_step(info.get()) == SQLITE_ROW)
            if (text(info.get(), 1) == "simulation_id") {
                out.push_back(table);
                break;
            }
    }
    return out;
}

} // namespace openswmm::scn_spike
