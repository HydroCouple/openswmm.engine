/**
 * @file      NetworkMeshBuilder.cpp
 * @brief     Implementation of the FV network mesh construction.
 *
 * @see NetworkMeshBuilder.hpp
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "NetworkMeshBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <tuple>

#include "FvKernels.hpp"
#include "SectionGeometry.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../Culvert.hpp"
#include "../Link.hpp"
#include "../Node.hpp"
#include "../../core/Constants.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../core/UnitConversion.hpp"

namespace openswmm::fv {

namespace {

/// One end of one conduit attached to a node.
struct Attachment {
    int conduit = -1; ///< ConduitData row
    int end = 0;      ///< 0 = conduit's upstream (node1) end, 1 = downstream
};

/**
 * @brief Build consistent FV area/width/pressure-integral closure geometry.
 *
 * Nonpositive/NaN full depth leaves a reset disabled closure. Polynomial open
 * rectangle/trapezoid/triangle uses analytic coefficients. Other shapes sample kClosurePanels+1
 * depths with tapered slot, use exact-width or PCHIP slopes, Fritsch-Carlson monotonic limiter,
 * cubic integrals and area-uniform inverse brackets. Areas/widths aggregate barrels; hydraulic
 * radius remains per barrel. No heap allocation, section validation or ownership transfer.
 *
 * @param[in,out] g Borrowed initialized native geometry with live section tables, positive y_full
 *     and coherent barrel/slot parameters; closure_tbl/a_crown/i1_crown replaced.
 */
void buildClosure(FvGeometry& g) {
    FvClosure& c = g.closure_tbl;
    c = FvClosure{};
    const int N = kClosurePanels;
    if (!(g.y_full > 0.0))
        return;

    c.y_full = g.y_full;
    c.dh = g.y_full / static_cast<double>(N);
    c.inv_dh = static_cast<double>(N) / g.y_full;
    c.t_slot = g.t_slot;
    c.r_full = g.r_full;
    const double bs = g.barrel_scale;
    const double band = g.y_full - g.y_crown;
    const XSectParams& xs = g.xs;

    if (g.is_open && secgeom::isPolynomialOpen(xs.type)) {
        c.kind = kClosurePolynomial;
        switch (static_cast<XSectShape>(xs.type)) {
        case XSectShape::RECT_OPEN:
            c.c2 = 0.0;
            c.c1 = bs * xs.w_max;
            c.p0 = bs * xs.w_max;
            c.p1 = bs * (2.0 - xs.s_bot);
            break;
        case XSectShape::TRAPEZOIDAL:
            c.c2 = bs * xs.s_bot;
            c.c1 = bs * xs.y_bot;
            c.p0 = bs * xs.y_bot;
            c.p1 = bs * xs.r_bot;
            break;
        default: // TRIANGULAR
            c.c2 = bs * xs.s_bot;
            c.c1 = 0.0;
            c.p0 = 0.0;
            c.p1 = bs * 2.0 * xs.r_bot;
            break;
        }
        c.a_crown = (c.c2 * g.y_full + c.c1) * g.y_full;
        c.i1_crown = (c.c2 * g.y_full / 3.0 + 0.5 * c.c1) * g.y_full * g.y_full;
        c.inv_a_crown_n = (c.a_crown > 0.0) ? static_cast<double>(N) / c.a_crown : 0.0;
    } else {
        c.kind = kClosureTabulated;
        for (int i = 0; i <= N; ++i) {
            const double h = g.y_full * static_cast<double>(i) / static_cast<double>(N);
            double a = bs * secgeom::areaOfDepth(xs, h);
            double w = bs * secgeom::widthOfDepth(xs, h);
            const double r = secgeom::hydRadOfDepth(xs, h);
            if (band > 0.0 && h > g.y_crown) {
                const double s = (h - g.y_crown) / band;
                a += g.t_slot * band * kernels::slotRampIntegral(s);
                w += g.t_slot * kernels::slotRamp(s);
            }
            c.A[i] = a;
            c.M[i] = (w > 0.0) ? w : 0.0;
            c.R[i] = (r > 0.0) ? r : 0.0;
        }
        c.A[0] = 0.0;
        c.R[N] = g.r_full;

        // Node slopes. For a closed-form section the exact top width IS dA/dh
        // and is used directly. For a table-defined section the legacy W table
        // is an INDEPENDENT tabulation that is not the derivative of the
        // legacy A table (the very inconsistency this closure exists to
        // remove), so the slopes come from the A samples themselves: the
        // PCHIP three-point formula (harmonic mean of the adjacent secants),
        // which is monotone by construction and keeps T consistent with A.
        if (!secgeom::hasClosedForm(xs.type)) {
            double d[kClosurePanels];
            for (int i = 0; i < N; ++i)
                d[i] = (c.A[i + 1] - c.A[i]) * c.inv_dh;
            c.M[0] = d[0];
            c.M[N] = d[N - 1];
            for (int i = 1; i < N; ++i) {
                if (d[i - 1] > 0.0 && d[i] > 0.0)
                    c.M[i] = 2.0 / (1.0 / d[i - 1] + 1.0 / d[i]);
                else
                    c.M[i] = 0.0;
            }
            // Keep the slot's own slope at the crown node: above it the
            // closure is the slot line, and continuity of T there is what the
            // taper band is for.
            if (band > 0.0)
                c.M[N] = std::max(c.M[N], g.t_slot);
        }

        // Fritsch–Carlson: with the exact width as node slope the limiter
        // almost never engages, but it is what makes monotonicity a property
        // of the table rather than of the shape.
        for (int i = 0; i < N; ++i) {
            const double delta = (c.A[i + 1] - c.A[i]) * c.inv_dh;
            if (!(delta > 0.0)) {
                c.M[i] = 0.0;
                c.M[i + 1] = 0.0;
                continue;
            }
            double alpha = c.M[i] / delta, beta = c.M[i + 1] / delta;
            if (alpha < 0.0) {
                alpha = 0.0;
                c.M[i] = 0.0;
            }
            if (beta < 0.0) {
                beta = 0.0;
                c.M[i + 1] = 0.0;
            }
            const double s2 = alpha * alpha + beta * beta;
            if (s2 > 9.0) {
                const double tau = 3.0 / std::sqrt(s2);
                c.M[i] = tau * alpha * delta;
                c.M[i + 1] = tau * beta * delta;
            }
        }

        // I₁ = running integral of the panel cubics (Hermite quadrature).
        c.I1[0] = 0.0;
        for (int i = 0; i < N; ++i)
            c.I1[i + 1] = c.I1[i] + c.dh * (0.5 * (c.A[i] + c.A[i + 1]) +
                                            c.dh / 12.0 * (c.M[i] - c.M[i + 1]));
        c.a_crown = c.A[N];
        c.i1_crown = c.I1[N];
        c.inv_a_crown_n = (c.a_crown > 0.0) ? static_cast<double>(N) / c.a_crown : 0.0;

        // Area-uniform panel index for the inverse.
        for (int k = 0; k <= N; ++k) {
            const double ak = c.a_crown * static_cast<double>(k) / static_cast<double>(N);
            int lo = 0, hi = N;
            while (hi - lo > 1) {
                const int mid = (lo + hi) / 2;
                if (c.A[mid] <= ak)
                    lo = mid;
                else
                    hi = mid;
            }
            c.j_of_a[k] = static_cast<int16_t>((lo > N - 1) ? N - 1 : lo);
        }
    }

    g.a_crown = c.a_crown;
    g.i1_crown = c.i1_crown;
}

} // namespace

// ===========================================================================
// buildGeometry
// ===========================================================================

// Aggregate geometry contract is documented in NetworkMeshBuilder.hpp.
bool nodeCanPond(const SimulationContext& ctx, std::size_t i) {
    return ctx.nodeMayPond(i) && ctx.nodes.ponded_area[i] > 0.0 &&
           ctx.nodes.type[i] != NodeType::OUTFALL;
}

void refreshNodePonding(const SimulationContext& ctx, NetworkMeshData& mesh) {
    const std::size_t n = std::min(mesh.node_ponded_area.size(), mesh.node_can_pond.size());
    for (std::size_t i = 0; i < n && i < static_cast<std::size_t>(ctx.n_nodes()); ++i) {
        mesh.node_ponded_area[i] = ctx.nodes.ponded_area[i];
        mesh.node_can_pond[i] = static_cast<uint8_t>(nodeCanPond(ctx, i));
    }
}

void buildGeometry(const XSectParams& xs, bool is_open, double slot_celerity, FvGeometry& g,
                   int barrels) {
    g.xs = xs;
    g.barrels = std::max(1, barrels);
    g.barrel_scale = static_cast<double>(g.barrels);
    // Area and width are aggregate over the barrels; depth and hydraulic radius
    // are per barrel and unscaled.
    g.y_full = xs.y_full;
    g.a_full = g.barrel_scale * xs.a_full;
    g.w_max = g.barrel_scale * xs.w_max;
    g.r_full = xs.r_full;
    g.is_open = is_open ? uint8_t{1} : uint8_t{0};

    if (is_open) {
        // No crown: the section simply continues with vertical walls above
        // y_full. One code path with the closed case — the "slot" width is just
        // the section's own top width there, so celerity stays physical.
        g.y_crown = xs.y_full;
        g.t_slot = (g.w_max > 0.0) ? g.w_max : 1.0;
    } else {
        // T_slot from the DESIGN celerity: c = √(g·A_full/T_slot). Making the
        // celerity the user-facing knob (FV_SLOT_CELERITY) rather than the
        // width keeps the accuracy/cost trade explicit — physical acoustic
        // speeds (~1000+ ft/s) would crush the global CFL step.
        g.y_crown = constants::SLOT_CROWN_CUTOFF * xs.y_full;
        const double c = (slot_celerity > 1.0) ? slot_celerity : 1.0;
        g.t_slot = kernels::kGravity * g.a_full / (c * c);
        // Never let the slot be wider than the section it pressurizes — that
        // would make the "slot" the dominant storage and understate surge.
        const double cap = 0.05 * ((g.w_max > 0.0) ? g.w_max : 1.0);
        if (g.t_slot > cap)
            g.t_slot = cap;
        if (g.t_slot <= 0.0)
            g.t_slot = 1.0e-6;
    }

    const double band = g.y_full - g.y_crown;
    g.a_crown = g.a_full + g.t_slot * band * 0.5; // ∫₀¹ ramp = ½

    buildClosure(g);
}

// ===========================================================================
// buildNetworkMesh
// ===========================================================================

MeshBuildReport buildNetworkMesh(SimulationContext& ctx, const FvOptions& opts,
                                 NetworkMeshData& mesh) {
    MeshBuildReport rep;
    mesh.clear();

    const int n_links = ctx.n_links();
    const int n_nodes = ctx.n_nodes();
    const auto& CD = ctx.link_subtypes.conduits;
    const int n_cond = CD.count();

    // -----------------------------------------------------------------------
    // Nodes
    // -----------------------------------------------------------------------
    mesh.node_invert.resize(static_cast<std::size_t>(n_nodes));
    mesh.node_full_depth.resize(static_cast<std::size_t>(n_nodes));
    mesh.node_ponded_area.resize(static_cast<std::size_t>(n_nodes));
    mesh.node_sur_depth.resize(static_cast<std::size_t>(n_nodes));
    mesh.node_can_pond.resize(static_cast<std::size_t>(n_nodes));
    mesh.node_kind.resize(static_cast<std::size_t>(n_nodes));
    mesh.node_vj_face.assign(static_cast<std::size_t>(n_nodes), -1);
    mesh.node_area.assign(static_cast<std::size_t>(n_nodes), constants::MIN_SURFAREA);
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        mesh.node_invert[ui] = ctx.nodes.invert_elev[ui];
        mesh.node_full_depth[ui] = ctx.nodes.full_depth[ui];
        mesh.node_ponded_area[ui] = ctx.nodes.ponded_area[ui];
        mesh.node_sur_depth[ui] = ctx.nodes.sur_depth[ui];
        // Same eligibility rule as DW (nodeCanPond). A 2D-coupled junction's
        // footprint is assigned by the 2D router AFTER this build; see
        // refreshNodePonding.
        mesh.node_can_pond[ui] = static_cast<uint8_t>(nodeCanPond(ctx, ui));
        uint8_t kind = kNodeJunction;
        if (ui < ctx.nodes.is_virtual.size() && ctx.nodes.is_virtual[ui])
            kind = kNodeVirtual;
        else if (ctx.nodes.type[ui] == NodeType::STORAGE || ctx.nodes.storage_area[ui] > 0.0)
            kind = kNodeStorage;
        else if (ctx.nodes.type[ui] == NodeType::OUTFALL)
            kind = kNodeOutfall;
        mesh.node_kind[ui] = kind;

        // Match node::getVolume's JUNCTION branch exactly: V = full_volume *
        // depth / full_depth, with full_volume defaulting to MIN_SURFAREA *
        // full_depth. Storage nodes use their real curve instead (below).
        const double fd = ctx.nodes.full_depth[ui];
        const double fvol = ctx.nodes.full_volume[ui];
        mesh.node_area[ui] = (fd > 0.0 && fvol > 0.0) ? fvol / fd : constants::MIN_SURFAREA;
    }

    // A street inlet's capture node has no rim under FV routing either (issue
    // #32, EPA dae725b1): it never floods or ponds, and its water returns to
    // the street through the inlet by the head difference across it
    // (inlet::InletSolver::computeAll). A surcharge depth this large keeps
    // every rim formula finite and also marks the node sealed.
    if (ctx.options.routing_model == RoutingModel::FV) {
        constexpr double kCaptureSurDepth = 1.0e4; // ft
        const auto& usages = ctx.inlet_usages;
        if (usages.count() > 0)
            mesh.node_inlet.assign(static_cast<std::size_t>(n_nodes), uint8_t{0});
        for (int k = 0; k < usages.count(); ++k) {
            const auto uk = static_cast<std::size_t>(k);
            const int m = usages.node_index[uk];
            if (m < 0 || m >= n_nodes)
                continue;
            mesh.node_sur_depth[static_cast<std::size_t>(m)] = kCaptureSurDepth;
            mesh.node_can_pond[static_cast<std::size_t>(m)] = 0;
            mesh.node_inlet[static_cast<std::size_t>(m)] = 1;
            // The street (bypass) node: the inlet conduit's downstream end.
            const int li = usages.link_index[uk];
            const int j =
                (li >= 0) ? ctx.links.node2[static_cast<std::size_t>(li)] : usages.node_host[uk];
            if (j >= 0 && j < n_nodes)
                mesh.node_inlet[static_cast<std::size_t>(j)] = 1;
        }
    }

    // Flatten STORAGE geometry into a monotone depth→volume table so the solver
    // can invert volume → depth without reaching into SimulationContext (the
    // GPU plugin cannot). The engine's own node::getVolume remains the
    // authority for reported volumes — the Router glue recomputes them from the
    // published depth — so this table only has to be accurate enough to march.
    mesh.node_vol_off.assign(static_cast<std::size_t>(n_nodes), -1);
    mesh.node_vol_dmax.assign(static_cast<std::size_t>(n_nodes), 0.0);
    mesh.node_vol_atop.assign(static_cast<std::size_t>(n_nodes), 0.0);
    {
        const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        for (int i = 0; i < n_nodes; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (mesh.node_kind[ui] != kNodeStorage)
                continue;
            // SurDepth is a pressure allowance, not shaft height: a sealed node's table
            // ends at its rim, and above it the node holds next to nothing. A node
            // with no MaxDepth and no pipe to give it one is as deep as its SurDepth.
            const double full = ctx.nodes.full_depth[ui];
            const double sur = ctx.nodes.sur_depth[ui];
            const bool sealed = full > 0.0 && sur > 0.0;
            const double dmax = full > 0.0 ? full : sur > 0.0 ? sur : 1.0;
            // A curve with no area at any depth has no depth for a volume: the
            // table is zero throughout, and the first water to arrive reads as
            // dmax. Such a node stores nothing, so it is a junction here.
            if (node::getVolume(ctx.nodes, i, dmax, &ctx.tables, us, &ctx.node_subtypes) <= 0.0) {
                mesh.node_kind[ui] = kNodeJunction;
                continue;
            }
            mesh.node_vol_off[ui] = static_cast<int>(mesh.node_vol_tbl.size());
            mesh.node_vol_dmax[ui] = dmax;
            const double dd = dmax / static_cast<double>(kNodeVolSamples - 1);
            for (int k = 0; k < kNodeVolSamples; ++k) {
                const double d = static_cast<double>(k) * dd;
                mesh.node_vol_tbl.push_back(
                    node::getVolume(ctx.nodes, i, d, &ctx.tables, us, &ctx.node_subtypes));
            }
            mesh.node_vol_atop[ui] =
                ctx.nodes.storage_area[ui] > 0.0 ? 0.0
                : sealed                         ? constants::MIN_SURFAREA
                         : std::max(node::getSurfArea(ctx.nodes, i, dmax, &ctx.tables, us,
                                                      &ctx.node_subtypes),
                                    constants::MIN_SURFAREA);
        }
    }

    // -----------------------------------------------------------------------
    // Per-conduit geometry + cell allocation
    // -----------------------------------------------------------------------
    // One section block per DISTINCT (section, barrels, open) — plan Phase 1f.
    mesh.geom.clear();
    {
        const auto un_cond = static_cast<std::size_t>(n_cond);
        mesh.conduit_section.assign(un_cond, -1);
        mesh.conduit_roughness.assign(un_cond, 0.01);
        mesh.conduit_rough_factor.assign(un_cond, 0.0);
        mesh.conduit_ks.assign(un_cond, 0.0);
        mesh.conduit_bed_width.assign(un_cond, 0.0);
        mesh.conduit_bed_ks.assign(un_cond, 0.0);
        mesh.conduit_loss_inlet.assign(un_cond, 0.0);
        mesh.conduit_loss_outlet.assign(un_cond, 0.0);
        mesh.conduit_slope.assign(un_cond, 0.0);
        mesh.conduit_culvert_code.assign(un_cond, 0);
        mesh.conduit_culvert_curve.assign(un_cond, hydkernels::CulvertCurve{});
        mesh.conduit_culvert_mitered.assign(un_cond, 0);
    }
    mesh.conduit_cell_begin.assign(static_cast<std::size_t>(n_cond), -1);
    mesh.conduit_cell_count.assign(static_cast<std::size_t>(n_cond), 0);
    mesh.conduit_link.assign(static_cast<std::size_t>(n_cond), -1);

    rep.min_dx = 1.0e30;

    // Tabulation memo. buildGeometry() runs ~2,200 areaOfDepth evaluations plus
    // 127 bracketed root solves per call, and its result depends only on
    // (cross-section, open/closed, slot celerity, barrels) — slot celerity
    // being constant across this loop. Real models have tens of distinct
    // sections and can have hundreds of thousands of conduits, so without a
    // memo this dominates initialize().
    //
    // The key is an explicit tuple of every XSectParams field rather than the
    // struct's bytes: the struct has padding, whose contents are unspecified,
    // so memcmp would report spurious mismatches. The three table pointers are
    // part of the key — same pointer means the same transect table, and two
    // identical tables at different addresses merely miss the memo, which is
    // safe. (After the STREET/CUSTOM memoization in the resolver, links sharing
    // a street already share one table address, so they hit.)
    using GeomKey = std::tuple<int, int, int, double, double, double, double, double, double,
                               double, double, double, double, double, const double*, const double*,
                               const double*, int, const void*, int, bool>;
    const auto geom_key = [](const XSectParams& x, int barrels, bool is_open) {
        // x.cheb must be part of the key: two links can share every scalar
        // summary field above (y_full, a_full, w_max, ...) while pointing at
        // different compiled boundaries — e.g. two POLYGON curves with the
        // same envelope but a different profile — and without this, the
        // second link would silently inherit the first's tabulated geometry.
        return GeomKey{x.type,
                       x.culvert_code,
                       x.transect,
                       x.y_full,
                       x.w_max,
                       x.yw_max,
                       x.a_full,
                       x.r_full,
                       x.s_full,
                       x.s_max,
                       x.y_bot,
                       x.a_bot,
                       x.s_bot,
                       x.r_bot,
                       x.area_tbl,
                       x.hrad_tbl,
                       x.width_tbl,
                       x.transect_tbl_size,
                       static_cast<const void*>(x.cheb),
                       barrels,
                       is_open};
    };
    std::map<GeomKey, int> geom_memo; // key -> conduit row already tabulated

    // Slot-cap transparency tally (surfaced once after the loop): where
    // g·A_full/c² exceeds the 5%-of-top-width cap, the cap sets the slot and
    // the requested FV_SLOT_CELERITY is inert for that conduit — its
    // effective celerity is the cap-implied √(g·A_full/T_cap).
    int n_closed = 0, n_capped = 0;
    double c_implied_max = 0.0;

    for (int r = 0; r < n_cond; ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int j = CD.link_idx[ur];
        if (j < 0 || j >= n_links)
            continue;
        const auto uj = static_cast<std::size_t>(j);

        // A DUMMY conduit is connectivity, not a channel: it declares that
        // water leaving one node arrives at another with no section, no
        // storage and no head loss. Legacy isTrueConduit (dynwave.c:411-414)
        // is false for it and DW never momentum-solves one — it is routed as a
        // pass-through by findNonConduitFlow. Do the same here: leave the row
        // unmeshed (cell_begin −1, count 0, conduit_link −1, so every downstream
        // consumer skips it) and pick it up in the structure loop below.
        //
        // This has to be tested on the SHAPE, before buildXSectParams, rather
        // than falling through to the zero-geometry check: that check must stay
        // an error for a link whose geometry genuinely failed to resolve.
        if (ctx.links.xsect_shape[uj] == XsectShape::DUMMY)
            continue;

        mesh.conduit_link[ur] = j;

        XSectParams xs =
            link::buildXSectParams(ctx.links, uj, &ctx.transect_tables, &ctx.cheb_sections);
        if (xs.y_full <= 0.0 || xs.a_full <= 0.0) {
            // A control volume needs a real section. A link whose geometry
            // never resolved cannot be marched. (DUMMY shapes are handled
            // above and never reach here.)
            rep.errors.push_back("FV routing: conduit '" + ctx.link_names.name_of(j) +
                                 "' has no usable cross-section (full depth/area is zero). "
                                 "FLOW_ROUTING FV requires every conduit to carry real geometry.");
            continue;
        }

        // Per-INSTANCE isOpen, not isOpen(xs.type): a POLYGON (or any
        // section carrying a compiled boundary under XSECT_GEOMETRY
        // EXACT) has no shape code the int overload can classify, so it
        // falls to `default: return false` and an open channel would be
        // built as a closed pipe (slot and all). Identical for every
        // other shape -- the overload forwards to isOpen(int) when no
        // compiled boundary is attached.
        const bool is_open = xsect::isOpen(xs);
        int sec;
        if (const auto hit = geom_memo.find(geom_key(xs, CD.barrels[ur], is_open));
            hit != geom_memo.end()) {
            // Shared section block (plan Phase 1f): the block carries nothing
            // per-conduit any more, so every conduit with this key points at
            // the same entry. Same bytes → bit-identical to the per-conduit
            // copies it replaces.
            sec = hit->second;
        } else {
            sec = static_cast<int>(mesh.geom.size());
            mesh.geom.emplace_back();
            buildGeometry(xs, is_open, opts.slot_celerity, mesh.geom.back(), CD.barrels[ur]);
            geom_memo.emplace(geom_key(xs, CD.barrels[ur], is_open), sec);
        }
        mesh.conduit_section[ur] = sec;
        const FvGeometry& g = mesh.geom[static_cast<std::size_t>(sec)];
        if (!g.is_open) {
            const double c_req = std::max(opts.slot_celerity, 1.0);
            const double uncapped = kernels::kGravity * g.a_full / (c_req * c_req);
            const double cap = 0.05 * ((g.w_max > 0.0) ? g.w_max : 1.0);
            ++n_closed;
            if (uncapped > cap && g.t_slot > 0.0) {
                ++n_capped;
                c_implied_max =
                    std::max(c_implied_max, std::sqrt(kernels::kGravity * g.a_full / g.t_slot));
            }
        }
        mesh.conduit_roughness[ur] = CD.roughness[ur];
        mesh.conduit_rough_factor[ur] = CD.rough_factor[ur];
        if (opts.friction == Friction::DARCY_WEISBACH &&
            g.xs.type != static_cast<int>(XSectShape::FORCE_MAIN))
            mesh.conduit_ks[ur] = kernels::roughnessLengthOfManning(
                CD.rough_factor[ur], kernels::hydRadOfDepth(g, g.y_full));
        mesh.conduit_loss_inlet[ur] = CD.loss_inlet[ur];
        mesh.conduit_loss_outlet[ur] = CD.loss_outlet[ur];
        mesh.conduit_culvert_code[ur] = CD.culvert_code[ur];
        mesh.conduit_slope[ur] = CD.slope[ur];
        if (CD.culvert_code[ur] > 0) {
            const culvert::CulvertCoeffs cc = culvert::getCoeffs(CD.culvert_code[ur]);
            mesh.conduit_culvert_curve[ur] = {cc.K, cc.M, cc.C, cc.Y};
            mesh.conduit_culvert_mitered[ur] = static_cast<uint8_t>(
                CD.culvert_code[ur] == 5 || CD.culvert_code[ur] == 37 || CD.culvert_code[ur] == 46);
        }

        // Mesh length: the Courant-lengthened mod_length is reused as the Δx
        // floor in BOTH modes (plan §3.2). Router::init has already adjusted
        // slope and roughness for the same factor, so bed slope (drop/mod_length)
        // and rough_factor stay mutually consistent.
        const double len = CD.length[ur];
        const double mlen = CD.mod_length[ur];
        const double L = std::max({len, mlen, constants::FUDGE});

        // FV_MIN_CELLS is a FLOOR on the discretization, so it applies whether
        // or not FV_CELL_LENGTH asked for a target Δx. Applying it only inside
        // the FINE branch made it inert on its own — another parsed knob that
        // did nothing unless a second one was also set.
        int ncell = 1;              // COARSE default
        if (opts.cell_length > 0.0) // FINE
            ncell = static_cast<int>(std::ceil(L / opts.cell_length));
        ncell = std::max({ncell, opts.min_cells, 1});

        const int n1 = ctx.links.node1[uj];
        const int n2 = ctx.links.node2[uj];
        const double z1 =
            ctx.nodes.invert_elev[static_cast<std::size_t>(n1)] + ctx.links.offset1[uj];
        const double z2 =
            ctx.nodes.invert_elev[static_cast<std::size_t>(n2)] + ctx.links.offset2[uj];

        // A closed conduit's bed may fall at most 0.75 of its full depth per cell. The hydrostatic
        // reconstruction compares both sides of a face at the higher bed, so where a cell's bed
        // falls more than the pipe is deep even a full pipe's next cell stands below that bed and
        // every face becomes a free overfall. An overfall's flux follows the upstream side's wave
        // speed, not friction, and in the slot that is the acoustic celerity: a 1 ft pipe falling
        // 23.8 ft over 200 ft in four cells ran at 33 cfs (79 at FV_SLOT_CELERITY 400) where
        // friction allows 13.8, and alternated full and nearly empty cells. Measured on four such
        // pipes, FV matched DYNWAVE at 0.85 of the full depth per cell and below, and missed it at
        // 0.91. A force main is left alone: pumped, its head stands far above the next cell's bed,
        // and refining a 4-inch main rising 60 ft (small-pump-fm, 4 to 241 cells) cost 554x the
        // run time.
        if (!g.is_open && g.y_full > 0.0 && g.xs.type != static_cast<int>(XSectShape::FORCE_MAIN))
            ncell = std::max(ncell,
                             static_cast<int>(std::ceil(std::fabs(z1 - z2) / (0.75 * g.y_full))));
        mesh.conduit_cell_begin[ur] = mesh.n_cells();
        mesh.conduit_cell_count[ur] = ncell;

        const double dx = L / static_cast<double>(ncell);
        rep.min_dx = std::min(rep.min_dx, dx);
        rep.max_dx = std::max(rep.max_dx, dx);

        for (int i = 0; i < ncell; ++i) {
            const double t = (static_cast<double>(i) + 0.5) / static_cast<double>(ncell);
            mesh.cell_geom.push_back(sec);
            mesh.cell_conduit.push_back(r);
            mesh.cell_dx.push_back(dx);
            mesh.cell_zb.push_back(z1 + (z2 - z1) * t);
            mesh.cell_dzdx.push_back((z2 - z1) / L);
        }
    }
    if (!rep.errors.empty())
        return rep;
    if (rep.min_dx > 1.0e29)
        rep.min_dx = 0.0;

    if (n_capped > 0) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "%d of %d closed conduits (cap-implied celerity up to "
                      "%.0f ft/s)",
                      n_capped, n_closed, c_implied_max);
        rep.warnings.push_back(format_warning(WARN_FV_SLOT_CAP, buf));
    }

    // -----------------------------------------------------------------------
    // Interior faces inside each conduit chain
    // -----------------------------------------------------------------------
    auto add_face = [&](int cl, int cr, int node, double zb, double dx, int8_t dl, int8_t dr,
                        bool is_vj) {
        mesh.face_cl.push_back(cl);
        mesh.face_cr.push_back(cr);
        mesh.face_node.push_back(node);
        mesh.face_zb.push_back(zb);
        mesh.face_dx.push_back(dx);
        mesh.face_dir_l.push_back(dl);
        mesh.face_dir_r.push_back(dr);
        mesh.face_virtual.push_back(is_vj ? uint8_t{1} : uint8_t{0});
        mesh.face_vj_node.push_back(-1);
        mesh.face_gate.push_back(0);
        mesh.face_culvert.push_back(-1);
    };

    for (int r = 0; r < n_cond; ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int begin = mesh.conduit_cell_begin[ur];
        const int count = mesh.conduit_cell_count[ur];
        if (begin < 0 || count < 2)
            continue;
        const int j = mesh.conduit_link[ur];
        const auto uj = static_cast<std::size_t>(j);
        const int n1 = ctx.links.node1[uj];
        const int n2 = ctx.links.node2[uj];
        const double z1 =
            ctx.nodes.invert_elev[static_cast<std::size_t>(n1)] + ctx.links.offset1[uj];
        const double z2 =
            ctx.nodes.invert_elev[static_cast<std::size_t>(n2)] + ctx.links.offset2[uj];
        const double dx = mesh.cell_dx[static_cast<std::size_t>(begin)];
        for (int i = 1; i < count; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(count);
            add_face(begin + i - 1, begin + i, -1, z1 + (z2 - z1) * t, dx, 1, 1, false);
        }
    }

    // -----------------------------------------------------------------------
    // Node attachments — boundary faces, and virtual-junction splices
    // -----------------------------------------------------------------------
    std::vector<std::vector<Attachment>> attach(static_cast<std::size_t>(n_nodes));
    for (int r = 0; r < n_cond; ++r) {
        const auto ur = static_cast<std::size_t>(r);
        if (mesh.conduit_cell_begin[ur] < 0)
            continue;
        const int j = mesh.conduit_link[ur];
        const auto uj = static_cast<std::size_t>(j);
        const int n1 = ctx.links.node1[uj];
        const int n2 = ctx.links.node2[uj];
        if (n1 >= 0 && n1 < n_nodes)
            attach[static_cast<std::size_t>(n1)].push_back({r, 0});
        if (n2 >= 0 && n2 < n_nodes)
            attach[static_cast<std::size_t>(n2)].push_back({r, 1});
    }

    auto chain_end_cell = [&](const Attachment& a) {
        const auto ur = static_cast<std::size_t>(a.conduit);
        const int begin = mesh.conduit_cell_begin[ur];
        const int count = mesh.conduit_cell_count[ur];
        return (a.end == 0) ? begin : begin + count - 1;
    };
    auto invert_at = [&](const Attachment& a) {
        const int j = mesh.conduit_link[static_cast<std::size_t>(a.conduit)];
        const auto uj = static_cast<std::size_t>(j);
        const int n = (a.end == 0) ? ctx.links.node1[uj] : ctx.links.node2[uj];
        const double off = (a.end == 0) ? ctx.links.offset1[uj] : ctx.links.offset2[uj];
        return ctx.nodes.invert_elev[static_cast<std::size_t>(n)] + off;
    };

    // -----------------------------------------------------------------------
    // Flap gates, per conduit
    // -----------------------------------------------------------------------
    // DW applies two checks to a conduit's flow (DynamicWave.cpp
    // getConduitFlow): the link's own [LOSSES] gate zeroes q whenever it
    // opposes links.direction, and a gated OUTFALL at either end zeroes any q
    // that would leave that outfall. Both act on the SINGLE link flow, so each
    // seals the whole conduit, not one end of it — an outfall gate blocking
    // only its own face let the pipe drain backwards out its other end.
    //
    // Both reduce to a blocked sign along the chain, and a chain-positive flow
    // is a positive face flux at BOTH boundary faces (upstream the node is on
    // the face's left, downstream it is on the right), so one mask per conduit
    // applies unchanged to both. Bit 0 blocks positive, bit 1 blocks negative.
    std::vector<uint8_t> conduit_gate(static_cast<std::size_t>(n_cond), 0);
    for (int r = 0; r < n_cond; ++r) {
        const auto ur = static_cast<std::size_t>(r);
        if (mesh.conduit_cell_begin[ur] < 0)
            continue;
        const auto uj = static_cast<std::size_t>(mesh.conduit_link[ur]);
        uint8_t gate = 0;
        auto block = [&](int s) { gate |= (s > 0) ? uint8_t{1} : uint8_t{2}; };

        if (ctx.links.has_flap_gate[uj])
            block(-ctx.links.direction[uj]);

        // A gated outfall upstream blocks chain-POSITIVE flow (out of node1
        // into the pipe); downstream it blocks chain-negative.
        const int ends[2] = {ctx.links.node1[uj], ctx.links.node2[uj]};
        for (int e = 0; e < 2; ++e) {
            const int nd = ends[e];
            if (nd < 0 || ctx.nodes.type[static_cast<std::size_t>(nd)] != NodeType::OUTFALL)
                continue;
            const int ofr = ctx.node_subtypes.outfall_row(nd);
            if (ofr >= 0 && ctx.node_subtypes.outfalls.has_flap_gate[static_cast<std::size_t>(ofr)])
                block((e == 0) ? 1 : -1);
        }
        conduit_gate[ur] = gate;
    }

    // Per-node face lists, gathered before flattening to CSR so the ordering is
    // deterministic (node-major, then attachment order) on every backend.
    std::vector<std::vector<int>> nf_idx(static_cast<std::size_t>(n_nodes));
    std::vector<std::vector<double>> nf_sign(static_cast<std::size_t>(n_nodes));
    std::vector<std::vector<double>> nf_zb(static_cast<std::size_t>(n_nodes));

    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        auto& at = attach[ui];

        if (mesh.node_kind[ui] == kNodeVirtual) {
            if (at.size() != 2) {
                rep.errors.push_back("FV routing: virtual junction '" + ctx.node_names.name_of(i) +
                                     "' must join exactly two conduits (found " +
                                     std::to_string(at.size()) + ").");
                continue;
            }
            // Splice the two chains into ONE interior face. Nothing else to do:
            // conservation across a virtual junction is then a property of the
            // scheme, not a special treatment (plan §3.4).
            const Attachment& a0 = at[0];
            const Attachment& a1 = at[1];
            const int cl = chain_end_cell(a0);
            const int cr = chain_end_cell(a1);
            const int8_t dl = (a0.end == 1) ? int8_t{1} : int8_t{-1};
            const int8_t dr = (a1.end == 0) ? int8_t{1} : int8_t{-1};
            const double dxl = mesh.cell_dx[static_cast<std::size_t>(cl)];
            const double dxr = mesh.cell_dx[static_cast<std::size_t>(cr)];
            add_face(cl, cr, -1, mesh.node_invert[ui], 0.5 * (dxl + dxr), dl, dr, true);
            mesh.face_vj_node.back() = i;
            mesh.node_vj_face[ui] = mesh.n_faces() - 1;
            ++rep.n_virtual;
            continue;
        }

        for (const Attachment& a : at) {
            const int cell = chain_end_cell(a);
            const double dx = mesh.cell_dx[static_cast<std::size_t>(cell)];
            const double zb = invert_at(a);
            const int fidx = mesh.n_faces();
            if (a.end == 0) {
                // Conduit's upstream end: the node sits on the face's LEFT, so
                // a positive L→R flux LEAVES the node.
                add_face(-1, cell, i, zb, 0.5 * dx, 1, 1, false);
                nf_sign[ui].push_back(-1.0);
            } else {
                add_face(cell, -1, i, zb, 0.5 * dx, 1, 1, false);
                nf_sign[ui].push_back(1.0);
            }
            nf_idx[ui].push_back(fidx);
            nf_zb[ui].push_back(zb);
            mesh.face_gate[static_cast<std::size_t>(fidx)] =
                conduit_gate[static_cast<std::size_t>(a.conduit)];

            // HEC-5 inlet control acts at the culvert's UPSTREAM face only.
            if (a.end == 0 && mesh.conduit_culvert_code[static_cast<std::size_t>(a.conduit)] > 0)
                mesh.face_culvert[static_cast<std::size_t>(fidx)] = a.conduit;
        }
    }
    if (!rep.errors.empty())
        return rep;

    // Flatten to CSR.
    mesh.node_face_ptr.assign(static_cast<std::size_t>(n_nodes) + 1, 0);
    for (int i = 0; i < n_nodes; ++i)
        mesh.node_face_ptr[static_cast<std::size_t>(i) + 1] =
            mesh.node_face_ptr[static_cast<std::size_t>(i)] +
            static_cast<int>(nf_idx[static_cast<std::size_t>(i)].size());
    const int total = mesh.node_face_ptr[static_cast<std::size_t>(n_nodes)];
    mesh.node_face_idx.reserve(static_cast<std::size_t>(total));
    mesh.node_face_sign.reserve(static_cast<std::size_t>(total));
    mesh.node_face_zb.reserve(static_cast<std::size_t>(total));
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        for (std::size_t k = 0; k < nf_idx[ui].size(); ++k) {
            mesh.node_face_idx.push_back(nf_idx[ui][k]);
            mesh.node_face_sign.push_back(nf_sign[ui][k]);
            mesh.node_face_zb.push_back(nf_zb[ui][k]);
        }
    }

    // -----------------------------------------------------------------------
    // Face sections. Every face reconstructs BOTH sides in ONE section, so the
    // Riemann problem it poses is well posed. That is already true everywhere
    // the two sides share a conduit section — which is every face in a
    // prismatic network, so this pass is a no-op there and the scheme is
    // bit-identical.
    //
    // It is NOT true where two conduits of different section meet at a clean
    // degree-2 node: each conduit's end face reconstructs its neighbour's
    // state in its OWN section (ExplicitFvSolver::faceSide takes the geometry
    // from the surviving cell), so the same physical interface is solved twice
    // in two different geometries and the wall the width step presents exerts
    // no force. Give both faces of such a pair one section-averaged geometry
    // and the per-side hydrostatic correction becomes the wall-pressure term.
    //
    // Whether the node is clean is decided at run time, so every degree-2 pair
    // gets the section here; the solver uses it only while the node actually
    // splices the pair (NetworkMeshData::faceSection).
    // -----------------------------------------------------------------------
    mesh.face_geom.clear();
    mesh.deriveFaceGeom();
    {
        // Averaged sections are memoized on the ordered conduit pair, so a
        // 400-conduit variable-width chain adds ~400 entries, not one per face.
        std::map<std::pair<int, int>, int> pair_geom;
        for (int i = 0; i < n_nodes; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const int nb = mesh.node_face_ptr[ui];
            const int ne = mesh.node_face_ptr[ui + 1];
            if (ne - nb != 2)
                continue; // only degree-2 can splice
            const int f0 = mesh.node_face_idx[static_cast<std::size_t>(nb)];
            const int f1 = mesh.node_face_idx[static_cast<std::size_t>(nb + 1)];
            const int g0 = mesh.face_geom[static_cast<std::size_t>(f0)];
            const int g1 = mesh.face_geom[static_cast<std::size_t>(f1)];
            if (g0 < 0 || g1 < 0 || g0 == g1)
                continue; // same section: no-op
            const auto& a = mesh.geom[static_cast<std::size_t>(g0)];
            const auto& b = mesh.geom[static_cast<std::size_t>(g1)];
            // Only average like with like. Different shape types, transect
            // tables (IRREGULAR/CUSTOM/STREET), compiled Chebyshev boundaries
            // (POLYGON, or any shape under XSECT_GEOMETRY EXACT — two
            // per-link boundaries can't be averaged into a third valid one,
            // and the copy below only copies a.xs.cheb verbatim, which would
            // silently make the "averaged" y_full/a_full/... below dead code
            // since every accessor checks xs.cheb first) and differing barrel
            // counts have no meaningful average; those faces keep their own
            // section, which is still well balanced (the C-property holds for
            // ANY consistent choice) and merely first order in the step.
            if (a.xs.type != b.xs.type || a.barrels != b.barrels || a.xs.transect >= 0 ||
                b.xs.transect >= 0 || a.xs.area_tbl != nullptr || b.xs.area_tbl != nullptr ||
                a.xs.cheb != nullptr || b.xs.cheb != nullptr)
                continue;
            const auto key = std::make_pair(std::min(g0, g1), std::max(g0, g1));
            int gf;
            if (const auto hit = pair_geom.find(key); hit != pair_geom.end()) {
                gf = hit->second;
            } else {
                XSectParams xs = a.xs; // shape, tables, culvert
                const XSectParams& xb = b.xs;
                const auto mid = [](double p, double q) { return 0.5 * (p + q); };
                xs.y_full = mid(a.xs.y_full, xb.y_full);
                xs.w_max = mid(a.xs.w_max, xb.w_max);
                xs.yw_max = mid(a.xs.yw_max, xb.yw_max);
                xs.a_full = mid(a.xs.a_full, xb.a_full);
                xs.r_full = mid(a.xs.r_full, xb.r_full);
                xs.s_full = mid(a.xs.s_full, xb.s_full);
                xs.s_max = mid(a.xs.s_max, xb.s_max);
                xs.y_bot = mid(a.xs.y_bot, xb.y_bot);
                xs.a_bot = mid(a.xs.a_bot, xb.a_bot);
                xs.s_bot = mid(a.xs.s_bot, xb.s_bot);
                xs.r_bot = mid(a.xs.r_bot, xb.r_bot);
                FvGeometry g{};
                buildGeometry(xs, xsect::isOpen(xs), opts.slot_celerity, g, a.barrels);
                // A face section is geometry only: friction and losses are
                // read through the CELL's conduit (mesh.conduit_*), never
                // through the face (faceSide uses only A, W and I₁ from it).
                gf = static_cast<int>(mesh.geom.size());
                mesh.geom.push_back(g);
                pair_geom.emplace(key, gf);
            }
            mesh.face_geom[static_cast<std::size_t>(f0)] = gf;
            mesh.face_geom[static_cast<std::size_t>(f1)] = gf;
        }
    }

    // -----------------------------------------------------------------------
    // Cell → face back-references. Every cell is bounded by exactly two faces
    // (interior, spliced, or node-coupling), so this is a fixed-width map and
    // the cell update needs no scatter.
    // -----------------------------------------------------------------------
    const int nc = mesh.n_cells();
    mesh.cell_face0.assign(static_cast<std::size_t>(nc), -1);
    mesh.cell_face1.assign(static_cast<std::size_t>(nc), -1);
    mesh.cell_side0.assign(static_cast<std::size_t>(nc), 0);
    mesh.cell_side1.assign(static_cast<std::size_t>(nc), 0);
    auto attach_cell_face = [&](int cell, int face, int8_t side) {
        const auto uc = static_cast<std::size_t>(cell);
        if (mesh.cell_face0[uc] < 0) {
            mesh.cell_face0[uc] = face;
            mesh.cell_side0[uc] = side;
        } else {
            mesh.cell_face1[uc] = face;
            mesh.cell_side1[uc] = side;
        }
    };
    for (int f = 0; f < mesh.n_faces(); ++f) {
        const auto uf = static_cast<std::size_t>(f);
        if (mesh.face_cl[uf] >= 0)
            attach_cell_face(mesh.face_cl[uf], f, 0);
        if (mesh.face_cr[uf] >= 0)
            attach_cell_face(mesh.face_cr[uf], f, 1);
    }
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (mesh.cell_face0[uc] < 0 || mesh.cell_face1[uc] < 0) {
            rep.errors.push_back("FV routing: internal error — cell " + std::to_string(c) +
                                 " is not bounded by two faces (dangling conduit end).");
            break;
        }
    }
    if (!rep.errors.empty())
        return rep;

    // -----------------------------------------------------------------------
    // Cell chains. Every cell has exactly two faces, so the interior-face graph
    // is a disjoint union of simple paths: walk from each cell that has a
    // boundary face. A chain crosses virtual junctions transparently, which is
    // what makes a spliced pair indistinguishable from an interior cut.
    // -----------------------------------------------------------------------
    mesh.cell_chain.assign(static_cast<std::size_t>(nc), -1);
    mesh.cell_chain_pos.assign(static_cast<std::size_t>(nc), -1);
    mesh.chain_ptr.push_back(0);

    // Neighbour across a face, plus the direction the neighbour's axis takes
    // relative to this cell's axis.
    auto step = [&](int cell, int face, int8_t side, int& next, int8_t& flip) {
        const auto uf = static_cast<std::size_t>(face);
        if (side == 0) { // this cell is L
            next = mesh.face_cr[uf];
            flip = static_cast<int8_t>(mesh.face_dir_l[uf] * mesh.face_dir_r[uf]);
        } else {
            next = mesh.face_cl[uf];
            flip = static_cast<int8_t>(mesh.face_dir_l[uf] * mesh.face_dir_r[uf]);
        }
        (void)cell;
    };

    for (int c0 = 0; c0 < nc; ++c0) {
        const auto u0 = static_cast<std::size_t>(c0);
        if (mesh.cell_chain[u0] >= 0)
            continue;
        // Only start a walk at a chain END — a cell with at least one face that
        // has no neighbour cell.
        const int fa = mesh.cell_face0[u0], fb = mesh.cell_face1[u0];
        const bool end_a = (mesh.face_cl[static_cast<std::size_t>(fa)] < 0 ||
                            mesh.face_cr[static_cast<std::size_t>(fa)] < 0);
        const bool end_b = (mesh.face_cl[static_cast<std::size_t>(fb)] < 0 ||
                            mesh.face_cr[static_cast<std::size_t>(fb)] < 0);
        if (!end_a && !end_b)
            continue;

        const int chain = mesh.n_chains();
        int cur = c0;
        int8_t dir = 1;
        // Leave through the face that is NOT the terminating one.
        int in_face = end_a ? fa : fb;
        int pos = 0;
        while (cur >= 0) {
            const auto uc = static_cast<std::size_t>(cur);
            mesh.cell_chain[uc] = chain;
            mesh.cell_chain_pos[uc] = pos++;
            mesh.chain_cells.push_back(cur);
            mesh.chain_dir.push_back(dir);

            const int out_face =
                (mesh.cell_face0[uc] == in_face) ? mesh.cell_face1[uc] : mesh.cell_face0[uc];
            const int8_t out_side =
                (mesh.cell_face0[uc] == in_face) ? mesh.cell_side1[uc] : mesh.cell_side0[uc];
            int next = -1;
            int8_t flip = 1;
            step(cur, out_face, out_side, next, flip);
            if (next < 0 || mesh.cell_chain[static_cast<std::size_t>(next)] >= 0)
                break;
            dir = static_cast<int8_t>(dir * flip);
            in_face = out_face;
            cur = next;
        }
        mesh.chain_ptr.push_back(static_cast<int>(mesh.chain_cells.size()));
    }
    for (int c = 0; c < nc; ++c) {
        if (mesh.cell_chain[static_cast<std::size_t>(c)] < 0) {
            rep.errors.push_back("FV routing: internal error — cell " + std::to_string(c) +
                                 " is not reachable from any chain end (closed conduit loop). "
                                 "A cycle of conduits joined only by virtual junctions has no "
                                 "boundary and cannot be meshed.");
            break;
        }
    }
    if (!rep.errors.empty())
        return rep;

    // -----------------------------------------------------------------------
    // Non-conduit links — applied as node source/sink pairs (plan §3.4).
    //
    // The membership test matches StructureSolver::nc_indices_
    // (HydStructures.cpp:221-233) exactly, DUMMY conduits included: the two
    // lists have to agree or a link is computed by one side and applied by
    // neither. Dummies are flagged so the solver knows to derive their
    // discharge itself instead of reading it from the forcing array.
    // -----------------------------------------------------------------------
    mesh.node_dummy_drain.assign(static_cast<std::size_t>(n_nodes), 0);
    for (int j = 0; j < n_links; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const bool is_dummy = (ctx.links.type[uj] == LinkType::CONDUIT &&
                               ctx.links.xsect_shape[uj] == XsectShape::DUMMY);
        if (ctx.links.type[uj] == LinkType::CONDUIT && !is_dummy)
            continue;
        const int a = ctx.links.node1[uj];
        const int b = ctx.links.node2[uj];
        if (a < 0 || b < 0)
            continue;
        mesh.struct_link.push_back(j);
        mesh.struct_n1.push_back(a);
        mesh.struct_n2.push_back(b);
        mesh.struct_is_dummy.push_back(is_dummy ? 1 : 0);
        if (is_dummy)
            mesh.node_dummy_drain[static_cast<std::size_t>(a)] = 1;
    }
    // Leave both vectors EMPTY when the model has no dummy links at all, so
    // `node_dummy_drain.empty()` is a cheap "nothing to do" test the solver's
    // hot paths can branch on, and a model without dummies allocates nothing.
    if (std::find(mesh.struct_is_dummy.begin(), mesh.struct_is_dummy.end(), uint8_t{1}) ==
        mesh.struct_is_dummy.end()) {
        mesh.struct_is_dummy.clear();
        mesh.node_dummy_drain.clear();
    }

    rep.n_cells = nc;
    rep.n_faces = mesh.n_faces();
    rep.n_conduits = n_cond;
    return rep;
}

} // namespace openswmm::fv
