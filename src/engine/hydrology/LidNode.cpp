// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      LidNode.cpp
 * @brief     Layered LID node storage, water exchange, and lifecycle operations.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "core/ProcessPerf.hpp"
#include "LidNode.hpp"
#include "LidNodeRichardsState.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../input/InputParseUtils.hpp"
#include "../input/Tokenizer.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace openswmm::lidnode {
bool readNumber(const std::string& tok, double& v) {
    double x = 0.0;
    if (tok.empty() || !input::parse_double_strict(tok, x) || !std::isfinite(x))
        return false;
    v = x;
    return true;
}
bool readWhole(const std::string& tok, int lo, int hi, int& v) {
    double x = 0.0;
    if (!readNumber(tok, x) || x != std::floor(x) || x < lo || x > hi)
        return false;
    v = static_cast<int>(x);
    return true;
}
namespace {
/**
 * @brief Read the project rain-depth conversion factor from native feet.
 *
 * @param[in] ctx Context with a valid flow_units enum selecting US or SI conversion.
 * @return Display rain-depth units per native ft, used to convert authored layer thickness to
 *     hydraulic geometry.
 */
double rainDepth(const SimulationContext& ctx) {
    return ucf::Ucf[ucf::RAINDEPTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
}
/**
 * @brief Identify the sole assigned node-LID endpoint of a hydraulic link.
 *
 * Tests configuration assignment, not whether physical cells have been initialized.
 *
 * @param[in] ctx Resolved link/subtype/LID assignment stores.
 * @param[in] link Global link index; invalid values return -1.
 * @return Endpoint node index only when exactly one end has an assigned LID control; -1 for
 *     absent/ambiguous ends.
 */
int outletNode(const SimulationContext& ctx, int link) {
    if (link < 0 || link >= ctx.n_links())
        return -1;
    int found = -1;
    for (int node : {ctx.links.node1[link], ctx.links.node2[link]}) {
        const int r = ctx.node_subtypes.storage_row(node);
        if (r >= 0 && ctx.node_subtypes.storages.lid[r].control >= 0) {
            if (found >= 0)
                return -1; // three-column grammar is ambiguous for two LID ends
            found = node;
        }
    }
    return found;
}
/**
 * @brief Resolve a one-based physical layer interface above the bottom of an authored stack.
 *
 * Uses full thickness minus preceding layer depths; no native-unit conversion or stack validation.
 *
 * @param[in] stack Authored top-to-bottom layer rows with valid nonnegative thicknesses.
 * @param[in] layer One-based physical layer number; BOTTOM boundary rows do not count.
 * @param[in] top True selects selected layer top, false its bottom.
 * @return Height above stack bottom in its authored rain-depth unit, or -1 for an absent layer.
 */
double anchorHeight(const std::vector<LidNodeLayer>& stack, int layer, bool top) {
    int n = 0;
    double total = thickness(stack), down = 0.0;
    for (const auto& l : stack) {
        if (l.kind == LidNodeLayerKind::Bottom)
            continue;
        ++n;
        if (n == layer)
            return total - down - (top ? 0.0 : l.params[0]);
        down += l.params[0];
    }
    return -1.0;
}
}
std::vector<LidNodeLayer> layers(const SimulationContext& ctx, int control) {
    const auto& c = ctx.lid_controls;
    if (control < 0 || control >= c.count())
        return {};
    const auto& type = c.lid_type[control];
    if (type == "NODE")
        return control < static_cast<int>(c.node_layers.size()) ? c.node_layers[control]
                                                                : std::vector<LidNodeLayer>{};
    if (type != "BC" && type != "RG" && type != "IT" && type != "PP")
        return {};
    std::vector<LidNodeLayer> out;
    const auto& s = c.surface[control];
    if (s[0] > 0.0)
        out.push_back({LidNodeLayerKind::Surface, {s[0], s[1]}});
    // Pavement void ratio is converted once; impermeable paver fraction reduces
    // available pore space. Its hydraulic layer remains above the soil.
    const auto& p = c.pavement[control];
    if (type == "PP" && p[0] > 0.0)
        out.push_back(
            {LidNodeLayerKind::Aggregate, {p[0], p[1] / (1.0 + p[1]) * (1.0 - p[2]), p[3]}});
    const auto& m = c.soil[control];
    if (m[0] > 0.0)
        out.push_back({LidNodeLayerKind::Media, m});
    const auto& g = c.storage[control];
    if (g[0] > 0.0) {
        // Standard storage K is native-soil seepage, not gravel conductivity.
        // Use effectively free drainage within the aggregate.
        out.push_back({LidNodeLayerKind::Aggregate, {g[0], g[1] / (1.0 + g[1]), 1.e12}});
        out.push_back({LidNodeLayerKind::Bottom, {g[2], g[3]}});
    }
    return out;
}
bool validLayer(const LidNodeLayer& l) {
    const auto& p = l.params;
    for (double v : p)
        if (!std::isfinite(v) || v < 0.0)
            return false;
    const int used = l.kind == LidNodeLayerKind::Media       ? 7
                     : l.kind == LidNodeLayerKind::Aggregate ? 3
                                                             : 2;
    for (int i = used; i < 7; ++i)
        if (p[i] != 0.0)
            return false;
    switch (l.kind) {
    case LidNodeLayerKind::Surface:
        return p[0] > 0.0 && p[1] < 1.0;
    case LidNodeLayerKind::Media:
        return p[0] > 0.0 && p[1] > 0.0 && p[1] <= 1.0 && p[3] < p[2] && p[2] < p[1];
    case LidNodeLayerKind::Aggregate:
        return p[0] > 0.0 && p[1] > 0.0 && p[1] <= 1.0;
    case LidNodeLayerKind::Bottom:
        return true;
    }
    return false;
}
std::string validateStack(const std::vector<LidNodeLayer>& stack) {
    bool porous = false;
    for (std::size_t i = 0; i < stack.size(); ++i) {
        const auto& l = stack[i];
        if (!validLayer(l))
            return "invalid layer parameters at row " + std::to_string(i + 1);
        if (l.kind == LidNodeLayerKind::Surface && i != 0)
            return "SURFACE must occur once, first";
        if (l.kind == LidNodeLayerKind::Bottom && i + 1 != stack.size())
            return "BOTTOM must occur once, last";
        porous |= l.kind == LidNodeLayerKind::Media || l.kind == LidNodeLayerKind::Aggregate;
    }
    if (!porous)
        return "at least one MEDIA or AGGREGATE layer is required";
    if (stack.front().flow.enabled) {
        if (stack.front().kind != LidNodeLayerKind::Surface)
            return "Richards requires a SURFACE ponding layer";
        if (!richards::valid(stack.front().flow))
            return "invalid Richards numerical options";
        for (const auto& l : stack)
            if (l.kind == LidNodeLayerKind::Media || l.kind == LidNodeLayerKind::Aggregate) {
                if (!richards::valid(l.retention, l.params[1]))
                    return "Richards requires valid retention and specific storage on every porous layer";
                if (l.kind == LidNodeLayerKind::Media && l.retention.theta_r >= l.params[3])
                    return "Richards residual water content must be below the media wilting point";
            }
    }
    return "";
}
double thickness(const std::vector<LidNodeLayer>& stack) {
    double d = 0.0;
    for (const auto& l : stack)
        if (l.kind != LidNodeLayerKind::Bottom)
            d += l.params[0];
    return d;
}
void readNodes(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Each token is checked as it is read, a refusal naming it with legacy's code; a node or
    // control not yet read defers the row, and one never read is ERROR 209 naming it at the
    // row (benchmarks #10 P9b). Each row's errors are located at its line.
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto t = input::Tokenizer::tokenize(line);
        if (t.empty())
            continue;
        if (t.size() < 3) {
            ctx.errors.push_back(input::token_error(
                ERR_ITEMS, "", "[LID_NODES] expects NODE LID_CONTROL SATURATION [BOTTOM mode]"));
            continue;
        }
        double sat = 0.0;
        if (!readNumber(t[2], sat) || sat < 0.0 || sat > 100.0) {
            ctx.errors.push_back(
                input::token_error(ERR_NUMBER, t[2], "[LID_NODES] SATURATION (0..100 percent)"));
            continue;
        }
        LidNodeBottom bottom = LidNodeBottom::Current;
        if (t.size() > 3) {
            if (input::Tokenizer::to_upper(t[3]) != "BOTTOM") {
                ctx.errors.push_back(input::token_error(ERR_KEYWORD, t[3], "[LID_NODES] BOTTOM"));
                continue;
            }
            if (t.size() < 5) {
                ctx.errors.push_back(input::token_error(
                    ERR_ITEMS, "", "[LID_NODES] BOTTOM needs CURRENT, SEALED or MESH_AQUIFER"));
                continue;
            }
            const auto mode = input::Tokenizer::to_upper(t[4]);
            if (mode == "SEALED")
                bottom = LidNodeBottom::Sealed;
            else if (mode == "MESH_AQUIFER")
                bottom = LidNodeBottom::MeshAquifer;
            else if (mode != "CURRENT") {
                ctx.errors.push_back(input::token_error(
                    ERR_KEYWORD, t[4],
                    "[LID_NODES] BOTTOM mode (CURRENT, SEALED or MESH_AQUIFER)"));
                continue;
            }
            if (t.size() > 5) {
                ctx.errors.push_back("[LID_NODES] too many items: " + line);
                continue;
            }
        }
        const int n = ctx.node_names.find(t[0]), c = ctx.lid_names.find(t[1]);
        if (n < 0 || c < 0) {
            ctx.defer_row("LID_NODES", line, n < 0 ? 0 : 1);
            continue;
        }
        const int r = ctx.node_subtypes.storage_row(n);
        if (r < 0) {
            ctx.errors.push_back("[LID_NODES] requires a storage node: " + t[0]);
            continue;
        }
        auto& config = ctx.node_subtypes.storages.lid[r];
        if (config.control >= 0) {
            ctx.errors.push_back("[LID_NODES] duplicate assignment: " + t[0]);
            continue;
        }
        config = {c, sat, bottom};
    }
}
void readOutlets(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // As readNodes: each token named with legacy's code, the link looked up after every
    // section is read (benchmarks #10 P9b).
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto t = input::Tokenizer::tokenize(line);
        if (t.empty())
            continue;
        if (t.size() < 3) {
            ctx.errors.push_back(input::token_error(
                ERR_ITEMS, "", "[LID_NODE_OUTLETS] expects LINK LAYER TOP|BOTTOM"));
            continue;
        }
        int layer = 0;
        if (!readWhole(t[1], 1, std::numeric_limits<int>::max(), layer)) {
            ctx.errors.push_back(input::token_error(
                ERR_NUMBER, t[1], "[LID_NODE_OUTLETS] LAYER (a whole number >= 1)"));
            continue;
        }
        const std::string pos = input::Tokenizer::to_upper(t[2]);
        if (pos != "TOP" && pos != "BOTTOM") {
            ctx.errors.push_back(input::token_error(ERR_KEYWORD, t[2],
                                                    "[LID_NODE_OUTLETS] position (TOP or BOTTOM)"));
            continue;
        }
        if (t.size() > 3) {
            ctx.errors.push_back("[LID_NODE_OUTLETS] too many items: " + line);
            continue;
        }
        int link = ctx.link_names.find(t[0]);
        if (link < 0) {
            ctx.defer_row("LID_NODE_OUTLETS", line, 0);
            continue;
        }
        auto& out = ctx.lid_node_outlets;
        if (std::any_of(out.begin(), out.end(), [link](const auto& a) { return a.link == link; })) {
            ctx.errors.push_back("[LID_NODE_OUTLETS] duplicate LID outlet anchor: " + t[0]);
            continue;
        }
        out.push_back({link, layer, pos == "TOP"});
    }
}
// Weirs and rating outlets keep their physical crest in subtype tables,
// not links.offset1. All LID coupling must use that actual port elevation.
double portOffset(const SimulationContext& ctx, int link, int node) {
    double offset = ctx.links.offset1[link];
    const int wr = ctx.link_subtypes.weir_row(link), out = ctx.link_subtypes.outlet_row(link);
    if (wr >= 0)
        offset = ctx.link_subtypes.weirs.crest_height[wr];
    else if (out >= 0)
        offset = ctx.link_subtypes.outlets.crest_height[out];
    else
        return ctx.links.node1[link] == node ? offset : ctx.links.offset2[link];
    // Keep a crest authored relative to its own node exact. Adding its datum
    // before subtracting the same datum can move an interface by one ULP.
    return offset + (ctx.nodes.invert_elev[ctx.links.node1[link]] - ctx.nodes.invert_elev[node]);
}
void validate(SimulationContext& ctx) {
    for (int c = 0; c < ctx.lid_controls.count(); ++c) {
        if (ctx.lid_controls.lid_type[c] != "NODE")
            continue;
        for (const auto& layer : layers(ctx, c))
            for (const auto& rule : layer.treatment) {
                std::string diagnostic;
                if (!validTreatment(ctx, rule, diagnostic))
                    ctx.errors.push_back("LID treatment: " + diagnostic);
            }
        auto error = validateStack(layers(ctx, c));
        if (!error.empty())
            ctx.errors.push_back("LID control " + ctx.lid_controls.names[c] + ": " + error);
    }
    const auto& st = ctx.node_subtypes.storages;
    const bool has_lid =
        std::any_of(st.lid.begin(), st.lid.end(), [](const auto& c) { return c.control >= 0; });
    if (has_lid && ctx.options.routing_model != RoutingModel::DYNWAVE)
        ctx.errors.push_back("LID storage nodes require FLOW_ROUTING DYNWAVE");
    if (has_lid && ctx.n_pollutants() > 0 &&
        ctx.options.quality_solver != QualitySolverKind::LEGACY)
        ctx.errors.push_back("LID layer pollutant routing requires QUALITY_SOLVER LEGACY");
    for (int r = 0; r < st.count(); ++r) {
        const auto& cfg = st.lid[r];
        if (cfg.control < 0)
            continue;
        const int n = st.node_idx[r];
        const auto stack = layers(ctx, cfg.control);
        const auto error = validateStack(stack);
        if (!error.empty()) {
            ctx.errors.push_back("LID node " + ctx.node_names.name_of(n) + ": " + error);
            continue;
        }
        const bool mesh_heat =
            ctx.options.heat_transport && cfg.bottom == LidNodeBottom::MeshAquifer;
        if (stack.front().flow.enabled &&
            (ctx.options.water_age || (ctx.options.heat_transport && !mesh_heat)))
            ctx.errors.push_back(
                "Richards LID node " + ctx.node_names.name_of(n) +
                ": water age and MSX require porous-cell transport adapters; heat is supported only for a qualified Mesh Richards/groundwater route");
        // Physics review E9/E12 (2026-10-15): reaction species have no layer
        // adapter. They mixed as a plain tank that bypassed retained cells,
        // ports and layer treatment, and capture removed their water but not
        // their mass, so a decaying species could end above its source.
        else if (ctx.reactions.configured &&
                 (!ctx.reactions.lid_enabled(cfg.control) ||
                  ctx.options.quality_solver != QualitySolverKind::LEGACY ||
                  cfg.bottom == LidNodeBottom::MeshAquifer ||
                  std::any_of(ctx.reactions.species_is_wall.begin(),
                              ctx.reactions.species_is_wall.end(), [](auto v) { return v != 0; })))
            ctx.errors.push_back(
                "LID node " + ctx.node_names.name_of(n) +
                ": reaction species require an explicit [REACTION_LIDS] porous-cell transport adapter, BULK species, LEGACY quality and a non-Mesh bottom");
        const double d = thickness(stack) / rainDepth(ctx);
        if (std::abs(d - ctx.nodes.full_depth[n]) > 1.e-7 * std::max(1.0, d))
            ctx.errors.push_back("LID node " + ctx.node_names.name_of(n) +
                                 ": MaxDepth must equal the sum of layer thicknesses");
        if (ctx.lid_controls.lid_type[cfg.control] != "NODE") {
            const auto& surf = ctx.lid_controls.surface[cfg.control];
            const auto& drain = ctx.lid_controls.drain[cfg.control];
            if (surf[2] != 0.0 || surf[3] != 0.0 || surf[4] != 0.0 ||
                std::any_of(drain.begin(), drain.end(), [](double v) { return v != 0.0; }))
                ctx.warnings.push_back(
                    "LID node " + ctx.node_names.name_of(n) +
                    ": surface roughness/slopes and DRAIN parameters are ignored; use hydraulic links");
        }
    }
    for (const auto& anchor : ctx.lid_node_outlets) {
        const int n = outletNode(ctx, anchor.link);
        if (n < 0) {
            ctx.errors.push_back("LID outlet anchor requires exactly one LID endpoint");
            continue;
        }
        const int r = ctx.node_subtypes.storage_row(n);
        const double h = anchorHeight(layers(ctx, st.lid[r].control), anchor.layer, anchor.top);
        if (h < 0.0) {
            ctx.errors.push_back("LID outlet anchor layer is outside the stack");
            continue;
        }
        const double offset = portOffset(ctx, anchor.link, n);
        if (std::abs(offset - h / rainDepth(ctx)) > 1.e-7)
            ctx.warnings.push_back("LID outlet " + ctx.link_names.name_of(anchor.link) +
                                   ": offset does not match the anchored layer interface");
    }
}
void sync(SimulationContext& ctx, int control) {
    const auto stack = layers(ctx, control);
    if (!validateStack(stack).empty())
        return;
    const double d = thickness(stack) / rainDepth(ctx);
    auto& st = ctx.node_subtypes.storages;
    for (int r = 0; r < st.count(); ++r)
        if (st.lid[r].control == control) {
            st.lid_state[r] = {};
            const int n = st.node_idx[r];
            ctx.nodes.set_full_depth(n, d);
            ctx.nodes.full_volume[n] = 0.0; // derived geometry must be recomputed at initialize
        }
    for (const auto& a : ctx.lid_node_outlets) {
        const int n = outletNode(ctx, a.link), r = ctx.node_subtypes.storage_row(n);
        if (r < 0 || st.lid[r].control != control)
            continue;
        const double h = anchorHeight(stack, a.layer, a.top);
        if (h < 0.0)
            continue;
        const double elevation = ctx.nodes.invert_elev[n] + h / rainDepth(ctx);
        const int wr = ctx.link_subtypes.weir_row(a.link),
                  out = ctx.link_subtypes.outlet_row(a.link);
        if (wr >= 0)
            ctx.link_subtypes.weirs.crest_height[wr] =
                elevation - ctx.nodes.invert_elev[ctx.links.node1[a.link]];
        else if (out >= 0)
            ctx.link_subtypes.outlets.crest_height[out] =
                elevation - ctx.nodes.invert_elev[ctx.links.node1[a.link]];
        else
            (ctx.links.node1[a.link] == n ? ctx.links.offset1[a.link] : ctx.links.offset2[a.link]) =
                h / rainDepth(ctx);
    }
}
} // namespace openswmm::lidnode

// Conservative operator split: retained moisture is stored once in cells;
// node.volume contains mobile, hydraulically connected water. The hydraulic
// capacity of a slice is its pore volume minus retained moisture. Internal
// transfers change these two stores by equal and opposite amounts.
#include "../hydraulics/Node.hpp"
namespace openswmm::lidnode {
bool active(const SimulationContext& ctx, int node) {
    int r = ctx.node_subtypes.storage_row(node);
    return r >= 0 && !ctx.node_subtypes.storages.lid_state[r].cells.empty();
}
double heldVolume(const SimulationContext& ctx, int node) {
    int r = ctx.node_subtypes.storage_row(node);
    return r >= 0 ? ctx.node_subtypes.storages.lid_state[r].held_volume : 0.0;
}
namespace {
// Mean deficit in Green-Ampt's finite upper zone, including partially
// submerged cells. Moisture below the hydraulic water table is porosity;
// retained theta alone is not the physical saturation of that region.
/**
 * @brief Compute the exposed finite Green-Ampt upper-zone moisture deficit.
 *
 * Only the entry authored layer participates. Submerged portions contribute zero deficit because
 * physical moisture there is saturated, rather than merely the retained theta. No state changes.
 *
 * @param[in] state Initialized ordinary LID cells and infiltration entry/history; entry index valid
 *     when nonnegative.
 * @param[in] head Native hydraulic water-table height in ft above the column bottom.
 * @return Empty pore volume divided by geometric upper-zone volume, dimensionless; zero without an
 *     entry or geometric zone.
 */
double infiltrationDeficit(const LidNodeState& state, double head) {
    if (state.infiltration_cell < 0)
        return 0.0;
    const auto& entry = state.cells[state.infiltration_cell];
    const double bottom = entry.top - state.surface_infil.Lu;
    double empty = 0.0, geometric = 0.0;
    for (const auto& cell : state.cells) {
        if (cell.layer != entry.layer)
            continue;
        const double lo = std::max(bottom, cell.bottom);
        const double hi = std::min(entry.top, cell.top);
        const double dz = std::max(0.0, hi - lo);
        geometric += cell.area * dz;
        empty += cell.area * std::max(0.0, hi - std::max(lo, head)) *
                 std::max(0.0, cell.porosity - cell.theta);
    }
    return geometric > 0.0 ? empty / geometric : 0.0;
}
/**
 * @brief Reconcile Green-Ampt memory with accepted backwater/port wetting and recession.
 *
 * Rising/submerged head reduces IMD and raises upper-zone water without counting it as cumulative
 * surface infiltration. Full inundation resets the downward front; recession reconstructs an
 * approximate exposed deficit/front from remaining physical moisture. Updates infiltration_head and
 * selected Green-Ampt fields; no water volume is moved here.
 *
 * @param[in,out] state Ordinary LID physical moisture and surface infiltration history; no-op
 *     without an entry.
 * @param[in] head Current native water-table head in ft.
 * @param[in] port_wetting True when accepted positive ports wetted the infiltration layer without
 *     downward surface entry.
 */
void reconcileInfiltration(LidNodeState& state, double head, bool port_wetting) {
    if (state.infiltration_cell < 0)
        return;
    auto& ga = state.surface_infil;
    const auto& entry = state.cells[state.infiltration_cell];
    const double tolerance =
        32 * std::numeric_limits<double>::epsilon() * std::max(1.0, std::abs(entry.top));
    const bool submerged = head >= entry.top - tolerance;
    const bool previously_submerged = state.infiltration_head >= entry.top - tolerance;
    const double deficit = submerged ? 0.0 : infiltrationDeficit(state, head);
    const double wet = std::clamp((ga.IMDmax - deficit) * ga.Lu, 0.0, ga.Fumax);
    if (head > state.infiltration_head + 1.e-12 || port_wetting) {
        // Backwater/port wetting is not cumulative surface infiltration.
        ga.IMD = std::min(ga.IMD, deficit);
        ga.Fu = std::max(ga.Fu, wet);
        if (submerged) {
            ga.IMD = 0.0;
            ga.Fu = ga.Fumax;
            ga.F = 0.0;
            ga.saturated = true;
        }
    }
    if (!submerged &&
        (previously_submerged || (head < state.infiltration_head - 1.e-12 && ga.F == 0.0))) {
        // Complete inundation erased the old downward front. Recession starts
        // a new approximate front from the remaining physical moisture. Keep
        // tracking gradual recession until accepted surface entry starts it;
        // the first crossing alone has an almost-zero exposed deficit.
        ga.IMD = deficit;
        ga.Fu = wet;
        ga.F = 0.0;
        ga.saturated = false;
    }
    state.infiltration_head = head;
}
}
void initializeInfiltration(SimulationContext& ctx, int node) {
    const int r = ctx.node_subtypes.storage_row(node);
    auto& state = ctx.node_subtypes.storages.lid_state[r];
    state.surface_infil = {};
    state.infiltration_cell = -1;
    state.infiltration_head = ctx.nodes.depth[node];
    if (state.cells.size() < 2 || state.cells[0].kind != LidNodeLayerKind::Surface ||
        state.cells[1].kind != LidNodeLayerKind::Media || state.cells[1].conductivity <= 0.0)
        return;
    state.infiltration_cell = 1;
    const auto& entry = state.cells[1];
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    infil::grnampt_init(state.surface_infil, entry.suction * rainDepth(ctx),
                        entry.conductivity * ucf::Ucf[ucf::RAINFALL][us],
                        entry.porosity - entry.wilting_point, ctx.options);
    // The empirical recovery zone cannot extend past this authored media.
    double bottom = entry.bottom;
    for (const auto& cell : state.cells)
        if (cell.layer == entry.layer)
            bottom = std::min(bottom, cell.bottom);
    auto& ga = state.surface_infil;
    ga.Lu = std::min(ga.Lu, entry.top - bottom);
    ga.Fumax = ga.IMDmax * ga.Lu;
    ga.IMD = infiltrationDeficit(state, ctx.nodes.depth[node]);
    ga.Fu = std::clamp((ga.IMDmax - ga.IMD) * ga.Lu, 0.0, ga.Fumax);
    ga.saturated = ctx.nodes.depth[node] >= entry.top;
}
void initialize(SimulationContext& ctx) {
    auto& st = ctx.node_subtypes.storages;
#ifndef OPENSWMM_HAS_2D
    for (int r = 0; r < st.count(); ++r)
        if (st.lid[r].control >= 0 && st.lid[r].bottom == LidNodeBottom::MeshAquifer) {
            ctx.errors.push_back(
                "LID node " + ctx.node_names.name_of(st.node_idx[r]) +
                ": MESH_AQUIFER bottom requires a build with the 2D groundwater solver");
            return;
        }
#endif
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double rd = rainDepth(ctx), rf = ucf::Ucf[ucf::RAINFALL][us];
    for (int r = 0; r < st.count(); ++r) {
        st.lid_state[r] = {};
        if (st.lid[r].control < 0)
            continue;
        const int n = st.node_idx[r];
        ctx.nodes.full_volume[n] = 0.0;
        const auto stack = layers(ctx, st.lid[r].control);
        if (!validateStack(stack).empty())
            continue;
        double top = thickness(stack) / rd;
        std::vector<LidNodeCell> cells;
        int layer = 0;
        for (const auto& l : stack) {
            if (l.kind == LidNodeLayerKind::Bottom)
                continue;
            ++layer;
            const int count = stack.front().flow.enabled && (l.kind == LidNodeLayerKind::Media ||
                                                             l.kind == LidNodeLayerKind::Aggregate)
                                  ? stack.front().flow.cells_per_layer
                              : l.kind == LidNodeLayerKind::Media ? 5
                                                                  : 1;
            const double dz = l.params[0] / rd / count;
            for (int i = 0; i < count; ++i) {
                LidNodeCell c;
                c.top = top;
                c.bottom = std::max(0.0, top - dz);
                c.kind = l.kind;
                c.layer = layer;
                // No runtime cells have been installed yet, so these calls
                // evaluate the authored geometric storage relation.
                const double vtop =
                    node::getVolume(ctx.nodes, n, c.top, &ctx.tables, us, &ctx.node_subtypes);
                const double vbottom =
                    node::getVolume(ctx.nodes, n, c.bottom, &ctx.tables, us, &ctx.node_subtypes);
                c.geometric_volume = std::max(0.0, vtop - vbottom);
                c.area = c.geometric_volume / dz;
                c.porosity = l.kind == LidNodeLayerKind::Surface ? 1.0 - l.params[1] : l.params[1];
                if (l.kind == LidNodeLayerKind::Media) {
                    c.field_capacity = l.params[2];
                    c.wilting_point = l.params[3];
                    c.conductivity = l.params[4] / rf;
                    c.conductivity_slope = l.params[5];
                    c.suction = l.params[6] / rd;
                    c.theta = c.wilting_point +
                              st.lid[r].initial_saturation / 100.0 * (c.porosity - c.wilting_point);
                } else if (l.kind == LidNodeLayerKind::Aggregate) {
                    c.conductivity = l.params[2] / rf;
                    c.theta = st.lid[r].initial_saturation / 100.0 * c.porosity;
                }
                if (c.area <= 0.0)
                    ctx.errors.push_back("LID node " + ctx.node_names.name_of(n) +
                                         ": layers require positive geometric storage area");
                cells.push_back(c);
                top = c.bottom;
            }
        }
        auto& state = st.lid_state[r];
        state.cells = std::move(cells);
        state.port_delta.assign(state.cells.size(), 0.0);
        if (stack.front().flow.enabled) {
            state.richards = true;
            state.richards_water.assign(state.cells.size(), 0);
            state.richards_pressure.assign(state.cells.size(), 0);
            const double initial_head = ctx.nodes.depth[n];
            auto& surface = state.cells.front();
            ctx.nodes.volume[n] =
                std::max(0.0, initial_head - surface.bottom) * surface.area * surface.porosity;
            for (std::size_t i = 1; i < state.cells.size(); ++i) {
                auto& cell = state.cells[i];
                const auto& p = stack[cell.layer - 1].retention;
                const double base =
                    cell.kind == LidNodeLayerKind::Media ? cell.wilting_point : p.theta_r;
                const double initial = base + std::max(st.lid[r].initial_saturation / 100., 1.e-8) *
                                                  (cell.porosity - base);
                double h = richards::pressure(p, cell.porosity, initial);
                const double center = .5 * (cell.top + cell.bottom);
                if (initial_head > center)
                    h = (initial_head - center) * .3048;
                state.richards_water[i] =
                    richards::storage(p, cell.porosity, h) * cell.geometric_volume;
            }
            refreshRichardsState(ctx, r);
            ctx.nodes.depth[n] =
                surface.bottom + ctx.nodes.volume[n] / (surface.area * surface.porosity);
            ctx.nodes.head[n] = ctx.nodes.invert_elev[n] + ctx.nodes.depth[n];
            ctx.nodes.full_volume[n] = 0;
            continue;
        }
        // Fully saturated cells connected to the base belong to the mobile
        // hydraulic store above field capacity, including InitSat=100%.
        double water_table = node::getDepth(ctx.nodes, n, 0.0, &ctx.tables, us, &ctx.node_subtypes);
        for (auto& c : state.cells) {
            if (c.top <= water_table && c.theta > c.field_capacity) {
                ctx.nodes.volume[n] += (c.theta - c.field_capacity) * c.geometric_volume;
                c.theta = c.field_capacity;
            }
            state.held_volume += c.theta * c.geometric_volume;
        }
        ctx.nodes.full_volume[n] = 0.0;
        initializeInfiltration(ctx, n);
    }
}
/**
 * @brief Run common mixed Richards/ordinary node-LID preparation.
 *
 * Nonpositive dt returns immediately. Calls prepareRichardsStep before ordinary moisture
 * capture/ET/capacity-limited vertical drainage and native hydraulic capacity/head refresh. Uses
 * explicit transfer receipts and snapshots for later quality/finish. Ordinary updates are in place
 * and not transactional; caller must satisfy validation and lifecycle ordering before entry.
 *
 * @param[in,out] ctx Borrowed initialized native hydraulic/node-LID context with valid subtype
 *     joins and dimension-aligned runtime arrays; caller serializes lifecycle/routing phases.
 * @param[in] dt Finite positive accepted routing interval in seconds.
 * @param[in] evaporation Finite nonnegative potential evaporation rate in native ft/s.
 * @param[in] mesh_prepared True only after paired Mesh owners accepted this interval; false uses
 *     standalone Richards preparation.
 */
static void prepareStepImpl(SimulationContext& ctx, double dt, double evaporation,
                            bool mesh_prepared) {
    perf::ProcessTimer process_timer(perf::ProcessPhase::lid_nodes);
    if (!(dt > 0.0))
        return;
    prepareRichardsStep(ctx, dt, evaporation, mesh_prepared);
    auto& st = ctx.node_subtypes.storages;
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    for (int r = 0; r < st.count(); ++r) {
        auto& state = st.lid_state[r];
        if (state.cells.empty() || state.richards)
            continue;
        const int n = st.node_idx[r];
        const double before = state.held_volume;
        state.quality_old_mobile = ctx.nodes.volume[n];
        state.quality_old_water.clear();
        state.quality_transfers.clear();
        for (const auto& cell : state.cells)
            state.quality_old_water.push_back(cell.theta * cell.geometric_volume);
        state.captured_flow = 0.0;
        state.evap_volume = 0.0;
        reconcileInfiltration(state, ctx.nodes.depth[n], false);
        for (auto& c : state.cells)
            // A submerged cell retains field-capacity water on recession.
            // The before/after store difference below transfers this water
            // from (or to) mobile storage without changing the total.
            if (c.top <= ctx.nodes.depth[n]) {
                const int i = static_cast<int>(&c - state.cells.data());
                const double v = (c.field_capacity - c.theta) * c.geometric_volume;
                if (v > 0)
                    state.quality_transfers.push_back({-1, i, v});
                else if (v < 0)
                    state.quality_transfers.push_back({i, -1, -v});
                c.theta = c.field_capacity;
            }

        // Lateral inflows enter the top of the column. Saturated capacity that
        // cannot be retained stays in the hydraulic inflow and raises the HGL.
        auto& first = state.cells.front();
        const double capacity =
            std::max(0.0, (first.porosity - first.theta) * first.geometric_volume);
        const double capture = std::min(std::max(0.0, ctx.nodes.lat_flow[n]) * dt, capacity);
        if (first.geometric_volume > 0.0)
            first.theta += capture / first.geometric_volume;
        state.captured_flow = capture / dt;
        if (capture > 0)
            state.quality_transfers.push_back({-2, 0, capture});
        state.treated_volume += capture;
        ctx.nodes.lat_flow[n] -= state.captured_flow;
        // Evaporation draws from top to bottom, never below wilting point.
        double evap = std::max(0.0, evaporation * st.evap_frac[r] * first.area * dt);
        for (auto& c : state.cells) {
            const double take =
                std::min(evap, std::max(0.0, (c.theta - c.wilting_point) * c.geometric_volume));
            if (c.geometric_volume > 0.0)
                c.theta -= take / c.geometric_volume;
            state.evap_volume += take;
            evap -= take;
            if (take > 0)
                state.quality_transfers.push_back(
                    {static_cast<int>(&c - state.cells.data()), -3, take});
        }
        // Bounded forward-Euler method of lines. A shared transfer is removed
        // from its source and added to its receiver exactly once. Substeps keep
        // travel times resolved; each transfer is additionally capacity limited.
        double remaining = dt;
        while (remaining > 0.0) {
            const double step = std::min(remaining, 1.0);
            std::vector<double> transfer(state.cells.size(), 0.0);
            for (std::size_t i = 0; i < state.cells.size(); ++i) {
                const auto& c = state.cells[i];
                // Only a fully submerged cell has no free-draining store.
                // A partly submerged cell must still drain retained excess
                // into the connected mobile store; stopping at its bottom
                // traps moisture until pore-capacity collapse raises the HGL.
                if (c.top <= ctx.nodes.depth[n])
                    continue;
                double q = 0.0;
                if (c.kind == LidNodeLayerKind::Surface && i + 1 < state.cells.size()) {
                    const auto& below = state.cells[i + 1];
                    if (state.infiltration_cell == static_cast<int>(i + 1)) {
                        auto trial = state.surface_infil;
                        const double factor = ctx.climate_state.infil_factor;
                        const double head = c.theta / c.porosity * (c.top - c.bottom);
                        // Recovery must not dry an upper zone fed by backwater.
                        const bool wet_from_below = ctx.nodes.depth[n] > below.top - trial.Lu;
                        // Unlike an open soil surface, a capacity-limited LID
                        // can retain the trial's saturated flag after ponding
                        // disappears. Enter the recovery branch once it dries.
                        if (head <= 0.0 && !wet_from_below)
                            trial.saturated = false;
                        if (factor > 0.0 && (head > 0.0 || !wet_from_below)) {
                            q = infil::grnampt_getInfil(
                                    trial, 0.0, head, step, InfilModel::MOD_GREEN_AMPT, factor,
                                    std::max(ctx.climate_state.recovery_factor, 1.e-12)) *
                                c.area;
                        }
                        // Save a candidate only here, outside hydraulic trials.
                        // F/Fu are corrected to the accepted volume below.
                        state.surface_infil.T = trial.T;
                        state.surface_infil.saturated = trial.saturated;
                        if (head <= 0.0 && !wet_from_below) {
                            const double deficit = infiltrationDeficit(state, ctx.nodes.depth[n]);
                            trial.Fu = std::max(trial.Fu, (trial.IMDmax - deficit) * trial.Lu);
                            trial.IMD = std::min(trial.IMD, deficit);
                            trial.F = std::max(0.0, trial.F);
                            state.surface_infil = trial;
                        }
                    } else if (below.kind == LidNodeLayerKind::Aggregate) {
                        q = below.conductivity * c.area;
                    }
                } else if (c.theta > c.field_capacity) {
                    // Legacy soil conductivity slope, not a power exponent.
                    q = c.conductivity *
                        (c.kind == LidNodeLayerKind::Media
                             ? std::exp(-c.conductivity_slope * std::max(0.0, c.porosity - c.theta))
                             : 1.0) *
                        c.area;
                }
                double v = std::min(
                    q * step, std::max(0.0, (c.theta - c.field_capacity) * c.geometric_volume));
                if (i + 1 < state.cells.size()) {
                    const auto& below = state.cells[i + 1];
                    if (below.bottom >= ctx.nodes.depth[n])
                        v = std::min(v, std::max(0.0, (below.porosity - below.theta) *
                                                          below.geometric_volume));
                }
                transfer[i] = v;
                if (c.kind == LidNodeLayerKind::Surface &&
                    state.infiltration_cell == static_cast<int>(i + 1)) {
                    auto& ga = state.surface_infil;
                    const double accepted = v / c.area;
                    ga.F += accepted;
                    ga.Fu = std::min(ga.Fumax, ga.Fu + accepted);
                }
            }
            for (std::size_t i = 0; i < state.cells.size(); ++i) {
                auto& c = state.cells[i];
                const int dest =
                    i + 1 < state.cells.size() && state.cells[i + 1].bottom >= ctx.nodes.depth[n]
                        ? static_cast<int>(i + 1)
                        : -1;
                if (transfer[i] > 0)
                    state.quality_transfers.push_back({static_cast<int>(i), dest, transfer[i]});
                if (c.geometric_volume > 0.0)
                    c.theta -= transfer[i] / c.geometric_volume;
                if (i + 1 < state.cells.size()) {
                    auto& below = state.cells[i + 1];
                    if (below.bottom >= ctx.nodes.depth[n] && below.geometric_volume > 0.0)
                        below.theta += transfer[i] / below.geometric_volume;
                }
            }
            remaining -= step;
        }
        state.held_volume = 0.0;
        for (const auto& c : state.cells)
            state.held_volume += c.theta * c.geometric_volume;
        ctx.nodes.volume[n] += before + capture - state.evap_volume - state.held_volume;
        // Independent retained/mobile sums can leave an empty mobile store a
        // few ULPs below zero. Keep larger deficits visible to validation.
        const double roundoff = 16 * std::numeric_limits<double>::epsilon() *
                                std::max({1.0, std::abs(state.quality_old_mobile), before, capture,
                                          state.evap_volume, state.held_volume});
        if (ctx.nodes.volume[n] < 0.0 && ctx.nodes.volume[n] >= -roundoff)
            ctx.nodes.volume[n] = 0.0;
        // This is an internal redistribution before the routing step, so both
        // storage capacity and the initial hydraulic head must be refreshed.
        ctx.nodes.full_volume[n] = 0.0;
        ctx.nodes.full_volume[n] = node::getVolume(ctx.nodes, n, ctx.nodes.full_depth[n],
                                                   &ctx.tables, us, &ctx.node_subtypes);
        ctx.nodes.rpt_full_volume[n] = ctx.nodes.full_volume[n];
        ctx.nodes.depth[n] =
            node::getDepth(ctx.nodes, n, ctx.nodes.volume[n], &ctx.tables, us, &ctx.node_subtypes);
        if (ctx.options.allow_ponding && ctx.nodes.ponded_area[n] > 0.0 &&
            ctx.nodes.volume[n] > ctx.nodes.full_volume[n])
            ctx.nodes.depth[n] =
                ctx.nodes.full_depth[n] +
                (ctx.nodes.volume[n] - ctx.nodes.full_volume[n]) / ctx.nodes.ponded_area[n];
        ctx.nodes.head[n] = ctx.nodes.invert_elev[n] + ctx.nodes.depth[n];
    }
}
namespace {
/**
 * @brief Publish selected LID routing port water and completed retained/mobile receipts.
 *
 * Privately obtains every pending Mesh routed-state replacement before changing any selected row.
 * Then applies port deltas, refreshes Richards/ordinary retained water and native hydraulic
 * capacity/head, reconciles infiltration, restores captured lateral and adds ET/bottom-loss
 * receipts. Clears Mesh pending/routed transfer state after acceptance. Other exceptions during
 * later row operations can leave earlier rows finished; this is not a general all-row rollback
 * wrapper.
 *
 * @param[in,out] ctx Borrowed initialized native hydraulic/node-LID context with valid subtype
 *     joins and dimension-aligned runtime arrays; caller serializes lifecycle/routing phases.
 * @param[in] rows Unique valid dense storage row indices; external caller has validated Mesh
 *     interval/cohort membership.
 */
void finishRows(SimulationContext& ctx, const std::vector<int>& rows) {
    auto& st = ctx.node_subtypes.storages;
    std::vector<LidNodeState> mesh_ports;
    if (std::any_of(rows.begin(), rows.end(),
                    [&](int r) { return st.lid_state[r].richards_mesh_pending_finish; }))
        mesh_ports.resize(st.count());
    for (int r : rows)
        if (st.lid_state[r].richards_mesh_pending_finish)
            mesh_ports[r] =
                detail::routed(ctx, r); // qualify every owned port state before changing any row
    for (int r : rows) {
        auto& state = st.lid_state[r];
        if (state.cells.empty())
            continue;
        const int n = st.node_idx[r];
        if (state.richards_mesh_pending_finish)
            state = std::move(mesh_ports[r]);
        for (std::size_t i = 0; i < state.cells.size(); ++i) {
            auto& cell = state.cells[i];
            if (state.richards) {
                if (!state.richards_mesh_pending_finish)
                    state.richards_water[i] += state.port_delta[i];
            } else if (cell.geometric_volume > 0.0)
                cell.theta += state.port_delta[i] / cell.geometric_volume;
        }
        if (state.richards)
            refreshRichardsState(ctx, r);
        state.held_volume = 0.0;
        if (state.richards)
            for (double water : state.richards_water)
                state.held_volume += water;
        else
            for (const auto& cell : state.cells)
                state.held_volume += cell.theta * cell.geometric_volume;
        const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        ctx.nodes.full_volume[n] = 0.0;
        ctx.nodes.full_volume[n] = node::getVolume(ctx.nodes, n, ctx.nodes.full_depth[n],
                                                   &ctx.tables, us, &ctx.node_subtypes);
        ctx.nodes.rpt_full_volume[n] = ctx.nodes.full_volume[n];
        ctx.nodes.depth[n] =
            node::getDepth(ctx.nodes, n, ctx.nodes.volume[n], &ctx.tables, us, &ctx.node_subtypes);
        if (ctx.options.allow_ponding && ctx.nodes.ponded_area[n] > 0.0 &&
            ctx.nodes.volume[n] > ctx.nodes.full_volume[n])
            ctx.nodes.depth[n] =
                ctx.nodes.full_depth[n] +
                (ctx.nodes.volume[n] - ctx.nodes.full_volume[n]) / ctx.nodes.ponded_area[n];
        ctx.nodes.head[n] = ctx.nodes.invert_elev[n] + ctx.nodes.depth[n];
        const bool port_wetting =
            state.infiltration_cell >= 0 &&
            std::any_of(
                state.quality_ports.begin(), state.quality_ports.end(), [&](const auto& port) {
                    return port.volume > 0.0 && state.cells[port.cell].layer ==
                                                    state.cells[state.infiltration_cell].layer;
                });
        reconcileInfiltration(state, ctx.nodes.depth[n], port_wetting);
        ctx.nodes.lat_flow[st.node_idx[r]] += state.captured_flow;
        st.evap_loss[r] += state.evap_volume;
        st.exfil_loss[r] += state.richards_bottom_loss;
        state.captured_flow = 0.0;
        if (state.richards_mesh_pending_finish) {
            std::fill(state.port_delta.begin(), state.port_delta.end(), 0.0);
            state.mobile_delta = 0;
            state.richards_mesh_pending_finish = false;
            state.richards_mesh_routed = false;
        }
    }
}
}
void prepareStep(SimulationContext& ctx, double dt, double evaporation) {
    prepareStepImpl(ctx, dt, evaporation, false);
}
void prepareStepAfterMesh(SimulationContext& ctx, double dt, double evaporation) {
    if (!validateRichardsRouting(ctx, dt))
        throw std::runtime_error("Mixed Mesh preparation requires accepted Richards owners.");
    prepareStepImpl(ctx, dt, evaporation, true);
}
void finishStep(SimulationContext& ctx) {
    const auto& st = ctx.node_subtypes.storages;
    std::vector<int> rows;
    const LidNodeState* first = nullptr;
    for (int r = 0; r < st.count(); ++r) {
        const auto& s = st.lid_state[r];
        rows.push_back(r);
        if (!s.richards || st.lid[r].bottom != LidNodeBottom::MeshAquifer)
            continue;
        detail::checkMeshInterval(s, first ? first->richards_mesh_start : s.richards_mesh_start,
                                  first ? first->richards_completed_time
                                        : s.richards_completed_time);
        first = &s;
    }
    finishRows(ctx, rows);
}
void finishRichardsNodes(SimulationContext& ctx, double start, double end,
                         const std::vector<int>& nodes) {
    const auto& st = ctx.node_subtypes.storages;
    std::set<int> selected;
    std::vector<int> rows;
    if (nodes.empty())
        throw std::runtime_error("Mesh Richards finish requires a nonempty owner cohort.");
    for (int n : nodes) {
        if (n < 0 || n >= ctx.n_nodes() || !selected.insert(n).second)
            throw std::runtime_error("Invalid or duplicate Mesh Richards finish owner.");
        const int r = ctx.node_subtypes.storage_row(n);
        if (r < 0 || st.lid[r].bottom != LidNodeBottom::MeshAquifer)
            throw std::runtime_error("Richards cohort finish requires a Mesh owner.");
        detail::checkMeshInterval(st.lid_state[r], start, end);
        rows.push_back(r);
    }
    // A cohort cannot finish one side of a native Mesh-to-Mesh connection.
    // Unequal cadences need a qualified shared hydraulic scheduler first.
    for (int link = 0; link < ctx.n_links(); ++link) {
        const int ends[]{ctx.links.node1[link], ctx.links.node2[link]};
        for (int side = 0; side < 2; ++side)
            if (selected.count(ends[side])) {
                const int other = ends[1 - side];
                if (other < 0 || other >= ctx.n_nodes() ||
                    (bottomMode(ctx, other) == LidNodeBottom::MeshAquifer &&
                     !selected.count(other)))
                    throw std::runtime_error(
                        "Mesh Richards finish omitted a connected hydraulic owner.");
            }
    }
    std::sort(rows.begin(), rows.end());
    finishRows(ctx, rows);
}
} // namespace openswmm::lidnode

namespace openswmm::lidnode {
LidNodeBottom bottomMode(const SimulationContext& c, int node) {
    if (node < 0 || node >= c.n_nodes())
        return LidNodeBottom::Current;
    const int r = c.node_subtypes.storage_row(node);
    return r >= 0 && c.node_subtypes.storages.lid[r].control >= 0
               ? c.node_subtypes.storages.lid[r].bottom
               : LidNodeBottom::Current;
}
double bottomConductivity(const SimulationContext& c, int r) {
    if (r < 0)
        return 0.0;
    const auto& st = c.node_subtypes.storages;
    if (st.lid[r].control >= 0) {
        if (st.lid[r].bottom != LidNodeBottom::Current)
            return 0.0;
        const auto stack = layers(c, st.lid[r].control);
        if (!stack.empty() && stack.back().kind == LidNodeLayerKind::Bottom)
            return stack.back().params[0];
    }
    return st.exfil_ksat[r];
}
double bottomCloggingFactor(const SimulationContext& c, int r) {
    if (r < 0 || c.node_subtypes.storages.lid[r].control < 0)
        return 1.0;
    const auto& st = c.node_subtypes.storages;
    const auto stack = layers(c, st.lid[r].control);
    if (stack.empty() || stack.back().kind != LidNodeLayerKind::Bottom ||
        stack.back().params[1] <= 0.0)
        return 1.0;
    double pores = 0.0;
    for (const auto& cell : st.lid_state[r].cells)
        if (cell.kind != LidNodeLayerKind::Surface)
            pores += cell.porosity * cell.geometric_volume;
    return pores > 0.0 ? std::max(0.0, 1.0 - st.lid_state[r].treated_volume /
                                                 (stack.back().params[1] * pores))
                       : 1.0;
}
}

namespace openswmm::lidnode {
int portCell(const LidNodeState& state, double offset) {
    for (int i = 0; i < static_cast<int>(state.cells.size()); ++i) {
        const auto& cell = state.cells[i];
        // An interface belongs to the cell above it. Snap only roundoff-sized
        // differences, not physical offsets near an interface. The same rule
        // is used for hydraulic head, water withdrawals and outlet treatment.
        const double scale =
            std::max({1.0, std::abs(offset), std::abs(cell.bottom), std::abs(cell.top)});
        const double tolerance = 32 * std::numeric_limits<double>::epsilon() * scale;
        if (offset >= cell.bottom - tolerance && offset < cell.top - tolerance)
            return i;
    }
    return state.cells.empty() ? -1 : 0;
}
void resetPorts(SimulationContext& ctx) {
    if (std::any_of(ctx.node_subtypes.storages.lid_state.begin(),
                    ctx.node_subtypes.storages.lid_state.end(),
                    [](const auto& s) { return s.richards_mesh_routed; }))
        throw std::runtime_error("Mesh Richards final routing ports must finish before reset.");
    for (auto& s : ctx.node_subtypes.storages.lid_state) {
        std::fill(s.port_delta.begin(), s.port_delta.end(), 0.0);
        s.mobile_delta = 0.0;
        s.quality_ports.clear();
    }
}
double portDepth(const SimulationContext& ctx, int node, double offset) {
    const double head = ctx.nodes.depth[node];
    const int r = ctx.node_subtypes.storage_row(node);
    if (r < 0)
        return head;
    const auto& state = ctx.node_subtypes.storages.lid_state[r];
    const int i = portCell(state, offset);
    if (state.richards && i > 0)
        return .5 * (state.cells[i].bottom + state.cells[i].top) + state.richards_pressure[i];
    if (i < 0 || state.cells[i].kind != LidNodeLayerKind::Surface || state.cells[i].theta <= 0.0)
        return head;
    const auto& c = state.cells[i];
    return std::max(head, c.bottom + c.theta / c.porosity * (c.top - c.bottom));
}
double exchangePorts(SimulationContext& ctx, int link, double flow, double dt) {
    if (!(dt > 0) || flow == 0)
        return flow;
    if (richardsMode(ctx, ctx.links.node1[link]) || richardsMode(ctx, ctx.links.node2[link]))
        return exchangeRichardsPorts(ctx, link, flow, dt);
    if (!active(ctx, ctx.links.node1[link]) && !active(ctx, ctx.links.node2[link]))
        return flow;
    const int source = flow > 0 ? ctx.links.node1[link] : ctx.links.node2[link];
    const int dest = flow > 0 ? ctx.links.node2[link] : ctx.links.node1[link];
    const double source_offset = portOffset(ctx, link, source);
    const double dest_offset = portOffset(ctx, link, dest);
    double volume = std::abs(flow) * dt;
    int sr = ctx.node_subtypes.storage_row(source);
    if (active(ctx, source) && source_offset < ctx.nodes.depth[source]) {
        auto& state = ctx.node_subtypes.storages.lid_state[sr];
        const double available =
            std::max(0.0, ctx.nodes.old_volume[source] +
                              (ctx.nodes.lat_flow[source] - ctx.nodes.losses[source]) * dt +
                              state.mobile_delta);
        volume = std::min(volume, available);
        state.mobile_delta -= volume;
    }

    if (sr >= 0 && source_offset >= ctx.nodes.depth[source]) {
        auto& s = ctx.node_subtypes.storages.lid_state[sr];
        int i = portCell(s, source_offset);
        if (i >= 0) {
            const auto& c = s.cells[i];
            const double available =
                std::max(0.0, (c.theta - c.wilting_point) * c.geometric_volume + s.port_delta[i]);
            const double throttle = c.kind == LidNodeLayerKind::Media
                                        ? std::clamp(c.theta / c.porosity, 0.0, 1.0)
                                        : 1.0;
            volume = std::min(volume * throttle, available);
            s.port_delta[i] -= volume;
            s.quality_ports.push_back({link, i, -volume});
            // The routing equation handles only mobile water. Credit the same
            // flux internally so this link draws retained water exactly once.
            ctx.nodes.inflow[source] += volume / dt;
        }
    }
    sr = ctx.node_subtypes.storage_row(dest);
    double mobile_received = volume;
    if (sr >= 0 && dest_offset >= ctx.nodes.depth[dest]) {
        auto& s = ctx.node_subtypes.storages.lid_state[sr];
        int i = portCell(s, dest_offset);
        // Use the same receiver ownership as vertical drainage: a cell
        // intersected by the water table receives into connected mobile
        // storage, even when this particular port is above that table.
        // Otherwise link inflow can fill a non-draining retained cell to
        // porosity and spuriously reclassify its whole inventory at once.
        if (i >= 0 && s.cells[i].bottom >= ctx.nodes.depth[dest]) {
            const auto& c = s.cells[i];
            const double capacity =
                std::max(0.0, (c.porosity - c.theta) * c.geometric_volume - s.port_delta[i]);
            const double held = std::min(volume, capacity);
            s.port_delta[i] += held;
            s.quality_ports.push_back({link, i, held});
            mobile_received -= held;
            ctx.nodes.outflow[dest] += held / dt;
        }
    }
    if (active(ctx, dest))
        ctx.node_subtypes.storages.lid_state[sr].mobile_delta += mobile_received;
    return std::copysign(volume / dt, flow);
}
}
