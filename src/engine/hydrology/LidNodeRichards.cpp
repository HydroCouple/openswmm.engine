// SPDX-License-Identifier: Apache-2.0

/**
 * @file      LidNodeRichards.cpp
 * @brief     Richards-equation integration for LID node soil columns.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "LidNode.hpp"
#include "LidNodeRichardsState.hpp"
#include <type_traits>
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../hydraulics/Node.hpp"
#include "../input/InputParseUtils.hpp"
#include "../input/Tokenizer.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace openswmm::lidnode {
namespace {
constexpr double metres = .3048, cubic_metres = .028316846592;
/** @brief Find this interval's free-port capacity of a link at a prepared Richards node.
 * @return The link's entry, or null when no response was prepared for this node. */
const LidPortCapacity* capacity(const LidNodeState& s, int link) {
    for (const auto& c : s.port_capacity)
        if (c.link == link)
            return &c;
    return nullptr;
}
/** @brief Spread one accepted port volume over the porous cells in response proportions.
 * @param[in,out] s Prepared Richards state; port_delta and quality_ports receive each share.
 * @param[in] weights Response water per cell, ft3; row 0 (mobile surface) is not booked here.
 * @param[in] link Link exchanging the water.
 * @param[in] volume Nonnegative accepted ft3.
 * @param[in] sign -1 takes water from the cells, +1 gives it to them.
 * @return Porous ft3 booked; the rest of volume is the mobile surface share. */
double spread(LidNodeState& s, const std::vector<double>& weights, int link, double volume,
              double sign) {
    double total = 0, held = 0;
    for (double w : weights)
        total += w;
    if (!(total > 0) || !(volume > 0))
        return 0;
    for (std::size_t k = 1; k < weights.size(); ++k)
        if (weights[k] > 0) {
            const double v = volume * weights[k] / total;
            s.port_delta[k] += sign * v;
            s.quality_ports.push_back({link, int(k), sign * v});
            held += v;
        }
    return held;
}
}
bool richardsMode(const SimulationContext& ctx, int node) {
    int r = ctx.node_subtypes.storage_row(node);
    return r >= 0 && ctx.node_subtypes.storages.lid_state[r].richards;
}
double exchangeRichardsPorts(SimulationContext& ctx, int link, double flow, double dt) {
    const LidNodeState* mesh = nullptr;
    for (int n : {ctx.links.node1[link], ctx.links.node2[link]}) {
        const int r = ctx.node_subtypes.storage_row(n);
        if (r < 0 || !richardsMode(ctx, n) || bottomMode(ctx, n) != LidNodeBottom::MeshAquifer)
            continue;
        const auto& s = ctx.node_subtypes.storages.lid_state[r];
        detail::checkMeshInterval(s, mesh ? mesh->richards_mesh_start : s.richards_mesh_start,
                                  mesh ? mesh->richards_completed_time : s.richards_completed_time);
        if (s.richards_mesh_routed)
            throw std::runtime_error("Mesh Richards final routing ports await finish.");
        const double interval = s.richards_completed_time - s.richards_mesh_start;
        if (!std::isfinite(dt) || dt <= 0 ||
            std::abs(dt - interval) >
                8 * std::numeric_limits<double>::epsilon() *
                    std::max({1., dt, s.richards_mesh_start, s.richards_completed_time}))
            throw std::runtime_error(
                "Mesh Richards port duration differs from its accepted owner interval.");
        mesh = &s;
    }
    if (mesh && !std::isfinite(flow))
        throw std::runtime_error("Nonfinite Mesh Richards port flow.");
    const int source = flow > 0 ? ctx.links.node1[link] : ctx.links.node2[link];
    const int dest = flow > 0 ? ctx.links.node2[link] : ctx.links.node1[link];
    const int sr = ctx.node_subtypes.storage_row(source), dr = ctx.node_subtypes.storage_row(dest);
    const double so = portOffset(ctx, link, source), doff = portOffset(ctx, link, dest);
    const bool source_active = active(ctx, source), dest_active = active(ctx, dest);
    int si = source_active ? portCell(ctx.node_subtypes.storages.lid_state[sr], so) : -1;
    int di = dest_active ? portCell(ctx.node_subtypes.storages.lid_state[dr], doff) : -1;
    const bool source_held =
        source_active && (richardsMode(ctx, source) ? si > 0 : so >= ctx.nodes.depth[source]);
    const bool dest_held =
        dest_active && (richardsMode(ctx, dest) ? di > 0 : doff >= ctx.nodes.depth[dest]);
    double volume = std::abs(flow) * dt;
    const LidPortCapacity *out = nullptr, *in = nullptr;
    if (source_active) {
        auto& s = ctx.node_subtypes.storages.lid_state[sr];
        if (source_held) {
            const auto& c = s.cells[si];
            double available = 0;
            if (s.richards && (out = capacity(s, link))) {
                available = out->out;
                double total = 0;
                for (double w : s.port_drain)
                    total += w;
                // The surface share of a free drain is mobile node water.
                if (s.port_drain[0] > 0)
                    available = std::min(available, std::max(0., ctx.nodes.old_volume[source] +
                                                                     (ctx.nodes.lat_flow[source] -
                                                                      ctx.nodes.losses[source]) *
                                                                         dt +
                                                                     s.mobile_delta) *
                                                        total / s.port_drain[0]);
            } else if (s.richards) {
                const auto p =
                    layers(ctx, ctx.node_subtypes.storages.lid[sr].control)[c.layer - 1].retention;
                double cutoff = (so - .5 * (c.top + c.bottom)) * metres;
                available = s.richards_water[si] + s.port_delta[si] -
                            richards::storage(p, c.porosity, cutoff) * c.geometric_volume;
            } else {
                available = (c.theta - c.wilting_point) * c.geometric_volume + s.port_delta[si];
                if (c.kind == LidNodeLayerKind::Media)
                    volume *= std::clamp(c.theta / c.porosity, 0., 1.);
            }
            volume = std::min(volume, std::max(0., available));
        } else
            volume = std::min(
                volume,
                std::max(0., ctx.nodes.old_volume[source] +
                                 (ctx.nodes.lat_flow[source] - ctx.nodes.losses[source]) * dt +
                                 s.mobile_delta));
    }
    if (dest_held && richardsMode(ctx, dest) &&
        (in = capacity(ctx.node_subtypes.storages.lid_state[dr], link)))
        volume = std::min(volume, in->in);
    else if (dest_held && richardsMode(ctx, dest)) {
        auto& s = ctx.node_subtypes.storages.lid_state[dr];
        const auto& c = s.cells[di];
        const auto p =
            layers(ctx, ctx.node_subtypes.storages.lid[dr].control)[c.layer - 1].retention;
        const double H = ctx.nodes.invert_elev[source] + portDepth(ctx, source, so) -
                         ctx.nodes.invert_elev[dest];
        const double target = (H - .5 * (c.top + c.bottom)) * metres;
        const double capacity = richards::storage(p, c.porosity, target) * c.geometric_volume -
                                s.richards_water[di] - s.port_delta[di];
        volume = std::min(volume, std::max(0., capacity));
    }
    if (source_active) {
        auto& s = ctx.node_subtypes.storages.lid_state[sr];
        if (source_held && out) {
            const double held = spread(s, s.port_drain, link, volume, -1);
            s.mobile_delta -= volume - held;
            ctx.nodes.inflow[source] += held / dt;
        } else if (source_held) {
            s.port_delta[si] -= volume;
            s.quality_ports.push_back({link, si, -volume});
            ctx.nodes.inflow[source] += volume / dt;
        } else
            s.mobile_delta -= volume;
    }
    if (dest_active) {
        auto& s = ctx.node_subtypes.storages.lid_state[dr];
        double held = 0;
        if (dest_held && in) {
            held = spread(s, s.port_fill, link, volume, 1);
            ctx.nodes.outflow[dest] += held / dt;
        } else if (dest_held) {
            const auto& c = s.cells[di];
            held = s.richards
                       ? volume
                       : std::min(volume, std::max(0., (c.porosity - c.theta) * c.geometric_volume -
                                                           s.port_delta[di]));
            s.port_delta[di] += held;
            s.quality_ports.push_back({link, di, held});
            ctx.nodes.outflow[dest] += held / dt;
        }
        s.mobile_delta += volume - held;
    }
    return std::copysign(volume / dt, flow);
}
void readRichards(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // A control not yet read (or not a NODE stack yet) defers the row; one never read is ERROR
    // 209 naming it at the row. Each token is then checked as it is read, a refusal naming it
    // with legacy's code; a rule about the layer or a duplicate keeps v6's text (benchmarks #10
    // P9b). Each row's errors are located at its line.
    // A number read into v and in range when ok(v); a refusal names the token (ERROR 211).
    const auto number = [&ctx](const std::string& tok, double& v, auto ok, const char* field) {
        if (readNumber(tok, v) && ok(v))
            return true;
        ctx.errors.push_back(input::token_error(ERR_NUMBER, tok, field));
        return false;
    };
    const auto positive = [](double x) { return x > 0; };
    const auto nonnegative = [](double x) { return x >= 0; };
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto t = input::Tokenizer::tokenize(line);
        if (t.empty())
            continue;
        int control = ctx.lid_names.find(t[0]);
        if (control < 0 || control >= static_cast<int>(ctx.lid_controls.node_layers.size()) ||
            ctx.lid_controls.node_layers[control].empty()) {
            ctx.defer_row("LID_RICHARDS", line, 0);
            continue;
        }
        auto& stack = ctx.lid_controls.node_layers[control];
        if (t.size() < 2) {
            ctx.errors.push_back(input::token_error(
                ERR_ITEMS, "", "[LID_RICHARDS] expects LID_CONTROL OPTIONS or LID_CONTROL LAYER"));
            continue;
        }
        if (input::Tokenizer::to_upper(t[1]) == "OPTIONS") {
            if (t.size() < 6) {
                ctx.errors.push_back(input::token_error(
                    ERR_ITEMS, "",
                    "[LID_RICHARDS] OPTIONS needs CELLS_PER_LAYER ATOL RTOL MAX_STEP"));
                continue;
            }
            richards::Options o;
            o.enabled = true;
            if (!readWhole(t[2], 1, 256, o.cells_per_layer)) {
                ctx.errors.push_back(input::token_error(ERR_NUMBER, t[2],
                                                        "[LID_RICHARDS] CELLS_PER_LAYER (1..256)"));
                continue;
            }
            if (!number(t[3], o.atol, positive, "[LID_RICHARDS] ATOL (> 0)") ||
                !number(t[4], o.rtol, positive, "[LID_RICHARDS] RTOL (> 0)") ||
                !number(t[5], o.max_step, positive, "[LID_RICHARDS] MAX_STEP (> 0 seconds)"))
                continue;
            if (t.size() > 6) {
                ctx.errors.push_back("[LID_RICHARDS] too many items: " + line);
                continue;
            }
            if (stack.front().flow.enabled) {
                ctx.errors.push_back("[LID_RICHARDS] duplicate OPTIONS: " + line);
                continue;
            }
            stack.front().flow = o;
        } else {
            int layer = 0;
            if (!readWhole(t[1], 1, std::numeric_limits<int>::max(), layer)) {
                ctx.errors.push_back(input::token_error(
                    ERR_NUMBER, t[1], "[LID_RICHARDS] LAYER (OPTIONS or a whole number >= 1)"));
                continue;
            }
            if (t.size() < 7) {
                ctx.errors.push_back(input::token_error(
                    ERR_ITEMS, "",
                    "[LID_RICHARDS] a layer row needs THETA_R ALPHA N L SPECIFIC_STORAGE"));
                continue;
            }
            richards::Material p;
            if (!number(t[2], p.theta_r, nonnegative, "[LID_RICHARDS] THETA_R (>= 0)") ||
                !number(t[3], p.alpha, positive, "[LID_RICHARDS] ALPHA (> 0)") ||
                !number(
                    t[4], p.n, [](double x) { return x > 1; }, "[LID_RICHARDS] N (> 1)") ||
                !number(t[5], p.l, nonnegative, "[LID_RICHARDS] L (>= 0)") ||
                !number(t[6], p.specific_storage, positive,
                        "[LID_RICHARDS] SPECIFIC_STORAGE (> 0)"))
                continue;
            if (t.size() > 7) {
                ctx.errors.push_back("[LID_RICHARDS] too many items: " + line);
                continue;
            }
            if (layer > static_cast<int>(stack.size()) ||
                (stack[layer - 1].kind != LidNodeLayerKind::Media &&
                 stack[layer - 1].kind != LidNodeLayerKind::Aggregate)) {
                ctx.errors.push_back("[LID_RICHARDS] layer " + t[1] +
                                     " is not a MEDIA or AGGREGATE layer of " + t[0]);
                continue;
            }
            if (!richards::valid(p, stack[layer - 1].params[1])) {
                ctx.errors.push_back("[LID_RICHARDS] THETA_R must be below the layer's porosity: " +
                                     line);
                continue;
            }
            if (stack[layer - 1].retention.alpha > 0) {
                ctx.errors.push_back("[LID_RICHARDS] duplicate material for layer " + t[1] +
                                     " of " + t[0]);
                continue;
            }
            stack[layer - 1].retention = p;
        }
    }
}
namespace {
/**
 * @brief Refresh native pressure/moisture diagnostics from retained Richards water.
 *
 * Surface index zero has retained theta forced to zero and is excluded from held volume. Porous
 * water/volume is inverted in SI, pressure converted to native ft, theta evaluated from retention.
 * Throws on nonfinite pressure after any earlier cell updates; conserved water does not change.
 *
 * @param[in,out] s Initialized aligned cells/richards_water/richards_pressure; held_volume is
 *     reset/resummed and per-cell theta/pressure updated.
 * @param[in] stack Matching authored layer retention/storage material copies with valid positive
 *     geometry.
 * @param[in] name Node name copied only into a thrown diagnostic when pressure inversion is
 *     nonfinite.
 */
void refresh(LidNodeState& s, const std::vector<LidNodeLayer>& stack, const std::string& name) {
    s.held_volume = 0;
    for (std::size_t i = 0; i < s.cells.size(); ++i) {
        auto& cell = s.cells[i];
        if (!i) {
            cell.theta = 0;
            continue;
        }
        const auto& p = stack[cell.layer - 1].retention;
        const double h =
            richards::pressure(p, cell.porosity, s.richards_water[i] / cell.geometric_volume);
        if (!std::isfinite(h))
            throw std::runtime_error("Richards non-finite pressure at LID node " + name);
        s.richards_pressure[i] = h / metres;
        cell.theta = richards::theta(p, cell.porosity, h);
        s.held_volume += s.richards_water[i];
    }
}
}
void refreshRichardsState(SimulationContext& ctx, int r) {
    auto& st = ctx.node_subtypes.storages;
    refresh(st.lid_state[r], layers(ctx, st.lid[r].control),
            ctx.node_names.name_of(st.node_idx[r]));
}
namespace detail {
void checkMeshInterval(const LidNodeState& s, double start, double end) {
    if (!s.richards || !s.richards_mesh_pending_finish || !std::isfinite(start) || start < 0 ||
        !std::isfinite(end) || end <= start || !std::isfinite(end - start) ||
        s.richards_mesh_start != start || s.richards_completed_time != end)
        throw std::runtime_error(
            "Mesh Richards routing requires the matching accepted owner interval.");
}
richards::Column column(const SimulationContext& ctx, int r, double dt, double evaporation,
                        bool continuous) {
    const auto& st = ctx.node_subtypes.storages;
    const auto& s = st.lid_state[r];
    const int node = st.node_idx[r];
    const auto stack = layers(ctx, st.lid[r].control);
    richards::Column col;
    col.options = stack.front().flow;
    const double capture = std::max(0., ctx.nodes.lat_flow[node]) * dt;
    for (std::size_t i = 0; i < s.cells.size(); ++i) {
        const auto& c = s.cells[i];
        richards::Cell cell;
        cell.volume = c.geometric_volume * cubic_metres;
        cell.area = c.area * metres * metres;
        cell.z = (i ? .5 * (c.top + c.bottom) : c.bottom) * metres;
        cell.dz = (c.top - c.bottom) * metres;
        cell.theta_s = c.porosity;
        cell.Ks = c.conductivity * metres * std::max(0., ctx.climate_state.infil_factor);
        cell.wilting = c.wilting_point;
        cell.material = stack[c.layer - 1].retention;
        if (!i)
            cell.volume *= c.porosity;
        col.cells.push_back(cell);
        col.water.push_back(
            (i ? s.richards_water[i] : ctx.nodes.volume[node] + (continuous ? 0 : capture)) *
            cubic_metres);
    }
    if (continuous)
        col.inflow = std::max(0., ctx.nodes.lat_flow[node]) * cubic_metres;
    const double demand =
        std::max(0., evaporation * st.evap_frac[r] * s.cells.front().area) * cubic_metres;
    if (col.water[0] > 0)
        col.cells[0].potential_et = demand;
    else {
        double thickness = 0;
        for (std::size_t i = 1; i < col.cells.size(); ++i)
            thickness += col.cells[i].dz;
        for (std::size_t i = 1; i < col.cells.size(); ++i)
            col.cells[i].potential_et = demand * col.cells[i].dz / thickness;
    }
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    if (st.lid[r].bottom == LidNodeBottom::Current &&
        stack.back().kind == LidNodeLayerKind::Bottom && stack.back().params[0] > 0) {
        col.bottom = richards::Bottom::FreeDrainage;
        col.bottom_K = stack.back().params[0] / ucf::Ucf[ucf::RAINFALL][us] * metres *
                       bottomCloggingFactor(ctx, r);
    }
    return col;
}
RichardsNodeDraft draft(const SimulationContext& ctx, int r, const richards::Column& col,
                        const richards::Report& report, double dt, double completed, bool mesh) {
    const auto& st = ctx.node_subtypes.storages;
    RichardsNodeDraft d;
    d.row = r;
    d.node = st.node_idx[r];
    d.state = st.lid_state[r];
    auto& s = d.state;
    s.richards_report = report;
    s.quality_old_mobile = ctx.nodes.volume[d.node];
    s.quality_old_water = s.richards_water;
    s.quality_transfers.clear();
    const double capture =
        mesh ? report.inflow / cubic_metres : std::max(0., ctx.nodes.lat_flow[d.node]) * dt;
    s.captured_flow = capture / dt;
    s.treated_volume += capture;
    if (!mesh && capture > 0)
        s.quality_transfers.push_back({-2, -1, capture});
    d.lat_flow = ctx.nodes.lat_flow[d.node] - s.captured_flow;
    d.volume = col.water[0] / cubic_metres;
    for (std::size_t i = 1; i < col.water.size(); ++i)
        s.richards_water[i] = col.water[i] / cubic_metres;
    for (const auto& t : s.richards_report.transfers)
        s.quality_transfers.push_back(
            {t.from == 0 ? -1 : t.from, t.to == 0 ? -1 : t.to, t.volume / cubic_metres});
    s.evap_volume = s.richards_report.evaporation / cubic_metres;
    s.richards_bottom_loss =
        mesh ? 0 : std::max(0., s.richards_report.bottom_volume) / cubic_metres;
    refresh(s, layers(ctx, st.lid[r].control), ctx.node_names.name_of(d.node));
    s.richards_completed_time = completed;
    s.richards_mesh_pending_finish = mesh;
    s.richards_mesh_routed = false;
    // Richards geometry depends only on the surface cell; accepted porous
    // water does not change these curves, so the current context is read-only.
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    d.full_volume = node::getVolume(ctx.nodes, d.node, ctx.nodes.full_depth[d.node], nullptr, us,
                                    &ctx.node_subtypes);
    d.depth = node::getDepth(ctx.nodes, d.node, d.volume, nullptr, us, &ctx.node_subtypes);
    d.head = ctx.nodes.invert_elev[d.node] + d.depth;
    return d;
}
void publish(SimulationContext& ctx, RichardsNodeDraft&& d) noexcept {
    static_assert(std::is_nothrow_swappable_v<LidNodeState>);
    std::swap(ctx.node_subtypes.storages.lid_state[d.row], d.state);
    ctx.nodes.lat_flow[d.node] = d.lat_flow;
    ctx.nodes.volume[d.node] = d.volume;
    ctx.nodes.full_volume[d.node] = d.full_volume;
    ctx.nodes.rpt_full_volume[d.node] = d.full_volume;
    ctx.nodes.depth[d.node] = d.depth;
    ctx.nodes.head[d.node] = d.head;
}
void portResponses(const SimulationContext& ctx, std::vector<RichardsNodeDraft>& drafts,
                   const std::vector<const richards::Column*>& accepted, double dt, bool mesh) {
    const auto& st = ctx.node_subtypes.storages;
    std::vector<int> slot(ctx.n_nodes(), -1);
    for (std::size_t j = 0; j < drafts.size(); ++j)
        slot[drafts[j].node] = int(j);
    struct Held {
        int link;
        richards::Port out, in;
        bool fills; // water stands above the port
    };
    std::vector<std::vector<Held>> held(drafts.size());
    for (int link = 0; link < ctx.n_links(); ++link)
        for (int side = 0; side < 2; ++side) {
            const int n = side ? ctx.links.node2[link] : ctx.links.node1[link];
            const int other = side ? ctx.links.node1[link] : ctx.links.node2[link];
            if (n < 0 || other < 0 || n == other || slot[n] < 0)
                continue;
            const int j = slot[n];
            const double offset = portOffset(ctx, link, n);
            const int cell = portCell(st.lid_state[drafts[j].row], offset);
            if (cell <= 0)
                continue;
            const double z = offset * metres;
            const double h =
                (ctx.nodes.invert_elev[other] +
                 portDepth(ctx, other, portOffset(ctx, link, other)) - ctx.nodes.invert_elev[n]) *
                metres;
            // A pump lifts whatever reaches its intake and can fill a porous layer up to the soil
            // surface whatever its suction head.
            const bool pump = ctx.links.type[link] == LinkType::PUMP;
            const double source = pump ? std::max(h, accepted[j]->cells.front().z) : h;
            held[j].push_back(
                {link, {cell, pump ? z : std::max(z, h), false}, {cell, source, true}, source > z});
        }
    // Each column with held ports reruns its interval from the same start, once with every
    // port draining freely and, when a port has water above it, once with every port filling.
    std::vector<richards::Column> columns;
    std::vector<std::pair<int, bool>> owner;
    std::vector<std::vector<std::size_t>> index; // held port of each response port
    for (std::size_t j = 0; j < drafts.size(); ++j) {
        auto& state = drafts[j].state;
        state.port_drain.clear();
        state.port_fill.clear();
        state.port_capacity.clear();
        if (held[j].empty())
            continue;
        const int node = drafts[j].node;
        const auto& start = st.lid_state[drafts[j].row];
        richards::Column col = *accepted[j];
        col.water[0] =
            (ctx.nodes.volume[node] + (mesh ? 0 : std::max(0., ctx.nodes.lat_flow[node]) * dt)) *
            cubic_metres;
        for (std::size_t k = 1; k < col.water.size(); ++k)
            col.water[k] = start.richards_water[k] * cubic_metres;
        state.port_drain.assign(col.water.size(), 0);
        state.port_fill.assign(col.water.size(), 0);
        std::vector<std::size_t> drains, fills;
        col.ports.clear();
        for (std::size_t p = 0; p < held[j].size(); ++p) {
            col.ports.push_back(held[j][p].out);
            state.port_capacity.push_back({held[j][p].link, 0, 0});
            drains.push_back(p);
            if (held[j][p].fills)
                fills.push_back(p);
        }
        columns.push_back(col);
        owner.push_back({int(j), false});
        index.push_back(std::move(drains));
        if (!fills.empty()) {
            col.ports.clear();
            for (std::size_t p : fills)
                col.ports.push_back(held[j][p].in);
            columns.push_back(std::move(col));
            owner.push_back({int(j), true});
            index.push_back(std::move(fills));
        }
    }
    if (columns.empty())
        return;
    std::vector<richards::Column*> batch;
    for (auto& c : columns)
        batch.push_back(&c);
    const auto reports = richards::advance(batch, dt);
    for (std::size_t a = 0; a < columns.size(); ++a)
        if (!reports[a].ok)
            throw std::runtime_error("LID Richards port response at " +
                                     ctx.node_names.name_of(drafts[owner[a].first].node) + ": " +
                                     reports[a].error);
    for (std::size_t a = 0; a < columns.size(); ++a) {
        const auto [j, fill] = owner[a];
        auto& state = drafts[j].state;
        auto& weights = fill ? state.port_fill : state.port_drain;
        const auto& before = accepted[j]->water;
        double total = 0, delivered = 0;
        for (std::size_t k = 0; k < weights.size(); ++k) {
            const double change = columns[a].water[k] - before[k];
            weights[k] = std::max(0., fill ? change : -change) / cubic_metres;
            total += weights[k];
        }
        for (double v : reports[a].port_volume)
            delivered += v / cubic_metres;
        // A port cannot deliver more than the cells actually give up (or take up).
        const double scale = delivered > total ? total / delivered : 1;
        for (std::size_t p = 0; p < index[a].size(); ++p) {
            auto& entry = state.port_capacity[index[a][p]];
            (fill ? entry.in : entry.out) = reports[a].port_volume[p] / cubic_metres * scale;
        }
    }
}
LidNodeState routed(const SimulationContext& ctx, int r) {
    const auto& st = ctx.node_subtypes.storages;
    auto s = st.lid_state[r];
    if (s.richards_water.size() != s.cells.size() || s.port_delta.size() != s.cells.size())
        throw std::runtime_error("Invalid Mesh Richards accepted port layout.");
    for (std::size_t i = 0; i < s.cells.size(); ++i) {
        if (!std::isfinite(s.port_delta[i]))
            throw std::runtime_error("Nonfinite Mesh Richards accepted port water.");
        if (!i && s.port_delta[i] != 0)
            throw std::runtime_error(
                "Mesh Richards surface port water belongs to the mobile owner.");
        s.richards_water[i] += s.port_delta[i];
    }
    refresh(s, layers(ctx, st.lid[r].control), ctx.node_names.name_of(st.node_idx[r]));
    return s;
}
}
bool validateRichardsRouting(const SimulationContext& ctx, double dt) {
    const auto& st = ctx.node_subtypes.storages;
    const LidNodeState* first = nullptr;
    for (int r = 0; r < st.count(); ++r) {
        const auto& s = st.lid_state[r];
        if (!s.richards || st.lid[r].bottom != LidNodeBottom::MeshAquifer)
            continue;
        detail::checkMeshInterval(s, ctx.current_time,
                                  first ? first->richards_completed_time
                                        : s.richards_completed_time);
        if (s.richards_mesh_routed)
            throw std::runtime_error("Mesh Richards owner interval was already routed.");
        const double interval = s.richards_completed_time - s.richards_mesh_start;
        if (!std::isfinite(dt) || dt <= 0 ||
            std::abs(dt - interval) >
                8 * std::numeric_limits<double>::epsilon() *
                    std::max({1., dt, s.richards_mesh_start, s.richards_completed_time}))
            throw std::runtime_error(
                "Mesh Richards global routing duration differs from its accepted owner interval.");
        first = &s;
    }
    return first != nullptr;
}
void prepareRichardsStep(SimulationContext& ctx, double dt, double evaporation,
                         bool mesh_prepared) {
    if (mesh_prepared)
        validateRichardsRouting(ctx, dt);
    auto& st = ctx.node_subtypes.storages;
    // Refuse the whole batch before capturing forcing or changing any owner.
    for (int r = 0; r < st.count(); ++r)
        if (!mesh_prepared && st.lid_state[r].richards &&
            st.lid[r].bottom == LidNodeBottom::MeshAquifer)
            throw std::runtime_error(
                "Mesh Richards nodes require joint aquifer owner preparation.");
    std::vector<richards::Column> columns;
    std::vector<int> rows;
    columns.reserve(st.count());
    rows.reserve(st.count());
    for (int r = 0; r < st.count(); ++r)
        if (st.lid_state[r].richards && st.lid[r].bottom != LidNodeBottom::MeshAquifer) {
            rows.push_back(r);
            columns.push_back(detail::column(ctx, r, dt, evaporation));
        }
    if (columns.empty())
        return;
    std::vector<richards::Column*> batch;
    for (auto& c : columns)
        batch.push_back(&c);
    auto reports = richards::advance(batch, dt);
    for (std::size_t a = 0; a < rows.size(); ++a)
        if (!reports[a].ok)
            throw std::runtime_error("LID Richards at " +
                                     ctx.node_names.name_of(st.node_idx[rows[a]]) + ": " +
                                     reports[a].error);
    std::vector<detail::RichardsNodeDraft> drafts;
    std::vector<const richards::Column*> accepted;
    for (std::size_t a = 0; a < rows.size(); ++a) {
        drafts.push_back(
            detail::draft(ctx, rows[a], columns[a], reports[a], dt, ctx.current_time + dt));
        accepted.push_back(&columns[a]);
    }
    detail::portResponses(ctx, drafts, accepted, dt, false);
    for (auto& d : drafts)
        detail::publish(ctx, std::move(d));
}
}
