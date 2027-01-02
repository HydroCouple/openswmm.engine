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
 * @file      ScenarioRegistry.cpp
 * @brief     The natural-key registry of the scenario provenance module.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioRegistry.hpp"
#include "GpkgUtils.hpp"

#include <set>

namespace openswmm::scn {

const std::vector<TableSpec>& registry() {
    // table, source, kind, id, row order, excluded columns, compare as, feature
    //
    // An object's hash labels each digest with its entry's position in this list, and stored
    // revisions hold those hashes: a new entry goes at the end, never between two others.
    static const std::vector<TableSpec> specs = {
        {"options", "options", "'option'", "key", "", "key", "columns", false},

        {"nodes", "nodes", "'node'", "node_id", "", "node_id", "columns", true},
        {"storages", "storages", "'node'", "node_id", "", "node_id", "columns", false},
        {"storage_polygons", "storage_polygons", "'node'", "node_id", "", "node_id", "columns",
         true},
        {"outfalls", "outfalls", "'node'", "node_id", "", "node_id", "columns", false},
        {"dividers", "dividers", "'node'", "node_id", "", "node_id", "columns", false},
        {"inflows", "inflows", "'node'", "node_id", "constituent", "node_id", "rows", false},
        {"dwf_inflows", "dwf_inflows", "'node'", "node_id", "constituent", "node_id", "rows",
         false},
        {"treatment", "treatment", "'node'", "node_id", "pollutant_id", "node_id", "rows", false},
        {"rdii_assignments", "rdii_assignments", "'node'", "node_name", "uh_name", "node_name",
         "rows", false},
        {"lid_nodes", "lid_nodes", "'node'", "node_id", "", "node_id", "columns", false},
        {"node_2d_coupling", "node_2d_coupling", "'node'", "node_id", "", "node_id", "columns",
         false},

        {"links", "links", "'link'", "link_id", "", "link_id", "columns", true},
        {"conduits", "conduits", "'link'", "link_id", "", "link_id", "columns", false},
        {"pumps", "pumps", "'link'", "link_id", "", "link_id", "columns", false},
        {"orifices", "orifices", "'link'", "link_id", "", "link_id", "columns", false},
        {"weirs", "weirs", "'link'", "link_id", "", "link_id", "columns", false},
        {"outlets", "outlets", "'link'", "link_id", "", "link_id", "columns", false},
        {"node_links", "node_links", "'link'", "link_id", "", "link_id", "columns", false},
        {"lid_node_outlets", "lid_node_outlets", "'link'", "link_id", "", "link_id", "columns",
         false},

        {"subcatchments", "subcatchments", "'subcatchment'", "subcatch_id", "", "subcatch_id",
         "columns", true},
        {"subcatch_routing", "subcatch_routing", "'subcatchment'", "subcatch_id", "", "subcatch_id",
         "columns", false},
        {"subcatch_coverages", "subcatch_coverages", "'subcatchment'", "subcatch_id", "landuse_id",
         "subcatch_id", "rows", false},
        {"subcatch_loadings", "subcatch_loadings", "'subcatchment'", "subcatch_id", "pollutant_id",
         "subcatch_id", "rows", false},
        {"subcatch_adjustments", "subcatch_adjustments", "'subcatchment'", "subcatch_id",
         "adjust_type", "subcatch_id", "rows", false},
        {"lid_usage", "lid_usage", "'subcatchment'", "subcatch_id", "fid", "subcatch_id", "ordered",
         false},

        {"rain_gages", "rain_gages", "'gage'", "gage_id", "", "gage_id", "columns", true},
        {"raingage_data", "raingage_data", "'gage'", "gage_id", "record_time", "gage_id", "ordered",
         false},

        {"curves", "curves", "'curve'", "curve_id", "ordinal", "curve_id", "ordered", false},
        {"input_timeseries", "input_timeseries", "'timeseries'", "series_id", "ordinal",
         "series_id", "ordered", false},
        {"patterns", "patterns", "'pattern'", "pattern_id", "ordinal", "pattern_id", "ordered",
         false},
        {"transects", "transects", "'transect'", "transect_id", "ordinal", "transect_id", "ordered",
         false},

        // One object per rule, by its RULE name; a second object keeps the order of the rules.
        {"control_rules", "control_rules", "'rule'", "scn_rule_name(rule_text)", "ordinal",
         "ordinal", "text", false},
        {"control_rules",
         "(SELECT simulation_id, ordinal, scn_rule_name(rule_text) AS rule FROM control_rules) AS x",
         "'rule'", "'#order'", "ordinal", "ordinal", "ordered", false},

        {"evaporation", "evaporation", "'climate'", "'evaporation'", "", "", "columns", false},
        {"climate_settings", "climate_settings", "'climate'", "'climate_settings'", "", "",
         "columns", false},
        {"climate_data", "climate_data", "'climate'", "'climate_data'", "record_date", "",
         "ordered", false},
        {"adjustments", "adjustments", "'adjustment'", "adjust_type", "", "adjust_type", "columns",
         false},
        {"snowpacks", "snowpacks", "'snowpack'", "snowpack_id", "surface_type", "snowpack_id",
         "rows", false},

        {"pollutants", "pollutants", "'pollutant'", "pollutant_id", "", "pollutant_id", "columns",
         false},
        {"landuses", "landuses", "'landuse'", "landuse_id", "", "landuse_id", "columns", false},
        {"buildup", "buildup", "'landuse'", "landuse_id", "pollutant_id", "landuse_id", "rows",
         false},
        {"washoff", "washoff", "'landuse'", "landuse_id", "pollutant_id", "landuse_id", "rows",
         false},

        {"lid_controls", "lid_controls", "'lid'", "lid_id", "layer_type", "lid_id", "rows", false},
        {"lid_node_layers", "lid_node_layers", "'lid'", "lid_id", "ordinal", "lid_id", "ordered",
         false},
        {"lid_layer_treatment", "lid_layer_treatment", "'lid'", "lid_id", "layer, pollutant",
         "lid_id", "rows", false},
        {"lid_richards_options", "lid_richards_options", "'lid'", "lid_id", "", "lid_id", "columns",
         false},
        {"lid_richards_materials", "lid_richards_materials", "'lid'", "lid_id", "layer", "lid_id",
         "rows", false},

        {"unit_hydrographs", "unit_hydrographs", "'hydrograph'", "uh_name", "fid", "uh_name",
         "ordered", false},
        {"rdii_decay", "rdii_decay", "'hydrograph'", "uh_name", "response", "uh_name", "rows",
         false},

        {"streets", "streets", "'street'", "street_id", "fid", "street_id", "ordered", false},
        {"inlets", "inlets", "'inlet'", "inlet_id", "fid", "inlet_id", "ordered", false},
        {"inlet_usage", "inlet_usage", "CASE host_kind WHEN 1 THEN 'node' ELSE 'link' END",
         "host_id", "fid", "host_id", "ordered", false},

        {"hotstart_slots", "hotstart_slots", "'hotstart'", "slot_name", "", "slot_name", "columns",
         false},
        {"hotstart_node_state", "hotstart_node_state", "'hotstart'", "slot_name", "node_id",
         "slot_name", "rows", false},
        {"hotstart_link_state", "hotstart_link_state", "'hotstart'", "slot_name", "link_id",
         "slot_name", "rows", false},
        {"hotstart_subcatch_state", "hotstart_subcatch_state", "'hotstart'", "slot_name",
         "subcatch_id", "slot_name", "rows", false},
        {"hotstart_node_pollutant_state", "hotstart_node_pollutant_state", "'hotstart'",
         "slot_name", "node_id, pollutant_id", "slot_name", "rows", false},
        {"hotstart_link_pollutant_state", "hotstart_link_pollutant_state", "'hotstart'",
         "slot_name", "link_id, pollutant_id", "slot_name", "rows", false},
        {"hotstart_subcatch_pollutant_state", "hotstart_subcatch_pollutant_state", "'hotstart'",
         "slot_name", "subcatch_id, pollutant_id", "slot_name", "rows", false},

        {"routing_interface_node", "routing_interface_node", "'interface'",
         "role || ':' || direction", "node_id, record_time", "role, direction", "ordered", false},
        {"routing_interface_subcatch", "routing_interface_subcatch", "'interface'",
         "role || ':' || direction", "subcatch_id, record_time", "role, direction", "ordered",
         false},
        {"routing_interface_gage", "routing_interface_gage", "'interface'",
         "role || ':' || direction", "gage_id, record_time", "role, direction", "ordered", false},
        {"routing_interface_node_pollutants", "routing_interface_node_pollutants", "'interface'",
         "role || ':' || direction", "node_id, record_time, pollutant_id", "role, direction",
         "ordered", false},

        {"mesh_2d_vertices", "mesh_2d_vertices", "'mesh'", "'mesh'", "vertex_idx", "", "ordered",
         false},
        {"mesh_2d_triangles", "mesh_2d_triangles", "'mesh'", "'mesh'", "tri_idx", "", "ordered",
         false},
        {"mesh_2d_quads", "mesh_2d_quads", "'mesh'", "'mesh'", "quad_idx", "", "ordered", false},
        {"mesh_2d_boundary_conditions", "mesh_2d_boundary_conditions", "'mesh'", "'mesh'",
         "tri_idx, edge", "", "ordered", false},
        {"mesh_2d_edge_conveyance", "mesh_2d_edge_conveyance", "'mesh'", "'mesh'", "v_from, v_to",
         "", "ordered", false},
        {"mesh_2d_vertex_coupling", "mesh_2d_vertex_coupling", "'mesh'", "'mesh'", "vertex_idx", "",
         "ordered", false},
        {"mesh_2d_triangle_coupling", "mesh_2d_triangle_coupling", "'mesh'", "'mesh'", "fid", "",
         "ordered", false},

        // Comments and extra attributes join the object they describe; the rest stand alone.
        {"model_properties", "model_properties",
         "CASE scope WHEN 'node' THEN 'node' WHEN 'link' THEN 'link' WHEN 'weir' THEN 'link' "
         "WHEN 'subcatch' THEN 'subcatchment' WHEN 'gage' THEN 'gage' "
         "WHEN 'pollutant' THEN 'pollutant' ELSE 'property' END",
         "CASE WHEN scope IN ('node','link','weir','subcatch','gage','pollutant') THEN object_id "
         "ELSE scope || ':' || object_id END",
         "scope, property", "object_id", "rows", false},

        // A file is known by its name; its position in the list is not part of it.
        {"external_input_files", "external_input_files", "'input_file'", "name", "file_index",
         "name, file_index", "columns", false},
        {"external_input_refs",
         "(SELECT r.simulation_id, r.ref_key, r.column_name, r.path, (SELECT f.name FROM "
         "external_input_files f WHERE f.simulation_id = r.simulation_id AND "
         "f.file_index = r.file_index) AS file_name FROM external_input_refs r) AS x",
         "'input_ref'", "ref_key", "", "ref_key", "columns", false},

        // Added after the first stored hashes: see the note at the top of the list.
        {"mesh_2d_refinement", "mesh_2d_refinement", "'mesh'", "'mesh'", "row_idx", "", "ordered",
         false},
    };
    return specs;
}

const std::vector<Reference>& references() {
    // kind named, table, column, row condition
    static const std::vector<Reference> refs = {
        {"node", "links", "from_node", ""},
        {"node", "links", "to_node", ""},
        {"node", "node_links", "from_node", ""},
        {"node", "node_links", "to_node", ""},
        {"node", "subcatchments", "outlet_node", ""},
        {"node", "subcatch_routing", "outlet_node", ""},
        {"node", "lid_usage", "drain_to", ""},
        {"node", "inlet_usage", "capture_node", ""},
        {"node", "mesh_2d_triangles", "coupled_node", ""},
        {"node", "mesh_2d_quads", "coupled_node", ""},
        {"node", "mesh_2d_vertex_coupling", "node_id", ""},
        {"node", "mesh_2d_triangle_coupling", "node_id", ""},
        {"node", "hotstart_node_state", "node_id", ""},
        {"node", "hotstart_node_pollutant_state", "node_id", ""},
        {"node", "routing_interface_node", "node_id", ""},
        {"node", "routing_interface_node_pollutants", "node_id", ""},

        {"link", "dividers", "divider_link", ""},
        {"link", "hotstart_link_state", "link_id", ""},
        {"link", "hotstart_link_pollutant_state", "link_id", ""},

        {"subcatchment", "subcatchments", "outlet_subcatch", ""},
        {"subcatchment", "subcatch_routing", "outlet_subcatch", ""},
        {"subcatchment", "outfalls", "route_to", ""},
        {"subcatchment", "snowpacks", "removal_subcatch", ""},
        {"subcatchment", "lid_usage", "drain_to", ""},
        {"subcatchment", "hotstart_subcatch_state", "subcatch_id", ""},
        {"subcatchment", "hotstart_subcatch_pollutant_state", "subcatch_id", ""},
        {"subcatchment", "routing_interface_subcatch", "subcatch_id", ""},

        {"gage", "subcatchments", "rain_gage", ""},
        {"gage", "unit_hydrographs", "gage_name", ""},
        {"gage", "routing_interface_gage", "gage_id", ""},

        {"curve", "links", "xsect_curve", "xsect_shape IN ('CUSTOM','POLYGON')"},
        {"curve", "pumps", "pump_curve", ""},
        {"curve", "storages", "curve_name", ""},
        {"curve", "dividers", "curve_name", ""},
        {"curve", "outlets", "rating_curve", ""},
        {"curve", "inlets", "curve_id", ""},
        {"transect", "links", "xsect_curve", "xsect_shape = 'IRREGULAR'"},
        {"street", "links", "xsect_curve", "xsect_shape = 'STREET'"},
        {"timeseries", "inflows", "timeseries", ""},
        {"timeseries", "rain_gages", "source_name", "data_source = 'TIMESERIES'"},
        {"pattern", "inflows", "pattern", ""},
        {"pattern", "dwf_inflows", "pat1", ""},
        {"pattern", "dwf_inflows", "pat2", ""},
        {"pattern", "dwf_inflows", "pat3", ""},
        {"pattern", "dwf_inflows", "pat4", ""},
        {"pattern", "subcatch_adjustments", "pattern_id", ""},

        {"landuse", "subcatch_coverages", "landuse_id", ""},
        {"pollutant", "pollutants", "co_pollutant", ""},
        {"pollutant", "subcatch_loadings", "pollutant_id", ""},
        {"pollutant", "treatment", "pollutant_id", ""},
        {"pollutant", "buildup", "pollutant_id", ""},
        {"pollutant", "washoff", "pollutant_id", ""},
        {"pollutant", "lid_layer_treatment", "pollutant", ""},
        {"pollutant", "inflows", "constituent", ""},
        {"pollutant", "dwf_inflows", "constituent", ""},
        {"pollutant", "hotstart_node_pollutant_state", "pollutant_id", ""},
        {"pollutant", "hotstart_link_pollutant_state", "pollutant_id", ""},
        {"pollutant", "hotstart_subcatch_pollutant_state", "pollutant_id", ""},
        {"pollutant", "routing_interface_node_pollutants", "pollutant_id", ""},
        {"lid", "lid_usage", "lid_id", ""},
        {"lid", "lid_nodes", "lid_id", ""},
        {"hydrograph", "rdii_assignments", "uh_name", ""},
        {"inlet", "inlet_usage", "inlet_id", ""},
    };
    return refs;
}

const std::vector<std::string>& textTables() {
    static const std::vector<std::string> tables = {"model_supplement",
                                                    "surface_ownership_2d_input"};
    return tables;
}

const std::vector<std::string>& runOutputTables() {
    static const std::vector<std::string> tables = {
        "simulations",       "result_timeseries",     "result_summary",
        "restart_records",   "restart_record_chunks", "result_control_actions",
        "result_run_events", "result_runs",           "result_objects",
        "result_steps",      "result_blocks",         "result_part_summary"};
    return tables;
}

std::vector<std::string> modelTables() {
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& spec : registry())
        if (seen.insert(spec.table).second)
            out.emplace_back(spec.table);
    for (const auto& table : textTables())
        out.push_back(table);
    return out;
}

std::vector<std::string> unclassifiedTables(sqlite3* db) {
    std::set<std::string> known(runOutputTables().begin(), runOutputTables().end());
    for (const auto& table : modelTables())
        known.insert(table);
    std::vector<std::string> out;
    auto tables = gpkg::prepare(db, "SELECT name FROM sqlite_master WHERE type='table' "
                                    "ORDER BY name");
    while (sqlite3_step(tables.get()) == SQLITE_ROW) {
        const std::string table = gpkg::column_text(tables.get(), 0);
        if (known.count(table) || table.rfind("prov_", 0) == 0)
            continue;
        auto info = gpkg::prepare(db, "PRAGMA table_info(\"" + table + "\")");
        while (sqlite3_step(info.get()) == SQLITE_ROW)
            if (gpkg::column_text(info.get(), 1) == "simulation_id") {
                out.push_back(table);
                break;
            }
    }
    return out;
}

} // namespace openswmm::scn
