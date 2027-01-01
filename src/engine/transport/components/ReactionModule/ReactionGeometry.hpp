// SPDX-License-Identifier: Apache-2.0

/**
 * @file      ReactionGeometry.hpp
 * @brief     Geometric quantities required by reaction components.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include "../../../core/UnitConversion.hpp"
#include "../../../core/SimulationContext.hpp"
#include "../../../hydraulics/Link.hpp"
#include "../../../hydraulics/XSectBatch.hpp"
#include "../../../hydraulics/fv/FvKernels.hpp"
#include "../../../core/Constants.hpp"
#include "../../../data/ReactionTokens.hpp"
#include <algorithm>
#include <cmath>

namespace openswmm::transport {
/**
 * @brief Convert native square feet to configured reaction wall/dry-store area units.
 * @param[in] units M2, CM2 or FT2/other selector.
 * @return .09290304 for m2/ft2,929.0304 for cm2/ft2, otherwise1. Pure/allocation-free.
 */
inline double reactionAreaFactor(ReactionAreaUnits units) {
    return units == ReactionAreaUnits::M2    ? .09290304
           : units == ReactionAreaUnits::CM2 ? 929.0304
                                             : 1.;
}
// Contact area is explicit for tanks and non-conduit links. Conduits use the
// wetted perimeter of the actual section (including tabulated sections),
// physical routing length and barrel count. No tank shape is inferred.
/**
 * @brief Resolve explicit or hydraulic wetted reaction wall area for an element.
 * @param[in] c Stable wall override rows and prepared native conduit geometry/subtype tables.
 * @param[in] link_element True identifies a link, false a node.
 * @param[in] e Native element ID; explicit matching override returned before generic validity
 * check.
 * @param[in] reference True uses full section depth, false accepted current link depth. Explicit
 * area overrides use same fixed value for reference and active requests.
 * @return Declared AREA_UNITS area; first explicit row wins verbatim, otherwise conduit wetted
 * perimeter*true/nominal length*max(barrels,1) converted from ft2. No implicit node geometry;
 * returns0 for absent/nonconduit/invalid/nonpositive depth or radius. No finite/range repair,
 * allocation or mutation.
 */
inline double reactionWallArea(const SimulationContext& c, bool link_element, int e,
                               bool reference = false) {
    for (const auto& row : c.reactions.wall_areas)
        if (row.link == link_element && row.element == e)
            return row.area;
    if (!link_element || e < 0 || e >= c.n_links())
        return 0;
    const int r = c.link_subtypes.conduit_row(e);
    if (r < 0)
        return 0;
    // A conduit with a bed keeps the reference area of its clean section: the cut-down section
    // must not change the mass its densities stand for.
    const auto& bed_area = c.reactions.bed_reference_area;
    if (reference && static_cast<std::size_t>(e) < bed_area.size() && bed_area[e] > 0)
        return bed_area[e];
    const double y = reference ? c.links.xsect_y_full[e] : c.links.depth[e];
    if (!(y > 0))
        return 0;
    const auto xs = link::buildXSectParams(c.links, e, &c.transect_tables, &c.cheb_sections);
    const double area = xsect::getAofY(xs, y), radius = xsect::getRofY(xs, y);
    if (!(radius > 0))
        return 0;
    const auto& conduits = c.link_subtypes.conduits;
    const double length = r < int(conduits.true_length.size()) && conduits.true_length[r] > 0
                              ? conduits.true_length[r]
                              : conduits.length[r];
    return area / radius * length * std::max(1, conduits.barrels[r]) *
           reactionAreaFactor(c.reactions.area_units);
}
/**
 * @brief Attached inventory of one WALL species over every link and node of the network.
 * @param[in] c Prepared wall geometry and sized msx_link_conc / msx_node_conc densities.
 * @param[in] s Valid WALL species index.
 * @return Sum of density * reference wall area, species units. Under EULERIAN_ARD a link's
 * density is the length-weighted mean of its cells, so this is their total too.
 */
inline double reactionAttachedMass(const SimulationContext& c, int s) {
    const auto ns = static_cast<std::size_t>(c.reactions.n_species());
    double total = 0.;
    for (const bool link_element : {false, true}) {
        const auto& density = link_element ? c.reactions.msx_link_conc : c.reactions.msx_node_conc;
        for (std::size_t e = 0; e * ns < density.size(); ++e)
            total += density[e * ns + static_cast<std::size_t>(s)] *
                     reactionWallArea(c, link_element, static_cast<int>(e), true);
    }
    return total;
}
/**
 * @brief Compute active wetted reaction wall area per litre of water.
 * @param[in] c Stable prepared wall/geometry configuration.
 * @param[in] link_element True link, false node identity.
 * @param[in] e Valid element ID for geometry resolution.
 * @param[in] volume Native water ft3; only>.0353147 triggers geometry lookup.
 * @return Declared area units/L using28.317L/ft3, else0. No state/clock change or physical
 * validation.
 */
inline double reactionAreaVolume(const SimulationContext& c, bool link_element, int e,
                                 double volume) {
    return volume > .0353147 ? reactionWallArea(c, link_element, e) / (volume * ucf::FT3_TO_L) : 0.;
}
/**
 * @brief Build per-species active-to-reference wall coverage multipliers.
 * @param[in] c Stable configured species wall flags and prepared wall/geometry arrays.
 * @param[in] link_element True selects link identity, false node.
 * @param[in] e Valid native element ID.
 * @param[in] volume Water ft3; <=one litre/NaN uses active area0.
 * @param[out] scales Resized/reset n_species to1 for BULK and clamp(active/reference,0,1) for
 * WALL; reference<=0 gives WALL0. Owns no geometry pointers after return.
 * @note Allocation can throw; no physical/clock mutation. Caller owns exclusive output and
 * stable inputs.
 */
inline void reactionWallScales(const SimulationContext& c, bool link_element, int e, double volume,
                               std::vector<double>& scales) {
    scales.assign(c.reactions.n_species(), 1.);
    const double reference = reactionWallArea(c, link_element, e, true);
    const double active = volume > .0353147 ? reactionWallArea(c, link_element, e) : 0;
    for (int s = 0; s < c.reactions.n_species(); ++s)
        if (c.reactions.species_is_wall[s])
            scales[s] = reference > 0 ? std::clamp(active / reference, 0., 1.) : 0.;
}
/**
 * @brief Test whether any compiled expression reads D, Q, U, RE, US, FF, RAIN or RH.
 * @param[in] rx Compiled reaction system; scans the whole shared token pool.
 * @return True when a hydraulic variable must be supplied; a system that reads none skips the
 * section lookups entirely. No allocation or mutation.
 */
inline bool reactionUsesHydraulics(const ReactionData& rx) {
    for (const auto& token : rx.token_pool)
        if (token.op == RxToken::PUSH_HYDVAR &&
            (token.idx <= int(RxHydVar::FF) || token.idx == int(RxHydVar::RAIN) ||
             token.idx == int(RxHydVar::RH)))
            return true;
    return false;
}
/**
 * @brief Test whether one compiled expression reads a hydraulic variable, directly or by a term.
 * @param[in] rx Compiled reaction system with acyclic terms.
 * @param[in] span Compiled expression span.
 * @param[in] var Variable looked for.
 * @return True when any reachable token pushes it. No allocation or mutation.
 */
inline bool reactionReadsHydVar(const ReactionData& rx, const RxExprSpan& span, RxHydVar var) {
    for (int i = span.begin; i < span.begin + span.len; ++i) {
        const auto& token = rx.token_pool[static_cast<std::size_t>(i)];
        if ((token.op == RxToken::PUSH_HYDVAR && token.idx == int(var)) ||
            (token.op == RxToken::PUSH_TERM &&
             reactionReadsHydVar(rx, rx.term_expr[static_cast<std::size_t>(token.idx)], var)))
            return true;
    }
    return false;
}
/**
 * @brief Derive shear velocity, friction factor and Reynolds number from Manning's law.
 * @param[in] u Mean speed magnitude (ft/s).
 * @param[in] radius Hydraulic radius (ft), positive.
 * @param[in] n Manning roughness (US customary form with constants::PHI).
 * @param[out] hydvar RxHydVar tuple; writes U, RE, US and FF only.
 * @note FF = 8 g n^2 / (PHI^2 R^(1/3)) and US = U sqrt(FF / 8), which is sqrt(g R S_f) with
 * the Manning friction slope; RE = 4 R U / VISCOS. Nonpositive radius or roughness leaves US
 * and FF zero. Pure/allocation-free.
 */
inline void reactionFrictionVars(double u, double radius, double n, double* hydvar) {
    hydvar[int(RxHydVar::U)] = u;
    if (!(radius > 0))
        return;
    hydvar[int(RxHydVar::RE)] = 4. * radius * u / constants::VISCOS;
    if (!(n > 0))
        return;
    const double ff =
        8. * constants::GRAVITY * n * n / (constants::PHI * constants::PHI * std::cbrt(radius));
    hydvar[int(RxHydVar::FF)] = ff;
    hydvar[int(RxHydVar::US)] = u * std::sqrt(ff / 8.);
}
/**
 * @brief Fill D, Q, U, RE, US, FF and RH for one network element from its current hydraulics.
 * @param[in] c Stable prepared geometry and current link/node state (ft, cfs); results are in project units.
 * @param[in] link_element True link, false node.
 * @param[in] e Native element ID; invalid leaves all six zero.
 * @param[out] hydvar RxHydVar tuple; the six hydraulic slots and RH are reset, others untouched.
 * @note A node supplies D (its water depth) and Q (the magnitude of its total hydraulic inflow,
 * the flow that advances its HRT). A conduit supplies midpoint depth, total
 * flow magnitude, per-barrel mean speed and hydraulic radius at that depth and the
 * Manning-derived friction variables; a dry conduit and a non-conduit link supply Q only. No allocation or mutation.
 */
/**
 * @brief Convert a D..FF tuple from internal units (ft, cfs, ft/s) to the project's units.
 * @param[in] options Project FLOW_UNITS, which fix the length and flow units.
 * @param[in,out] hydvar RxHydVar tuple; D, U and US scale by length, Q by flow.
 */
inline void reactionHydraulicsToProjectUnits(const SimulationOptions& options, double* hydvar) {
    const double length = ucf::UCF(ucf::LENGTH, options);
    hydvar[int(RxHydVar::D)] *= length;
    hydvar[int(RxHydVar::Q)] *= ucf::UCF(ucf::FLOW, options);
    hydvar[int(RxHydVar::U)] *= length;
    hydvar[int(RxHydVar::US)] *= length;
}

inline void reactionHydraulics(const SimulationContext& c, bool link_element, int e,
                               double* hydvar) {
    for (int i = int(RxHydVar::D); i <= int(RxHydVar::FF); ++i)
        hydvar[i] = 0.;
    hydvar[int(RxHydVar::RH)] = 0.;
    if (e < 0)
        return;
    if (!link_element) {
        if (e < c.n_nodes()) {
            hydvar[int(RxHydVar::D)] = c.nodes.depth[e];
            hydvar[int(RxHydVar::Q)] = std::abs(c.nodes.inflow[e]);
            reactionHydraulicsToProjectUnits(c.options, hydvar);
        }
        return;
    }
    if (e >= c.n_links())
        return;
    const double q = std::abs(c.links.flow[e]);
    hydvar[int(RxHydVar::Q)] = q;
    const int r = c.link_subtypes.conduit_row(e);
    const double y = c.links.depth[e];
    if (r >= 0 && y > 0) {
        hydvar[int(RxHydVar::D)] = y;
        const auto xs = link::buildXSectParams(c.links, e, &c.transect_tables, &c.cheb_sections);
        const double area = xsect::getAofY(xs, y);
        const auto& conduits = c.link_subtypes.conduits;
        if (area > 0) {
            const double radius = xsect::getRofY(xs, y);
            reactionFrictionVars(q / (area * std::max(1, conduits.barrels[r])), radius,
                                 conduits.roughness[r], hydvar);
            // FV_FRICTION DARCY_WEISBACH: FF and US follow the law the flow solver applies.
            if (c.options.routing_model == RoutingModel::FV &&
                c.options.fv.friction == fv::Friction::DARCY_WEISBACH &&
                xs.type != static_cast<int>(XSectShape::FORCE_MAIN) && radius > 0) {
                const double u = hydvar[int(RxHydVar::U)];
                const double ff = fv::kernels::frictionFactorDW(
                    u, radius,
                    fv::kernels::roughnessLengthOfManning(conduits.rough_factor[r], xs.r_full));
                hydvar[int(RxHydVar::FF)] = ff;
                hydvar[int(RxHydVar::US)] = u * std::sqrt(ff / 8.);
            }
            // A conduit with a flat bed ([REACTION_BED]): wall and bed share the perimeter.
            const auto& rx = c.reactions;
            if (static_cast<std::size_t>(e) < rx.bed_width.size() && rx.bed_width[e] > 0 &&
                radius > 0) {
                const double u = hydvar[int(RxHydVar::U)];
                const double perimeter = area / (std::max(1, conduits.barrels[r]) * radius);
                const double share = std::min(rx.bed_width[e] / perimeter, 1.);
                const double ff = hydvar[int(RxHydVar::FF)] +
                                  share * (fv::kernels::frictionFactorDW(u, radius, rx.bed_ks[e]) -
                                           hydvar[int(RxHydVar::FF)]);
                hydvar[int(RxHydVar::FF)] = ff;
                hydvar[int(RxHydVar::US)] = u * std::sqrt(ff / 8.);
            }
            hydvar[int(RxHydVar::RH)] = std::max(radius, 0.) * ucf::UCF(ucf::LENGTH, c.options);
        }
    }
    reactionHydraulicsToProjectUnits(c.options, hydvar);
}
} // namespace openswmm::transport
