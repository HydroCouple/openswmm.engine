// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Corinne Wiesner-Friedman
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
 * @file ConduitBed.cpp
 * @brief Run-time section installation and the conduit beds built on it.
 */

#include "ConduitBed.hpp"

#include <algorithm>
#include <cmath>

#include "../core/Constants.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../input/PostParseResolver.hpp"
#include "../transport/components/ReactionModule/ReactionGeometry.hpp"
#include "ChebSection.hpp"
#include "Link.hpp"
#include "Routing.hpp"
#include "XSectBatch.hpp"
#include "XSectBoundary.hpp"

namespace openswmm {

bool installSectionBoundary(SimulationContext& ctx, Router& router, int link, const double* xi,
                            const double* yi, const double* bulge, int n, bool is_open,
                            fv::GeomChangePolicy pol, double* displaced_out) {
    const auto uj = static_cast<std::size_t>(link);
    const bool running = (ctx.state == EngineState::RUNNING);
    double displaced_ft3 = 0.0;

    // The boundary compiler shifts the chain so its lowest point sits at
    // y = 0, because every accessor measures depth from the section's own
    // invert. Capture the shift first: y = 0 in the CALLER's frame is the
    // conduit's invert elevation, so a boundary whose minimum is above 0 sits
    // on a raised bed (sediment, a liner floor) and the conduit's flow bed has
    // to rise with it. Without this the fill reads as EXTRA capacity near the
    // invert — a flat sediment bed is wider there than the round invert it
    // replaced — which is the opposite of what the caller asked for.
    double bed_offset = yi[0];
    for (int i = 1; i < n; ++i)
        bed_offset = std::min(bed_offset, yi[static_cast<std::size_t>(i)]);
    if (bed_offset < 0.0)
        bed_offset = 0.0; // below the invert: no bed rise

    std::vector<xsboundary::BElem> elems;
    // A bulge is tan(sweep/4), dimensionless: it needs no unit conversion.
    if (xsboundary::fromArcSpec(xi, yi, bulge, n, elems) != 0)
        return false;

    // The open flag is part of the compiled section: a closed chain has a
    // crown, which is what makes the Preissmann slot (and hence a finite
    // surcharge depth) apply, and compile() takes a different branch for an
    // open channel (see ChebSection::is_open).
    chebsec::ChebSection cs{};
    if (chebsec::compile(cs, elems.data(), static_cast<int>(elems.size()), is_open) != 0)
        return false;
    if (!(cs.y_full > 0.0) || !(cs.a_full > 0.0))
        return false;

    // Everything the router could still refuse is checked now, on the candidate,
    // before a single field changes: a refused call must leave the link, the
    // section list and the solver exactly as they were. (The link may be a
    // DUMMY conduit the FV mesh never meshed, or the closure may have no slot.)
    if (running) {
        XSectParams cand{};
        cand.type = link::translateShape(XsectShape::POLYGON);
        cand.y_full = cs.y_full;
        cand.a_full = cs.a_full;
        cand.w_max = cs.w_max;
        cand.r_full = cs.r_full;
        cand.s_full = cs.s_full;
        cand.s_max = cs.s_max;
        cand.cheb = &cs;
        if (!router.canRefreshConduitGeometry(ctx, link, cand))
            return false;
    }

    // The section takes a slot of the pool rather than appending one per call.
    // Before the run nothing reads the pool, so a section no other link shares
    // is overwritten in place. During a run the solver reconciles the cells
    // against the OLD section through the mesh's pointer into the pool, so the
    // link's slot is left alone and a free slot (or a new one) is taken; the
    // old slot is released once the refresh below is done, and the next change
    // takes it back. A client re-applying a section thousands of times (a slowly
    // filling sediment bed) therefore holds at most two slots.
    const int old_idx = ctx.links.xsect_cheb_idx[uj];
    const int cheb_idx = input::take_cheb_slot(ctx, link, /*reuse_own=*/!running);
    ctx.cheb_boundaries[static_cast<std::size_t>(cheb_idx)] = elems;
    ctx.cheb_sections[static_cast<std::size_t>(cheb_idx)] = cs;
    const auto& stored = ctx.cheb_sections[static_cast<std::size_t>(cheb_idx)];

    ctx.links.xsect_shape[uj] = XsectShape::POLYGON;
    ctx.links.xsect_cheb_idx[uj] = cheb_idx;
    ctx.links.xsect_y_full[uj] = stored.y_full;
    ctx.links.xsect_a_full[uj] = stored.a_full;
    ctx.links.xsect_w_max[uj] = stored.w_max;
    ctx.links.xsect_r_full[uj] = stored.r_full;
    ctx.links.xsect_s_full[uj] = stored.s_full;
    ctx.links.xsect_s_max[uj] = stored.s_max;
    ctx.links.xsect_yw_max[uj] = stored.yw_max;
    // The installed boundary is the link's section now. It names no curve, so
    // a save writes it as the XPOLYGON curve <link>_XSECT with scale 1 and
    // this open flag (see InpWriter), and swmm_link_get_xsect reports the same.
    ctx.links.pump_curve_name[uj].clear();
    ctx.links.xsect_geom1[uj] = 1.0;
    ctx.links.xsect_geom2[uj] = is_open ? 1.0 : 0.0;
    ctx.links.xsect_geom3[uj] = 0.0;
    ctx.links.xsect_geom4[uj] = 0.0;
    ++ctx.xsect_generation;

    // Conveyance, full flow and the derived conduit scalars are all functions
    // of the section; the same helper every other cross-section setter here
    // uses recomputes them.
    input::recompute_conduit_flow_properties(ctx, link);

    if (!running) {
        // Router::init has not run; nothing cached yet.
        if (cheb_idx != old_idx)
            input::release_cheb_slot(ctx, old_idx);
        return true;
    }

    if (!router.refreshConduitGeometry(ctx, link, pol, 0.001 * ctx.elapsed_ms, bed_offset,
                                       &displaced_ft3))
        return false;
    // Every cell and face of the link evaluates through the new slot now;
    // nothing reads the old one any more.
    input::release_cheb_slot(ctx, old_idx);

    // Record each link only ONCE, however many times its section is changed
    // during the run: SWMMEngine::end() reports this list's SIZE as "N link(s)
    // had their cross-section changed", and a caller reasonably re-applying a
    // polygon repeatedly (e.g. tracking a slowly filling sediment bed) would
    // otherwise inflate that count to the number of CALLS rather than the
    // number of LINKS. A linear scan is fine — this fires only on an explicit,
    // rare API call, never on the routing hot path, so the list stays small.
    if (std::find(ctx.xsect_runtime_changed_links.begin(), ctx.xsect_runtime_changed_links.end(),
                  link) == ctx.xsect_runtime_changed_links.end())
        ctx.xsect_runtime_changed_links.push_back(link);
    if (displaced_out)
        *displaced_out = displaced_ft3;
    return true;
}

namespace {

constexpr double kBedStep = 0.005;  ///< installed bed heights are multiples of this share of h
constexpr double kBedMove = 0.0075; ///< the bed is re-cut once it has moved this share of h
constexpr double kBedCap = 0.8;     ///< highest bed, as a share of h
constexpr double kGrainToKs = 2.5;  ///< roughness length of a grain bed over its grain size

} // namespace

std::string ConduitBeds::init(SimulationContext& ctx) {
    auto& rx = ctx.reactions;
    clean_.clear();
    rx.bed_height.clear();
    rx.bed_width.clear();
    rx.bed_ks.clear();
    rx.bed_reference_area.clear();
    if (rx.bed_species.empty())
        return {};
    if (ctx.options.routing_model != RoutingModel::FV)
        return "[REACTION_BED] needs FLOW_ROUTING FV: only the finite volume solver can adopt a "
               "conduit section that changes during the run.";
    if (!rx.wall_geometry)
        return "[REACTION_BED] needs [REACTION_OPTIONS] WALL_GEOMETRY YES: a bed species' mass is "
               "its density times the conduit's reference wall area.";
    const auto nl = static_cast<std::size_t>(ctx.n_links());
    clean_.assign(nl, {});
    std::vector<double> reference(nl, 0.0);
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const int r = ctx.link_subtypes.conduit_row(j);
        if (r < 0 || ctx.links.xsect_shape[uj] == XsectShape::DUMMY)
            continue;
        const XSectParams xs =
            link::buildXSectParams(ctx.links, uj, &ctx.transect_tables, &ctx.cheb_sections);
        Clean c;
        c.h = xs.y_full;
        switch (ctx.links.xsect_shape[uj]) {
        case XsectShape::CIRCULAR:
            c.kind = 1;
            break;
        case XsectShape::RECT_CLOSED:
        case XsectShape::RECT_OPEN:
            c.kind = 2;
            c.b = xs.w_max;
            c.open = ctx.links.xsect_shape[uj] == XsectShape::RECT_OPEN;
            break;
        case XsectShape::TRAPEZOIDAL:
            c.kind = 3;
            c.open = true;
            c.b = xsect::getWofY(xs, 0.0);
            // The authored side slopes when the link carries them; otherwise symmetric sides
            // that give the section's own top width.
            if (ctx.links.xsect_geom1[uj] > 0.0) {
                c.s1 = ctx.links.xsect_geom3[uj];
                c.s2 = ctx.links.xsect_geom4[uj];
            } else {
                c.s1 = c.s2 = 0.5 * (xsect::getWofY(xs, c.h) - c.b) / c.h;
            }
            break;
        default:
            return "[REACTION_BED] conduit '" + ctx.link_names.names()[uj] +
                   "' is not circular, rectangular or trapezoidal: a bed can be cut only out "
                   "of those sections.";
        }
        const auto& conduits = ctx.link_subtypes.conduits;
        const auto ur = static_cast<std::size_t>(r);
        const double length =
            conduits.true_length[ur] > 0 ? conduits.true_length[ur] : conduits.length[ur];
        c.volume = length * std::max(1, conduits.barrels[ur]);
        reference[uj] = transport::reactionWallArea(ctx, true, j, true);
        if (c.h > 0.0 && c.volume > 0.0 && reference[uj] > 0.0)
            clean_[uj] = c;
        else
            reference[uj] = 0.0;
    }
    rx.bed_height.assign(nl, 0.0);
    rx.bed_width.assign(nl, 0.0);
    rx.bed_ks.assign(nl, 0.0);
    rx.bed_reference_area = std::move(reference);
    return {};
}

void ConduitBeds::update(SimulationContext& ctx, Router& router) {
    auto& rx = ctx.reactions;
    if (clean_.empty())
        return;
    const auto ns = static_cast<std::size_t>(rx.n_species());
    const double length_ucf = ucf::UCF(ucf::LENGTH, ctx.options);
    for (std::size_t uj = 0; uj < clean_.size(); ++uj) {
        Clean& c = clean_[uj];
        if (c.kind == 0 || (uj + 1) * ns > rx.msx_link_conc.size())
            continue;
        // Deposit volume of one barrel per unit length, and its volume-weighted grain size.
        double volume = 0.0, grain = 0.0;
        for (const auto& bed : rx.bed_species) {
            const double v =
                std::max(rx.msx_link_conc[uj * ns + static_cast<std::size_t>(bed.species)], 0.0) *
                rx.bed_reference_area[uj] / bed.bulk_density / ucf::FT3_TO_L;
            volume += v;
            grain += v * bed.grain_size;
        }
        const double area = volume / c.volume;
        // Height of a flat bed of that area in the clean section.
        double z = 0.0;
        if (c.kind == 1) {
            const double rad = 0.5 * c.h;
            double lo = 0.0, hi = c.h;
            for (int it = 0; it < 60; ++it) {
                z = 0.5 * (lo + hi);
                const double theta = 2.0 * std::acos(1.0 - z / rad);
                (0.5 * rad * rad * (theta - std::sin(theta)) < area ? lo : hi) = z;
            }
        } else {
            const double s = c.s1 + c.s2;
            z = s > 0.0 ? (std::sqrt(c.b * c.b + 2.0 * s * area) - c.b) / s : area / c.b;
        }
        z = std::min(z, kBedCap * c.h);
        const double step = kBedStep * c.h;
        if (std::fabs(z - c.height) <= kBedMove * c.h)
            continue;
        const double target = std::max(step, std::round(z / step) * step);
        if (target == c.height)
            continue;

        // The clean section cut off at the bed, counterclockwise from the bed's left end, with
        // y measured from the conduit's invert.
        double x[5], y[5], bulge[5] = {0.0, 0.0, 0.0, 0.0, 0.0}, width = 0.0;
        int n = 4;
        if (c.kind == 1) {
            const double rad = 0.5 * c.h;
            const double half = std::sqrt(target * (c.h - target));
            const double start = std::atan2(target - rad, half);
            const double sweep = constants::PI - 2.0 * start;
            n = 5;
            for (int i = 0; i < 5; ++i) {
                const double phi = start + 0.25 * i * sweep;
                x[i] = rad * std::cos(phi);
                y[i] = rad + rad * std::sin(phi);
                bulge[i] = i < 4 ? std::tan(sweep / 16.0) : 0.0;
            }
            width = 2.0 * half;
        } else {
            x[0] = -c.s1 * target;
            x[1] = c.b + c.s2 * target;
            x[2] = c.b + c.s2 * c.h;
            x[3] = -c.s1 * c.h;
            y[0] = y[1] = target;
            y[2] = y[3] = c.h;
            width = x[1] - x[0];
        }
        const double ks = kGrainToKs * (volume > 0.0 ? grain / volume : 0.0) / length_ucf;
        const int link = static_cast<int>(uj);
        router.setConduitBed(link, width, ks);
        if (!installSectionBoundary(ctx, router, link, x, y, bulge, n, c.open,
                                    fv::GeomChangePolicy::CONSERVE_VOLUME, nullptr)) {
            router.setConduitBed(link, rx.bed_width[uj], rx.bed_ks[uj]);
            ctx.warnings.push_back("[REACTION_BED] the bed of conduit '" +
                                   ctx.link_names.names()[uj] +
                                   "' could not be installed; its section stays as it is.");
            c.kind = 0;
            continue;
        }
        c.height = target;
        rx.bed_height[uj] = target;
        rx.bed_width[uj] = width;
        rx.bed_ks[uj] = ks;
    }
}

} // namespace openswmm
