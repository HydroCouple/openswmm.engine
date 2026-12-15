// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Farzan Zeinali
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
 * @file      DwDeviceBinding.cpp
 * @brief     DWSolver's side of the device Picard loop: scope, arrays, steps and pulls.
 *
 * @details These DWSolver members connect the classic dynamic wave solver to a device marcher
 *          (DwDeviceMarcher.hpp). deviceScope() says whether a model is inside the device path's
 *          scope; attachDeviceMarcher() binds a marcher to the network; deviceArrays() and
 *          solverArrays() point a step::Arrays at the solver's and the context's arrays;
 *          executeOnDevice() and courantStepOnDevice() run a routing step's Picard loop and the
 *          Courant step search on the marcher, called from DWSolver::execute and
 *          DWSolver::getRoutingStep; pullDeviceState() brings solver-only arrays back to the
 *          host; deviceStepAllowed() detaches the marcher when an input outside the scope
 *          appears during the run.
 *
 * @see DwDeviceMarcher.hpp, ../DynamicWave.hpp
 * @ingroup engine_hydraulics
 *
 * @author    Farzan Zeinali
 * @license   Apache-2.0
 */

#include "../DynamicWave.hpp"
#include "DwDeviceMarcher.hpp"
#include "DwKernels.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../core/SimulationContext.hpp"

#include <cctype>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace openswmm {
namespace dynwave {

std::string DWSolver::deviceScope(const SimulationContext& ctx) const {
#if defined(SWMM_XSECT_FAST_LOOKUP) || defined(SWMM_FAST_MANNING_POW)
    return "a fast-math geometry or friction build";
#endif
    if (ctx.options.xsect_geometry != XsectGeometryMode::LEGACY)
        return "XSECT_GEOMETRY is not LEGACY";
    if (surcharge_method != SurchargeMethod::EXTRAN && surcharge_method != SurchargeMethod::SLOT)
        return "SURCHARGE_METHOD is not EXTRAN or SLOT";
    if (node_continuity != NodeContinuity::EXPLICIT)
        return "NODE_CONTINUITY is not EXPLICIT";
    if (anderson_accel)
        return "Anderson acceleration";
    if (unsteady_friction != 0)
        return "unsteady friction";

    const auto& nodes = ctx.nodes;
    for (int i = 0; i < n_nodes_; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const std::string name = ctx.node_names.name_of(i);
        const NodeType type = nodes.type[ui];
        if (type != NodeType::JUNCTION && type != NodeType::OUTFALL)
            return "node " + name + " is not a junction or outfall";
        if (ui < nodes.is_virtual.size() && nodes.is_virtual[ui])
            return "virtual junction " + name;
        if (ui < nodes.is_inlet.size() && nodes.is_inlet[ui])
            return "inlet junction " + name;
        if (ctx.node_subtypes.storage_row(i) >= 0)
            return "node " + name + " has a storage row";
        if (nodes.storage_area[ui] > 0.0)
            return "junction " + name + " has a chamber area";
        if (ui < ctx.coupled_node.size() && ctx.coupled_node[ui])
            return "2D-coupled node " + name;
        const int row = ctx.node_subtypes.outfall_row(i);
        if (type == NodeType::OUTFALL && row < 0)
            return "outfall " + name + " has no outfall row";
        if (type == NodeType::OUTFALL) {
            const OutfallType bc =
                ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(row)];
            if (bc != OutfallType::FREE && bc != OutfallType::NORMAL && bc != OutfallType::FIXED)
                return "outfall " + name + " is not FREE, NORMAL or FIXED";
        }
    }
    if (ctx.inlet_usages.count() > 0)
        return "street inlets";
    if (!ctx.surface_outfall_link_limit.empty())
        return "2D surface outfall coupling";

    const auto& links = ctx.links;
    const auto& CD = ctx.link_subtypes.conduits;
    for (int j = 0; j < n_links_; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const std::string name = ctx.link_names.name_of(j);
        if (links.type[uj] != LinkType::CONDUIT)
            return "link " + name + " is not a conduit";
        const XsectShape shape = links.xsect_shape[uj];
        if (shape != XsectShape::CIRCULAR && shape != XsectShape::RECT_CLOSED)
            return "conduit " + name + " is not CIRCULAR or RECT_CLOSED";
        const int row = ctx.link_subtypes.conduit_row(j);
        if (row < 0)
            return "conduit " + name + " has no conduit row";
        const auto ur = static_cast<std::size_t>(row);
        if (CD.barrels[ur] != 1)
            return "conduit " + name + " has more than one barrel";
        if (CD.culvert_code[ur] != 0)
            return "conduit " + name + " is a culvert";
        if (CD.seep_rate[ur] != 0.0)
            return "conduit " + name + " seeps";
        if (ur < CD.gw_coupled.size() && CD.gw_coupled[ur])
            return "conduit " + name + " is aquifer-coupled";
    }
    if (n_conduits_ == 0)
        return "a network with no conduits";
    // The device arrays are indexed by conduit; with every link a conduit, conduit c must be link
    // c and ConduitData row c, so the solver's link arrays serve as conduit arrays as they are.
    for (int ci = 0; ci < n_conduits_; ++ci) {
        const auto uci = static_cast<std::size_t>(ci);
        if (tile_uj_[uci] != ci || tile_crow_[uci] != ci)
            return "conduit rows out of link order";
    }
    return {};
}

step::Arrays DWSolver::solverArrays() {
    step::Arrays A;
    A.n_nodes = n_nodes_;
    A.n_conduits = n_conduits_;
    A.area_old = area_old_.data();
    A.node_converged = xnode_.converged.data();
    A.node_sumdqdh_cond = xnode_.sumdqdh_cond.data();
    A.node_sumdqdh = xnode_.sumdqdh.data();
    A.node_new_surf_area = xnode_.new_surf_area.data();
    A.node_old_surf_area = xnode_.old_surf_area.data();
    A.node_is_surcharged = xnode_.is_surcharged.data();
    A.node_dydt = xnode_.dYdT.data();
    A.conduit_q1 = q1_.data();
    A.conduit_bypassed = bypassed_.data();
    A.depth1 = depth1_.data();
    A.depth2 = depth2_.data();
    A.depth_mid = depth_mid_.data();
    A.h1 = h1_.data();
    A.h2 = h2_.data();
    A.fasnh = fasnh_.data();
    A.width1 = width1_.data();
    A.width2 = width2_.data();
    A.width_mid = width_mid_.data();
    A.surf_area1 = surf_area1_.data();
    A.surf_area2 = surf_area2_.data();
    A.area1 = area1_.data();
    A.area2 = area2_.data();
    A.area_mid = area_mid_.data();
    A.hrad1 = hrad1_.data();
    A.hrad_mid = hrad_mid_.data();
    A.wcap_d1 = wcap_d1_.data();
    A.wcap_d2 = wcap_d2_.data();
    A.wcap_dm = wcap_dm_.data();
    A.new_flow = new_flow_.data();
    A.dqdh = dqdh_.data();
    A.velocity = velocity_.data();
    A.froude = froude_.data();
    A.sigma = sigma_.data();
    static_assert(sizeof(MomentumCategory) == sizeof(std::uint8_t) &&
                      static_cast<std::uint8_t>(MomentumCategory::SKIP_DRY) == step::kSkipDry &&
                      static_cast<std::uint8_t>(MomentumCategory::MANNING_OPEN) ==
                          step::kManningOpen &&
                      static_cast<std::uint8_t>(MomentumCategory::MANNING_CLOSED_FS) ==
                          step::kManningClosedFs &&
                      static_cast<std::uint8_t>(MomentumCategory::MANNING_CLOSED_FULL) ==
                          step::kManningClosedFull,
                  "step::k* momentum codes must match MomentumCategory");
    A.category = reinterpret_cast<std::uint8_t*>(category_.data());
    return A;
}

step::Arrays DWSolver::deviceArrays(SimulationContext& ctx) {
    step::Arrays A = solverArrays();
    A.surcharge_method = static_cast<int>(surcharge_method);
    A.omega = omega;
    A.normal_flow_ltd = ctx.options.normal_flow_ltd;
    A.inertial_damping = ctx.options.inertial_damping;
    A.head_tol = head_tol;
    A.min_surf_area = min_surf_area_;
    A.allow_ponding = ctx.options.allow_ponding ? 1 : 0;

    A.node_invert = ctx.nodes.invert_elev.data();
    A.node_is_outfall = device_outfalls_.is_outfall.data();
    A.node_outfall_flap = device_outfalls_.flap.data();
    A.node_outfall_link = device_outfalls_.link.data();
    A.node_outfall_type = device_outfalls_.type.data();
    A.node_outfall_offset = device_outfalls_.offset.data();
    A.node_outfall_stage = device_outfalls_.stage.data();

    A.n_csr = static_cast<int>(csr_link_.size());
    A.csr_row = csr_row_.data();
    A.csr_link = csr_link_.data();
    A.csr_is_n2 = csr_is_n2_.data();

    const auto& nd = ctx.nodes;
    A.node_old_depth = nd.old_depth.data();
    A.node_old_volume = nd.old_volume.data();
    A.node_old_net_inflow = nd.old_net_inflow.data();
    A.node_lat_flow = nd.lat_flow.data();
    A.node_losses = nd.losses.data();
    A.node_full_depth = nd.full_depth.data();
    A.node_crown_elev = nd.crown_elev.data();
    A.node_ponded_area = nd.ponded_area.data();
    A.node_sur_depth = nd.sur_depth.data();
    A.node_rpt_full_volume = nd.rpt_full_volume.data();
    A.node_degree = nd.degree.data();

    A.conduit_link = tile_uj_.data();
    A.conduit_n1 = tile_n1_.data();
    A.conduit_n2 = tile_n2_.data();
    A.conduit_shape = tile_xsect_batch_shape_.data();
    A.conduit_has_offset = tile_has_offset_.data();
    A.conduit_offset1 = tile_z1_off_.data();
    A.conduit_offset2 = tile_z2_off_.data();
    A.conduit_y_full = tile_y_full_.data();
    A.conduit_a_full = tile_a_full_.data();
    A.conduit_r_full = tile_r_full_.data();
    A.conduit_w_max = tile_w_max_.data();
    A.conduit_s_full = ctx.links.xsect_s_full.data();
    A.conduit_s_max = ctx.links.xsect_s_max.data();
    A.conduit_length = tile_length_.data();
    A.conduit_beta = tile_beta_.data();
    A.conduit_q_max = tile_q_max_.data();
    A.conduit_links_length = tile_links_length_.data();
    A.conduit_mod_length = ctx.link_subtypes.conduits.mod_length.data();
    A.conduit_rough_factor = tile_rough_factor_.data();
    A.conduit_barrels = tile_barrels_d_.data();
    A.conduit_is_closed = tile_is_closed_.data();
    A.conduit_has_losses = tile_has_losses_.data();
    A.conduit_loss_inlet = tile_loss_inlet_.data();
    A.conduit_loss_outlet = tile_loss_outlet_.data();
    A.conduit_loss_avg = tile_loss_avg_.data();
    A.conduit_q_limit = tile_q_limit_.data();
    A.conduit_has_flap_gate = tile_has_flap_gate_.data();
    A.conduit_direction = tile_direction_.data();

    A.conduit_setting = ctx.links.setting.data();
    A.conduit_old_flow = ctx.links.old_flow.data();

    A.node_depth = ctx.nodes.depth.data();
    A.node_head = ctx.nodes.head.data();
    A.node_volume = ctx.nodes.volume.data();
    A.node_overflow = ctx.nodes.overflow.data();
    A.node_held_volume = ctx.nodes.held_volume.data();
    A.node_inflow = ctx.nodes.inflow.data();
    A.node_outflow = ctx.nodes.outflow.data();

    // FlowClass is an int8_t enumeration, stored as the kernels' codes.
    A.flow_class = reinterpret_cast<std::int8_t*>(ctx.links.flow_class.data());

    // In scope, conduit c is link c and ConduitData row c (deviceScope).
    A.link_flow = ctx.links.flow.data();
    A.link_dqdh = ctx.links.dqdh.data();
    A.link_depth = ctx.links.depth.data();
    A.link_volume = ctx.links.volume.data();
    auto& conduits = ctx.link_subtypes.conduits;
    A.full_state = conduits.full_state.data();
    A.inlet_control = conduits.inlet_control.data();
    A.normal_flow_limited = conduits.normal_flow_limited.data();

    A.tables = step::hostTables();
    return A;
}

DwDeviceLink::DwDeviceLink(const DwDeviceLink& other) {
    if (other.marcher && other.current && other.host_groups != kDwPullAll)
        throw std::logic_error(
            "copy of a dynamic wave solver whose state is on the device; pull it first");
}

DwDeviceLink& DwDeviceLink::operator=(const DwDeviceLink& other) {
    if (this != &other) {
        DwDeviceLink copy(other);
        *this = std::move(copy);
    }
    return *this;
}

void DWSolver::pullDeviceState(unsigned groups) const {
    if (!device_.marcher || !device_.current)
        return;
    const unsigned missing = groups & kDwPullAll & ~device_.host_groups;
    if (missing == 0)
        return;
    DwDevicePull request;
    request.groups = missing;
    // The solver is never a const object: Router and RestartState own it as a plain member.
    request.host = const_cast<DWSolver*>(this)->solverArrays();
    const DwDeviceResult r = device_.marcher->pull(request);
    if (!r.ok)
        throw std::runtime_error(std::string("dynamic wave device state download failed: ") +
                                 (r.error ? r.error : "unknown error"));
    device_.host_groups |= r.pulled;
}

void DWSolver::attachDeviceMarcher(std::shared_ptr<IDwDeviceMarcher> marcher,
                                   const SimulationContext& ctx) {
    // Called after init(), which has replaced every array: the old device state is dropped.
    device_ = DwDeviceLink{};
    if (!marcher)
        return;
    static_assert(step::kOutfallFree == static_cast<int>(OutfallType::FREE) &&
                      step::kOutfallNormal == static_cast<int>(OutfallType::NORMAL) &&
                      step::kOutfallFixed == static_cast<int>(OutfallType::FIXED),
                  "step::kOutfall* codes must match OutfallType");
    const auto nn = static_cast<std::size_t>(n_nodes_);
    DwDeviceOutfalls& o = device_outfalls_;
    o.is_outfall.assign(nn, 0);
    o.flap.assign(nn, 0);
    o.link.assign(nn, -1);
    o.type.assign(nn, step::kOutfallFree);
    o.offset.assign(nn, 0.0);
    o.stage.assign(nn, 0.0);
    o.nodes.clear();
    // deviceScope() has checked every outfall has a row of type FREE, NORMAL or FIXED; the
    // outfall-to-link map (outfall::buildOutfallLinkMap) is built before init().
    const auto& outs = ctx.node_subtypes.outfalls;
    for (int i = 0; i < n_nodes_; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.nodes.type[ui] != NodeType::OUTFALL)
            continue;
        o.is_outfall[ui] = 1;
        o.nodes.push_back(i);
        const auto r = static_cast<std::size_t>(ctx.node_subtypes.outfall_row(i));
        o.flap[ui] = outs.has_flap_gate[r] ? 1 : 0;
        o.link[ui] = outs.link_idx[r];
        o.type[ui] = static_cast<int>(outs.bc_type[r]);
        o.offset[ui] = outs.link_offset[r];
        o.stage[ui] = outs.param[r];
    }
    DwDeviceNetwork network;
    network.host = deviceArrays(const_cast<SimulationContext&>(ctx));
    marcher->bind(network);
    device_.marcher = std::move(marcher);
}

bool DWSolver::deviceStepAllowed(SimulationContext& ctx) {
    const char* why = nullptr;
    for (std::size_t i = 0; i < ctx.coupled_node.size() && !why; ++i)
        if (ctx.coupled_node[i])
            why = "a 2D-coupled node";
    if (!why && !ctx.surface_outfall_link_limit.empty())
        why = "2D surface outfall coupling";
    const auto& ramp = ctx.node_subtypes.outfalls.ramp_2d;
    for (std::size_t r = 0; r < ramp.size() && !why; ++r)
        if (ramp[r] > 0.0)
            why = "a 2D tailwater at an outfall";
    for (const int node : device_outfalls_.nodes) {
        const int row = ctx.node_subtypes.outfall_row(node);
        if (row < 0) {
            why = "an outfall without a boundary";
            break;
        }
        const auto type = ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(row)];
        if (type != OutfallType::FREE && type != OutfallType::NORMAL &&
            type != OutfallType::FIXED) {
            why = "an unsupported outfall boundary";
            break;
        }
    }
    // The forcing API overrides the stage independently of the FIXED row
    // written by swmm_node_set_head_boundary. Only the latter is mirrored.
    const auto& f = ctx.forcing;
    for (std::size_t i = 0; i < f.node_head_boundary_mode.size() && !why; ++i)
        if (f.node_head_boundary_mode[i] == ForcingMode::OVERRIDE &&
            ctx.nodes.type[i] == NodeType::OUTFALL)
            why = "an outfall stage forced through the API";
    for (std::size_t j = 0; j < f.link_seepage_mode.size() && !why; ++j)
        if (f.link_seepage_mode[j] != ForcingMode::NONE)
            why = "conduit seepage forced through the API";
    const auto& gw = ctx.link_subtypes.conduits.gw_coupled;
    for (std::size_t r = 0; r < gw.size() && !why; ++r)
        if (gw[r])
            why = "an aquifer-coupled conduit";
    if (!why)
        return true;

    std::string token = device_.marcher->label();
    for (char& c : token)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    ctx.warnings.push_back(
        format_warning(WARN_DW_BACKEND_CPU, token, std::string("(") + why + " during the run)"));
    // The CPU loop runs from here on, on the host's arrays.
    pullDeviceState(kDwPullAll);
    device_ = DwDeviceLink{};
    return false;
}

int DWSolver::executeOnDevice(SimulationContext& ctx, double dt, bool& converged) {
    DwDeviceStep step;
    step.dt = dt;
    step.max_trials = max_trials;
    step.upload_all = !device_.current;
    // swmm_node_set_head_boundary can make an outfall FIXED at a new stage during the run; the
    // marcher uploads the rows that changed.
    const auto& outs = ctx.node_subtypes.outfalls;
    for (const int i : device_outfalls_.nodes) {
        const auto r = static_cast<std::size_t>(ctx.node_subtypes.outfall_row(i));
        device_outfalls_.type[static_cast<std::size_t>(i)] = static_cast<int>(outs.bc_type[r]);
        device_outfalls_.stage[static_cast<std::size_t>(i)] = outs.param[r];
    }
    step.host = deviceArrays(ctx);
    // From here the device holds the latest solver-only arrays, also when the call fails.
    device_.current = true;
    device_.host_groups = 0;
    const DwDeviceResult r = device_.marcher->execute(step);
    if (!r.ok)
        throw std::runtime_error(std::string("dynamic wave device loop failed: ") +
                                 (r.error ? r.error : "unknown error"));
    device_.host_groups = r.pulled;
    converged = r.converged;
    return r.iterations;
}

void DWSolver::courantStepOnDevice(SimulationContext& ctx, double fixed_step, double courant_factor,
                                   double& dt_min, int& min_link, int& min_node) {
    DwCourantStep in;
    in.fixed_step = fixed_step;
    in.courant_factor = courant_factor;
    in.upload_all = !device_.current;
    in.host = deviceArrays(ctx);
    const DwCourantResult r = device_.marcher->courantStep(in);
    if (!r.ok)
        throw std::runtime_error(std::string("dynamic wave device Courant step failed: ") +
                                 (r.error ? r.error : "unknown error"));
    if (in.upload_all) {
        device_.current = true;
        device_.host_groups = kDwPullAll;
    }
    dt_min = r.dt;
    min_link = r.link;
    min_node = r.node;
}

} // namespace dynwave
} // namespace openswmm
