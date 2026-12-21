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
 * @file      VirtualJunctionOps.cpp
 * @brief     Virtual-junction rule validation, flag editing, split and fusion.
 * @see VirtualJunctionOps.hpp
 * @ingroup engine_edit
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "VirtualJunctionOps.hpp"
#include "ObjectDeleter.hpp"
#include "../core/ErrorCodes.hpp"
#include "../hydraulics/Link.hpp"
#include "../input/PostParseResolver.hpp"
#include "../2d/data/MeshData.hpp"

#include <algorithm>
#include <cmath>

namespace openswmm::edit {

namespace {

constexpr double VJ_OFFSET_TOL = 1.0e-9;

/**
 * @brief Count incident link endpoints and retain the first two endpoint hits.
 *
 * @param[in] ctx Borrowed aligned context; caller prevents concurrent mutation.
 * @param[in] node_idx Zero-based node index; behavior for invalid indices is specified by the
 *     return/no-op contract.
 * @param[out] link_a First encountered link, initialized to -1 when none.
 * @param[out] link_b Second encountered link, initialized to -1 when absent.
 * @return Total matching endpoint count; a self-loop contributes two hits and can fill both outputs
 *     with the same link.
 */
int find_attached(const SimulationContext& ctx, int node_idx, int& link_a, int& link_b) {
    link_a = link_b = -1;
    int touches = 0;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const int ends[2] = {ctx.links.node1[uj], ctx.links.node2[uj]};
        for (const int n : ends) {
            if (n != node_idx)
                continue;
            if (touches == 0)
                link_a = j;
            else if (touches == 1)
                link_b = j;
            ++touches;
        }
    }
    return touches;
}

/**
 * @brief Read a link end offset using its relationship to a node.
 *
 * Caller guarantees the node is an endpoint; unrelated nodes still select offset2.
 *
 * @param[in] ctx Borrowed aligned context; caller prevents concurrent mutation.
 * @param[in] j Caller-validated existing link index.
 * @param[in] node_idx Zero-based node index; behavior for invalid indices is specified by the
 *     return/no-op contract.
 * @return offset1 when node1 equals node_idx, otherwise offset2, in internal feet.
 */
double offset_at_node(const SimulationContext& ctx, int j, int node_idx) {
    const auto uj = static_cast<std::size_t>(j);
    return (ctx.links.node1[uj] == node_idx) ? ctx.links.offset1[uj] : ctx.links.offset2[uj];
}

/**
 * @brief Compute signed conduit slope from end elevations and conduit length.
 *
 * For absolute drop>=length uses drop/length rather than a square-root horizontal distance. Caller
 * supplies finite values.
 *
 * @param[in] e1 Upstream end elevation in consistent length units.
 * @param[in] e2 Downstream end elevation in the same units.
 * @param[in] length Conduit length in those units; nonpositive yields zero.
 * @return Signed dimensionless drop/horizontal-distance slope; adverse when e1<e2.
 */
double slope_from_ends(double e1, double e2, double length) {
    if (length <= 0.0)
        return 0.0;
    double delta = std::fabs(e1 - e2);
    double slope;
    if (delta >= length)
        slope = delta / length;
    else
        slope = delta / std::sqrt(length * length - delta * delta);
    return (e1 < e2) ? -slope : slope;
}

} // namespace

// ============================================================================
// vj_rule_violation
// ============================================================================

template <typename Visitor>
static bool visit_surface_nodes(const SimulationContext& ctx, Visitor visit) {
    if (ctx.twod_io.mesh != nullptr) {
        const auto& m = *ctx.twod_io.mesh;
        // The [2D_*_NODE_MAP] handlers store the node NAME; the index is
        // resolved only when the surface router initialises, so at post-parse
        // validation the name is what identifies the coupling point.
        const auto index = [&](int stored, const std::string& name) {
            return stored >= 0 || name.empty() ? stored : ctx.node_names.find(name);
        };
        for (std::size_t v = 0; v < m.vert_coupled_node.size(); ++v) {
            const std::string& nm =
                (v < m.vert_coupled_node_name.size()) ? m.vert_coupled_node_name[v] : std::string{};
            if (visit(index(m.vert_coupled_node[v], nm)))
                return true;
        }
        for (std::size_t t = 0; t < m.tri_coupled_node.size(); ++t) {
            const std::string& nm =
                (t < m.tri_coupled_node_name.size()) ? m.tri_coupled_node_name[t] : std::string{};
            if (visit(index(m.tri_coupled_node[t], nm)))
                return true;
        }
        for (const auto& row : m.tri_couplings)
            if (visit(index(row.node, row.node_name)))
                return true;
    }

    return false;
}

std::vector<bool> vj_coupled_nodes(const SimulationContext& ctx) {
    std::vector<bool> coupled(ctx.n_nodes(), false);
    visit_surface_nodes(ctx, [&](int node) {
        if (node >= 0 && node < ctx.n_nodes())
            coupled[node] = true;
        return false;
    });
    return coupled;
}

int vj_section_rule(const SimulationContext& ctx, int node_idx, int touches, int j1, int j2) {
    // Rule 1: exactly two attached links, both conduits.
    if (touches != 2 || ctx.links.type[static_cast<std::size_t>(j1)] != LinkType::CONDUIT ||
        ctx.links.type[static_cast<std::size_t>(j2)] != LinkType::CONDUIT)
        return ERR_VJ_LINK_COUNT;

    const auto u1 = static_cast<std::size_t>(j1);
    const auto u2 = static_cast<std::size_t>(j2);

    // Rule 2: identical cross-section (shape, geoms, curve/transect,
    // barrels). Roughness MAY differ (a material change at a grade break is
    // legitimate — resolved decision D2).
    const int cr1 = ctx.link_subtypes.conduit_row(j1);
    const int cr2 = ctx.link_subtypes.conduit_row(j2);
    const auto& CD = ctx.link_subtypes.conduits;
    const int b1 = (cr1 >= 0) ? CD.barrels[static_cast<std::size_t>(cr1)] : 1;
    const int b2 = (cr2 >= 0) ? CD.barrels[static_cast<std::size_t>(cr2)] : 1;
    if (ctx.links.xsect_shape[u1] != ctx.links.xsect_shape[u2] ||
        ctx.links.xsect_geom1[u1] != ctx.links.xsect_geom1[u2] ||
        ctx.links.xsect_geom2[u1] != ctx.links.xsect_geom2[u2] ||
        ctx.links.xsect_geom3[u1] != ctx.links.xsect_geom3[u2] ||
        ctx.links.xsect_geom4[u1] != ctx.links.xsect_geom4[u2] ||
        ctx.links.xsect_curve[u1] != ctx.links.xsect_curve[u2] || b1 != b2)
        return ERR_VJ_XSECT_MISMATCH;

    // Rule 3: zero offsets at the node — the contract is invert continuity.
    if (std::fabs(offset_at_node(ctx, j1, node_idx)) > VJ_OFFSET_TOL ||
        std::fabs(offset_at_node(ctx, j2, node_idx)) > VJ_OFFSET_TOL)
        return ERR_VJ_OFFSET;

    return 0;
}

int vj_rule_violation(const SimulationContext& ctx, int node_idx) {
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return ERR_VJ_LINK_COUNT;

    int j1 = -1, j2 = -1;
    const int touches = find_attached(ctx, node_idx, j1, j2);

    const int section = vj_section_rule(ctx, node_idx, touches, j1, j2);
    if (section)
        return section;

    // Rule 5: no 2D surface coupling. A virtual junction has no opening —
    // its sealed head cannot pond against the overlying surface — so it
    // cannot be a coupling point. Every point lateral source ([INFLOWS],
    // [DWF], RDII, subcatchment outlets, LID drains, interface files, the
    // runtime API) IS permitted: the dynamic-wave update integrates it at
    // the zero-storage node and the finite-volume solver splits it into the
    // two spliced cells (plans/VJ_LATERAL_INFLOW_PLAN_2026-09-04.md).
    return visit_surface_nodes(ctx, [node_idx](int mapped) { return mapped == node_idx; })
               ? ERR_VJ_LATERAL_INFLOW
               : 0;
}

// ============================================================================
// vj_apply_derived_geometry
// ============================================================================

static void apply_pipe_geometry(SimulationContext& ctx, int node_idx, int j1) {
    const auto ui = static_cast<std::size_t>(node_idx);
    ctx.nodes.set_full_depth(node_idx, ctx.links.xsect_y_full[static_cast<std::size_t>(j1)]);
    ctx.nodes.sur_depth[ui] = 0.0;
    ctx.nodes.ponded_area[ui] = 0.0;
    ctx.nodes.storage_area[ui] = 0.0;
    // rim_depth is deliberately NOT touched: it is user/split-supplied
    // rendering data, not derived geometry, and this runs on every load and
    // every set-virtual.
}

void vj_apply_derived_geometry(SimulationContext& ctx, int node_idx) {
    int j1 = -1, j2 = -1;
    if (find_attached(ctx, node_idx, j1, j2) < 1 || j1 < 0)
        return;
    apply_pipe_geometry(ctx, node_idx, j1);
}

// ============================================================================
// vj_set_virtual
// ============================================================================

void vj_clear_virtual(SimulationContext& ctx, int node_idx) {
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return;
    const auto ui = static_cast<std::size_t>(node_idx);
    if (ui >= ctx.nodes.is_virtual.size() || !ctx.nodes.is_virtual[ui])
        return;

    ctx.nodes.is_virtual[ui] = 0;
    // An inlet junction is a virtual junction, so leaving virtual leaves inlet
    // too — and its node-hosted usage row goes with it (a row whose host is a
    // plain junction has no meaning and would fail validation with 633).
    if (ui < ctx.nodes.is_inlet.size() && ctx.nodes.is_inlet[ui]) {
        ctx.nodes.is_inlet[ui] = 0;
        const int row = ctx.inlet_usages.find_by_node_host(node_idx);
        if (row >= 0)
            ctx.inlet_usages.erase_row(row);
    }
    // The node keeps a real full depth from here on, so the rendering-only
    // rim becomes it — a junction that was made virtual and then made regular
    // again gets its max depth back instead of keeping the pipe crown.
    if (ui < ctx.nodes.rim_depth.size() && ctx.nodes.rim_depth[ui] > 0.0) {
        ctx.nodes.set_full_depth(node_idx, ctx.nodes.rim_depth[ui]);
        ctx.nodes.rim_depth[ui] = 0.0;
    }
}

void vj_promote_checked(SimulationContext& ctx, int node_idx, int j1) {
    const auto ui = static_cast<std::size_t>(node_idx);
    // The full depth is about to be replaced by the derived pipe crown. When
    // the node carried a taller max depth (a real manhole being converted),
    // keep it as the rendering rim so the drawn ground surface doesn't drop.
    // Only the INTERACTIVE path reaches here — an INP load applies the derived
    // geometry directly, where full_depth is still 0.
    if (ui < ctx.nodes.rim_depth.size() && ctx.nodes.rim_depth[ui] == 0.0) {
        const double crown = ctx.links.xsect_y_full[static_cast<std::size_t>(j1)];
        if (ctx.nodes.full_depth[ui] > crown)
            ctx.nodes.rim_depth[ui] = ctx.nodes.full_depth[ui];
    }

    ctx.nodes.is_virtual[ui] = 1;
    apply_pipe_geometry(ctx, node_idx, j1);
}

int vj_set_virtual(SimulationContext& ctx, int node_idx, bool make_virtual) {
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return -1;
    const auto ui = static_cast<std::size_t>(node_idx);

    if (!make_virtual) {
        vj_clear_virtual(ctx, node_idx);
        return 0;
    }

    if (ctx.nodes.type[ui] != NodeType::JUNCTION)
        return -1;
    const int code = vj_rule_violation(ctx, node_idx);
    if (code != 0)
        return code;

    int first = -1, second = -1;
    find_attached(ctx, node_idx, first, second);
    vj_promote_checked(ctx, node_idx, first);
    return 0;
}

// ============================================================================
// vj_split_conduit
// ============================================================================

SplitResult vj_split_conduit(SimulationContext& ctx, int link_idx, double t,
                             const std::string& new_node_name, const std::string& new_link_name,
                             bool make_virtual) {
    SplitResult res;
    if (link_idx < 0 || link_idx >= ctx.n_links() || !(t > 0.0 && t < 1.0) ||
        new_node_name.empty() || new_link_name.empty() || ctx.node_names.find(new_node_name) >= 0 ||
        ctx.link_names.find(new_link_name) >= 0) {
        res.err = -1;
        return res;
    }
    const auto uj = static_cast<std::size_t>(link_idx);
    if (ctx.links.type[uj] != LinkType::CONDUIT) {
        res.err = -1;
        return res;
    }

    auto& links = ctx.links;
    auto& nodes = ctx.nodes;
    const int n1 = links.node1[uj];
    const int n2 = links.node2[uj];
    if (n1 < 0 || n2 < 0) {
        res.err = -1;
        return res;
    }

    // --- Break-point invert: interpolate along the conduit gradient ---
    const double e1 = nodes.invert_elev[static_cast<std::size_t>(n1)] + links.offset1[uj];
    const double e2 = nodes.invert_elev[static_cast<std::size_t>(n2)] + links.offset2[uj];
    const double break_invert = e1 + (e2 - e1) * t;

    // --- Break-point rim (rendering only): interpolate the ground surface
    // between the two end nodes the same way. A virtual junction's full depth
    // is the pipe crown, so without this every split would punch a hole in the
    // drawn ground line. Each end contributes its own rim: the rendering rim
    // when it has one (a chain of splits), else its real full depth.
    const auto un1 = static_cast<std::size_t>(n1);
    const auto un2 = static_cast<std::size_t>(n2);
    const double d1 = (nodes.rim_depth[un1] > 0.0) ? nodes.rim_depth[un1] : nodes.full_depth[un1];
    const double d2 = (nodes.rim_depth[un2] > 0.0) ? nodes.rim_depth[un2] : nodes.full_depth[un2];
    const double r1 = nodes.invert_elev[un1] + d1;
    const double r2 = nodes.invert_elev[un2] + d2;
    const double break_rim = r1 + (r2 - r1) * t;

    // --- Vertex-aware polyline split point + vertex partition ---
    std::vector<double> px, py;
    px.push_back(ctx.spatial.node_x[static_cast<std::size_t>(n1)]);
    py.push_back(ctx.spatial.node_y[static_cast<std::size_t>(n1)]);
    if (uj < ctx.spatial.link_vertices_x.size()) {
        const auto& vx = ctx.spatial.link_vertices_x[uj];
        const auto& vy = ctx.spatial.link_vertices_y[uj];
        px.insert(px.end(), vx.begin(), vx.end());
        py.insert(py.end(), vy.begin(), vy.end());
    }
    px.push_back(ctx.spatial.node_x[static_cast<std::size_t>(n2)]);
    py.push_back(ctx.spatial.node_y[static_cast<std::size_t>(n2)]);

    double total = 0.0;
    std::vector<double> seg(px.size() - 1, 0.0);
    for (std::size_t s = 0; s + 1 < px.size(); ++s) {
        seg[s] = std::hypot(px[s + 1] - px[s], py[s + 1] - py[s]);
        total += seg[s];
    }
    double sx = px.front(), sy = py.front();
    std::size_t split_seg = 0; // vertices [1 .. split_seg] stay upstream
    if (total > 0.0) {
        double target = t * total, run = 0.0;
        for (std::size_t s = 0; s < seg.size(); ++s) {
            if (run + seg[s] >= target || s + 1 == seg.size()) {
                const double f = (seg[s] > 0.0) ? (target - run) / seg[s] : 0.0;
                sx = px[s] + (px[s + 1] - px[s]) * f;
                sy = py[s] + (py[s + 1] - py[s]) * f;
                split_seg = s;
                break;
            }
            run += seg[s];
        }
    }

    // --- New node ---
    const int ni = ctx.node_names.add(new_node_name);
    ctx.nodes.grow_to(ctx.node_names.size());
    {
        const auto un = static_cast<std::size_t>(ctx.node_names.size());
        if (ctx.spatial.node_x.size() < un)
            ctx.spatial.node_x.resize(un, 0.0);
        if (ctx.spatial.node_y.size() < un)
            ctx.spatial.node_y.resize(un, 0.0);
    }
    ctx.node_subtypes.set_node_type(ctx.nodes, ni, NodeType::JUNCTION);
    const auto uni = static_cast<std::size_t>(ni);
    nodes.invert_elev[uni] = break_invert;
    nodes.set_full_depth(ni, links.xsect_y_full[uj]);
    ctx.spatial.node_x[uni] = sx;
    ctx.spatial.node_y[uni] = sy;
    if (ctx.spatial.node_has_xy.size() < ctx.spatial.node_x.size())
        ctx.spatial.node_has_xy.resize(ctx.spatial.node_x.size(), 0);
    ctx.spatial.node_has_xy[uni] = 1; // G-X2

    // --- New downstream conduit ---
    const int nj = ctx.link_names.add(new_link_name);
    links.grow_to(ctx.link_names.size());
    {
        const auto ul = static_cast<std::size_t>(ctx.link_names.size());
        if (ctx.spatial.link_vertices_x.size() < ul)
            ctx.spatial.link_vertices_x.resize(ul);
        if (ctx.spatial.link_vertices_y.size() < ul)
            ctx.spatial.link_vertices_y.resize(ul);
    }
    const int new_row = ctx.link_subtypes.set_link_type(links, nj, LinkType::CONDUIT);
    const auto unj = static_cast<std::size_t>(nj);

    // Cross-section copy (identical by construction).
    links.xsect_shape[unj] = links.xsect_shape[uj];
    links.xsect_y_full[unj] = links.xsect_y_full[uj];
    links.xsect_a_full[unj] = links.xsect_a_full[uj];
    links.xsect_w_max[unj] = links.xsect_w_max[uj];
    links.xsect_geom1[unj] = links.xsect_geom1[uj];
    links.xsect_geom2[unj] = links.xsect_geom2[uj];
    links.xsect_geom3[unj] = links.xsect_geom3[uj];
    links.xsect_geom4[unj] = links.xsect_geom4[uj];
    links.xsect_curve[unj] = links.xsect_curve[uj];
    // Named cross-section slot (STREET / IRREGULAR / CUSTOM reference the
    // section BY NAME here). Without it a split STREET conduit loses its
    // [STREETS] reference and no longer round-trips or resolves a street.
    links.pump_curve_name[unj] = links.pump_curve_name[uj];
    links.xsect_r_full[unj] = links.xsect_r_full[uj];
    links.xsect_s_full[unj] = links.xsect_s_full[uj];
    links.xsect_s_max[unj] = links.xsect_s_max[uj];
    links.xsect_y_bot[unj] = links.xsect_y_bot[uj];
    links.xsect_a_bot[unj] = links.xsect_a_bot[uj];
    links.xsect_s_bot[unj] = links.xsect_s_bot[uj];
    links.xsect_r_bot[unj] = links.xsect_r_bot[uj];
    links.xsect_batch_shape[unj] = links.xsect_batch_shape[uj];
    links.is_closed[unj] = links.is_closed[uj];
    links.q_limit[unj] = links.q_limit[uj];
    links.has_flap_gate[unj] = links.has_flap_gate[uj];
    links.direction[unj] = links.direction[uj];
    links.q0[unj] = links.q0[uj];

    // Conduit side-table copy + length split.
    auto& CD = ctx.link_subtypes.conduits;
    const int orig_row = ctx.link_subtypes.conduit_row(link_idx);
    if (orig_row >= 0 && new_row >= 0) {
        const auto uor = static_cast<std::size_t>(orig_row);
        const auto unr = static_cast<std::size_t>(new_row);
        const double L = CD.length[uor];
        CD.roughness[unr] = CD.roughness[uor];
        CD.barrels[unr] = CD.barrels[uor];
        CD.culvert_code[unr] = CD.culvert_code[uor];
        CD.seep_rate[unr] = CD.seep_rate[uor];
        // Loss partition: entrance loss stays with the upstream conduit,
        // exit loss moves to the new downstream conduit, average loss on both.
        CD.loss_inlet[unr] = 0.0;
        CD.loss_outlet[unr] = CD.loss_outlet[uor];
        CD.loss_avg[unr] = CD.loss_avg[uor];
        CD.loss_outlet[uor] = 0.0;
        // The break point lies on the original gradient, so both halves keep
        // the original slope.
        CD.slope[unr] = CD.slope[uor];
        CD.length[uor] = L * t;
        CD.length[unr] = L * (1.0 - t);
        CD.mod_length[uor] = CD.length[uor];
        CD.mod_length[unr] = CD.length[unr];
    }

    // Rewire: original keeps the upstream end; new conduit takes the
    // downstream end and its offset. An authored 0 at the new junction is
    // stored WITH the sediment bump of a filled circular section (see
    // link::filledCircularOffsetBump), as the resolver would have stored it.
    const double bump =
        link::filledCircularOffsetBump(links, uj, ctx.state != EngineState::BUILDING);
    links.offset1[unj] = bump;
    links.offset2[unj] = links.offset2[uj];
    links.node1[unj] = ni;
    links.node2[unj] = n2;
    links.node2[uj] = ni;
    links.offset2[uj] = bump;
    ++ctx.link_ends_generation;

    // Vertex partition: interior points at cumulative length <= t stay with
    // the original conduit; the rest move to the new conduit.
    if (uj < ctx.spatial.link_vertices_x.size()) {
        auto& vx = ctx.spatial.link_vertices_x[uj];
        auto& vy = ctx.spatial.link_vertices_y[uj];
        std::vector<double> upx, upy, dnx, dny;
        for (std::size_t v = 0; v < vx.size(); ++v) {
            // Vertex v is the endpoint of polyline segment v (points are
            // node1, verts..., node2), so it stays upstream when its segment
            // index is at or before the split segment endpoint.
            if (v + 1 <= split_seg) {
                upx.push_back(vx[v]);
                upy.push_back(vy[v]);
            } else {
                dnx.push_back(vx[v]);
                dny.push_back(vy[v]);
            }
        }
        vx = std::move(upx);
        vy = std::move(upy);
        ctx.spatial.link_vertices_x[unj] = std::move(dnx);
        ctx.spatial.link_vertices_y[unj] = std::move(dny);
    }

    // Derived flow properties for both halves.
    input::recompute_conduit_flow_properties(ctx, link_idx);
    input::recompute_conduit_flow_properties(ctx, nj);

    if (make_virtual) {
        const int code = vj_set_virtual(ctx, ni, true);
        if (code != 0) {
            res.err = code;
        } // node/link remain as a regular split
        else {
            // Carry the interpolated ground surface, but only when it clears
            // the crown — a rim buried inside the pipe would draw worse than
            // the crown fallback.
            const double rim = break_rim - break_invert;
            if (rim > nodes.full_depth[uni])
                nodes.rim_depth[uni] = rim;
        }
    }

    res.new_node_idx = ni;
    res.new_link_idx = nj;
    return res;
}

// ============================================================================
// vj_fuse
// ============================================================================

int vj_fuse(SimulationContext& ctx, int node_idx, int* surviving_link_out) {
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return -1;
    const auto ui = static_cast<std::size_t>(node_idx);
    if (!ctx.nodes.is_virtual[ui])
        return -1;

    int j1 = -1, j2 = -1;
    const int touches = find_attached(ctx, node_idx, j1, j2);
    if (touches != 2 || ctx.links.type[static_cast<std::size_t>(j1)] != LinkType::CONDUIT ||
        ctx.links.type[static_cast<std::size_t>(j2)] != LinkType::CONDUIT)
        return ERR_VJ_LINK_COUNT;

    auto& links = ctx.links;
    // Through orientation: up flows into the node, dn flows out of it.
    int up = -1, dn = -1;
    if (links.node2[static_cast<std::size_t>(j1)] == node_idx &&
        links.node1[static_cast<std::size_t>(j2)] == node_idx) {
        up = j1;
        dn = j2;
    } else if (links.node2[static_cast<std::size_t>(j2)] == node_idx &&
               links.node1[static_cast<std::size_t>(j1)] == node_idx) {
        up = j2;
        dn = j1;
    } else
        return ERR_VJ_LINK_COUNT;

    const auto uu = static_cast<std::size_t>(up);
    const auto ud = static_cast<std::size_t>(dn);

    // Merge geometry: node coordinate becomes an interior vertex so the map
    // alignment is preserved — unless it lies (within tolerance) on the
    // straight segment between its neighbours, in which case it is dropped
    // so a split→fuse round-trip restores the original geometry exactly.
    std::vector<double> mx, my;
    if (uu < ctx.spatial.link_vertices_x.size()) {
        mx = ctx.spatial.link_vertices_x[uu];
        my = ctx.spatial.link_vertices_y[uu];
    }
    {
        const double nx = ctx.spatial.node_x[ui];
        const double ny = ctx.spatial.node_y[ui];
        const auto uup = static_cast<std::size_t>(links.node1[uu]);
        double px = mx.empty() ? ctx.spatial.node_x[uup] : mx.back();
        double py = my.empty() ? ctx.spatial.node_y[uup] : my.back();
        double qx, qy;
        const bool dn_has_verts =
            (ud < ctx.spatial.link_vertices_x.size() && !ctx.spatial.link_vertices_x[ud].empty());
        if (dn_has_verts) {
            qx = ctx.spatial.link_vertices_x[ud].front();
            qy = ctx.spatial.link_vertices_y[ud].front();
        } else {
            const auto und = static_cast<std::size_t>(links.node2[ud]);
            qx = ctx.spatial.node_x[und];
            qy = ctx.spatial.node_y[und];
        }
        const double cross = (qx - px) * (ny - py) - (qy - py) * (nx - px);
        const double span2 = (qx - px) * (qx - px) + (qy - py) * (qy - py);
        const bool collinear = (cross * cross) <= 1.0e-18 * std::max(span2 * span2, 1.0);
        const bool between = ((nx - px) * (qx - px) + (ny - py) * (qy - py)) >= 0.0 &&
                             ((nx - qx) * (px - qx) + (ny - qy) * (py - qy)) >= 0.0;
        if (!(collinear && between)) {
            mx.push_back(nx);
            my.push_back(ny);
        }
    }
    if (ud < ctx.spatial.link_vertices_x.size()) {
        const auto& dvx = ctx.spatial.link_vertices_x[ud];
        const auto& dvy = ctx.spatial.link_vertices_y[ud];
        mx.insert(mx.end(), dvx.begin(), dvx.end());
        my.insert(my.end(), dvy.begin(), dvy.end());
    }

    // Rewire the surviving conduit to the downstream conduit's outlet.
    const int n2 = links.node2[ud];
    links.node2[uu] = n2;
    links.offset2[uu] = links.offset2[ud];
    if (uu < ctx.spatial.link_vertices_x.size()) {
        ctx.spatial.link_vertices_x[uu] = std::move(mx);
        ctx.spatial.link_vertices_y[uu] = std::move(my);
    }

    auto& CD = ctx.link_subtypes.conduits;
    const int ur = ctx.link_subtypes.conduit_row(up);
    const int dr = ctx.link_subtypes.conduit_row(dn);
    if (ur >= 0 && dr >= 0) {
        const auto uur = static_cast<std::size_t>(ur);
        const auto udr = static_cast<std::size_t>(dr);
        const double L = CD.length[uur] + CD.length[udr];
        CD.length[uur] = L;
        CD.mod_length[uur] = L;
        // Exit loss of the pair belongs to the merged conduit's outlet end.
        CD.loss_outlet[uur] = CD.loss_outlet[udr];
        const double eu =
            ctx.nodes.invert_elev[static_cast<std::size_t>(links.node1[uu])] + links.offset1[uu];
        const double ed = ctx.nodes.invert_elev[static_cast<std::size_t>(n2)] + links.offset2[uu];
        CD.slope[uur] = slope_from_ends(eu, ed, L);
    }

    // Retire the downstream conduit, then the (now link-free) node. The node
    // deletion runs the ordinary cascade: any [INFLOWS]/[DWF]/RDII rows and
    // treatment stripe attached to the virtual junction are erased, and
    // subcatchment outlets / LID drains that targeted it are unassigned —
    // the same outcome as deleting the node outright (documented policy,
    // plans/VJ_LATERAL_INFLOW_PLAN_2026-09-04.md).
    edit::delete_link(ctx, dn);
    const int surviving = (up > dn) ? up - 1 : up;
    edit::delete_node(ctx, node_idx);

    input::recompute_conduit_flow_properties(ctx, surviving);

    if (surviving_link_out)
        *surviving_link_out = surviving;
    return 0;
}

// ============================================================================
// Inlet junctions
// ============================================================================

/**
 * @brief Check a link cross-section against ordinary/drop inlet shape rules.
 *
 * @param[in] ctx Borrowed aligned context; caller prevents concurrent mutation.
 * @param[in] link_idx Existing link index; invalid returns false.
 * @param[in] for_drop_inlet True accepts RECT_OPEN/TRAPEZOIDAL, false STREET_XSECT.
 * @return Whether the stored shape matches; does not separately verify conduit type.
 */
bool ij_conduit_shape_ok(const SimulationContext& ctx, int link_idx, bool for_drop_inlet) {
    if (link_idx < 0 || link_idx >= ctx.n_links())
        return false;
    const XsectShape shape = ctx.links.xsect_shape[static_cast<std::size_t>(link_idx)];
    if (for_drop_inlet)
        return shape == XsectShape::RECT_OPEN || shape == XsectShape::TRAPEZOIDAL;
    return shape == XsectShape::STREET_XSECT;
}

/**
 * @brief Check whether a design stores one of the exact drop-inlet tokens.
 *
 * @param[in] ctx Borrowed aligned context; caller prevents concurrent mutation.
 * @param[in] design_idx Design index; invalid returns false.
 * @return True only for stored DROP_GRATE or DROP_CURB strings; comparison is case-sensitive.
 */
bool ij_design_is_drop(const SimulationContext& ctx, int design_idx) {
    if (design_idx < 0 || design_idx >= ctx.inlets.count())
        return false;
    const std::string& t = ctx.inlets.inlet_type[static_cast<std::size_t>(design_idx)];
    return t == "DROP_GRATE" || t == "DROP_CURB";
}

int ij_host_conduit(const SimulationContext& ctx, int host_kind, int host_idx) {
    if (host_kind == 0) {
        if (host_idx < 0 || host_idx >= ctx.n_links())
            return -1;
        return (ctx.links.type[static_cast<std::size_t>(host_idx)] == LinkType::CONDUIT) ? host_idx
                                                                                         : -1;
    }
    if (host_idx < 0 || host_idx >= ctx.n_nodes())
        return -1;
    int a = -1, b = -1;
    if (find_attached(ctx, host_idx, a, b) == 0)
        return -1;
    if (a >= 0 && ctx.links.node2[static_cast<std::size_t>(a)] == host_idx)
        return a;
    if (b >= 0 && ctx.links.node2[static_cast<std::size_t>(b)] == host_idx)
        return b;
    return a;
}

bool ij_usage_shape_ok(const SimulationContext& ctx, int design_idx, int link_idx) {
    if (design_idx < 0 || design_idx >= ctx.inlets.count())
        return false;
    if (link_idx < 0 || link_idx >= ctx.n_links())
        return false;
    const std::string& t = ctx.inlets.inlet_type[static_cast<std::size_t>(design_idx)];
    if (t == "CUSTOM")
        return true;
    return ij_conduit_shape_ok(ctx, link_idx, ij_design_is_drop(ctx, design_idx));
}

int ij_rule_violation(const SimulationContext& ctx, int node_idx, bool for_drop_inlet) {
    const int code = vj_rule_violation(ctx, node_idx);
    if (code != 0)
        return code;

    // vj_rule_violation guarantees exactly two attached conduits here.
    int j1 = -1, j2 = -1;
    find_attached(ctx, node_idx, j1, j2);
    if (!ij_conduit_shape_ok(ctx, j1, for_drop_inlet) ||
        !ij_conduit_shape_ok(ctx, j2, for_drop_inlet))
        return ERR_IJ_NOT_STREET;
    return 0;
}

int ij_set_inlet(SimulationContext& ctx, int node_idx, bool make_inlet) {
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return -1;
    const auto ui = static_cast<std::size_t>(node_idx);

    if (!make_inlet) {
        if (ui < ctx.nodes.is_inlet.size() && ctx.nodes.is_inlet[ui]) {
            ctx.nodes.is_inlet[ui] = 0;
            const int row = ctx.inlet_usages.find_by_node_host(node_idx);
            if (row >= 0)
                ctx.inlet_usages.erase_row(row);
        }
        return 0;
    }

    if (ctx.nodes.type[ui] != NodeType::JUNCTION)
        return -1;

    // Rules first: ij_rule_violation is read-only, so a violated rule leaves
    // the node exactly as it was instead of stranding it as a virtual junction.
    const int row = ctx.inlet_usages.find_by_node_host(node_idx);
    const bool drop =
        (row >= 0) &&
        ij_design_is_drop(ctx, ctx.inlet_usages.design_index[static_cast<std::size_t>(row)]);
    const int code = ij_rule_violation(ctx, node_idx, drop);
    if (code != 0)
        return code;

    if (!ctx.nodes.is_virtual[ui]) {
        const int vcode = vj_set_virtual(ctx, node_idx, true);
        if (vcode != 0)
            return vcode;
    }
    ctx.nodes.is_inlet[ui] = 1;
    return 0;
}

SplitResult ij_split_conduit(SimulationContext& ctx, int link_idx, double t,
                             const std::string& new_node_name, const std::string& new_link_name,
                             int design_idx, int capture_node_idx) {
    SplitResult res;
    // Both references are validated BEFORE the split so the common failure
    // modes never disturb the model at all.
    if (design_idx < 0 || design_idx >= ctx.inlets.count()) {
        res.err = ERR_IJ_DESIGN;
        return res;
    }
    if (capture_node_idx < 0 || capture_node_idx >= ctx.n_nodes() ||
        ctx.nodes.is_virtual[static_cast<std::size_t>(capture_node_idx)] != 0) {
        res.err = ERR_IJ_CAPTURE_NODE;
        return res;
    }

    res = vj_split_conduit(ctx, link_idx, t, new_node_name, new_link_name, true);
    if (res.new_node_idx < 0)
        return res; // split itself refused
    const int ni = res.new_node_idx;

    auto undo = [&](int err) {
        int surviving = -1;
        vj_fuse(ctx, ni, &surviving);
        SplitResult failed;
        failed.err = err;
        return failed;
    };
    if (res.err != 0)
        return undo(res.err); // make_virtual rule failed

    // The usage row must exist before ij_set_inlet so rule 623 can tell a drop
    // inlet from a street inlet.
    const int row = ctx.inlet_usages.add_row(-1, ni, design_idx, capture_node_idx);
    const int code = ij_set_inlet(ctx, ni, true);
    if (code != 0) {
        ctx.inlet_usages.erase_row(row);
        return undo(code);
    }
    return res;
}

int ij_fuse(SimulationContext& ctx, int node_idx, int* surviving_link_out) {
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return -1;
    const auto ui = static_cast<std::size_t>(node_idx);
    if (ui >= ctx.nodes.is_inlet.size() || !ctx.nodes.is_inlet[ui])
        return -1;

    // vj_fuse merges the pair and deletes the node; delete_node's cascade
    // erases the node-hosted usage row along with it. A failed fuse leaves the
    // node, its flag and its row untouched.
    return vj_fuse(ctx, node_idx, surviving_link_out);
}

} // namespace openswmm::edit
