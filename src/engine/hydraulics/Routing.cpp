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
 * @file      Routing.cpp
 * @brief     Top-level routing dispatcher.
 *
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Routing.hpp"
#include <type_traits>
#include "fv/ExplicitFvSolver.hpp"
#include "fv/CheckedNetworkAdvance.hpp"
#include "fv/NetworkMeshBuilder.hpp"
#include "fv/NetworkSolverFactory.hpp"
#include "../core/Constants.hpp"
#include "../core/ErrorCodes.hpp"
#include "../core/FileIO.hpp"
#include "../core/PerfTimers.hpp"
#include "../core/ProcessPerf.hpp"
#include "../core/ThreadInfo.hpp"
#include "../core/UnitConversion.hpp"
#include "Outfall.hpp"
#include "AquiferLinkExchange.hpp" // G-X4
#include "Divider.hpp"
#include "ForceMain.hpp"
#include "HydClosureKernels.hpp"
#include "Node.hpp"
#include "Link.hpp"
#include "TopoSort.hpp"
#include "../core/SimulationContext.hpp"
#include "../input/PostParseResolver.hpp"
#include "../hydrology/LidNode.hpp"

#include <cmath>
#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>

namespace openswmm {

// ============================================================================
// File-local helper: build XSectParams from link SoA data.
// Same implementation as KinematicWave.cpp::buildXSP_KW and
// HydStructures.cpp::buildXSP — each translation unit keeps its own copy
// because the function is tiny and tightly coupled to the SoA layout.
// ============================================================================

/**
 * @brief Build a native scalar section view for one resolved model link.
 *
 * Copies full and bottom geometry, translating storage shape codes where needed.
 * IRREGULAR/CUSTOM/STREET valid curve indices attach process-run-stable transect arrays; missing
 * indices retain NULL pointers. Returned table views must not outlive/reallocate context tables. No
 * full geometry validation or ownership transfer.
 *
 * @param[in] ctx Borrowed aligned resolved link geometry and stable transect_tables.
 * @param[in] uk Valid global link index; no local bounds check.
 * @return Owned scalar XSectParams copy with borrowed optional area/radius/width/LUT pointers.
 */
static XSectParams buildXSP(const SimulationContext& ctx, std::size_t uk) {
    const LinkData& links = ctx.links;
    XSectParams xs{};
    // link::translateShape is the canonical LinkData-enum -> batch-enum
    // translation (Link.cpp) — POLYGON=26 was appended to both enums at the
    // same numeric value, breaking the flat +1 offset.
    auto ls = links.xsect_shape[uk];
    xs.type = link::translateShape(ls);
    xs.y_full = links.xsect_y_full[uk];
    xs.a_full = links.xsect_a_full[uk];
    xs.w_max = links.xsect_w_max[uk];
    xs.r_full = links.xsect_r_full[uk];
    xs.s_full = links.xsect_s_full[uk];
    xs.s_max = links.xsect_s_max[uk];
    xs.y_bot = links.xsect_y_bot[uk];
    xs.a_bot = links.xsect_a_bot[uk];
    xs.s_bot = links.xsect_s_bot[uk];
    xs.r_bot = links.xsect_r_bot[uk];
    // Tabulated shapes (IRREGULAR / CUSTOM / STREET) carry their A/R/W vs depth
    // in per-link transect tables; without them every scalar getter returns 0.
    // Under KW that made getAofS's Newton walk its whole bracket and report the
    // conduit's FULL inlet area for a trickle of inflow (1710-2014-20year-r3's
    // transect channels), so the upstream node depth came out full instead of
    // ~2 mm. Same block as DynamicWave.cpp::buildXSP.
    if (ls == XsectShape::IRREGULAR || ls == XsectShape::CUSTOM || ls == XsectShape::STREET_XSECT) {
        const int ci = links.xsect_curve[uk];
        if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.transect_tables.size()) {
            const auto& td = ctx.transect_tables[static_cast<std::size_t>(ci)];
            xs.transect = ci;
            xs.area_tbl = td.area_tbl;
            xs.hrad_tbl = td.hrad_tbl;
            xs.width_tbl = td.width_tbl;
            xs.area_lut = &td.area_lut;
            xs.transect_tbl_size = transect::N_TRANSECT_TBL;
        }
    }

    {
        const int ci = links.xsect_cheb_idx[uk];
        if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.cheb_sections.size())
            xs.cheb = &ctx.cheb_sections[static_cast<std::size_t>(ci)];
    }
    return xs;
}

// Per-node diversion-link index for toposort::sortLinks (legacy adjustAdjList):
// the link a 2-outlet DIVIDER diverts into, -1 for every other node.
/**
 * @brief Build a per-node diversion-link index list for topology sorting.
 *
 * Does not validate whether the copied link exists or leaves the divider. Allocation may throw.
 *
 * @param[in] ctx Borrowed coherent node types and divider subtype mappings.
 * @return Owned n_nodes-vector initialized-1, with each mapped divider's stored diversion link
 *     copied.
 */
static std::vector<int> buildDivertLinks(const SimulationContext& ctx) {
    std::vector<int> divert(static_cast<std::size_t>(ctx.n_nodes()), -1);
    const auto& divs = ctx.node_subtypes.dividers;
    for (int i = 0; i < ctx.n_nodes(); ++i) {
        if (ctx.nodes.type[static_cast<std::size_t>(i)] != NodeType::DIVIDER)
            continue;
        const int r = ctx.node_subtypes.divider_row(i);
        if (r < 0)
            continue;
        divert[static_cast<std::size_t>(i)] = divs.link[static_cast<std::size_t>(r)];
    }
    return divert;
}

// ============================================================================
// applyConduitLengthening — legacy conduit_validate's Courant lengthening and
// the conveyance (beta / roughFactor / qFull / qMax) re-derivation that goes
// with it.
//
// Legacy does BOTH inside conduit_validate, i.e. during project validation —
// before link_initState computes each q0 conduit's normal depth and before
// flowrout_init seeds the node depths from it. Living only in Router::init
// (which runs after those initial-state loops) left every lengthened conduit's
// q0 normal depth computed from the UNLENGTHENED beta. The lengthening cancels
// algebraically — beta = PHI*sqrt(S/f)/(n/sqrt(f)) = PHI*sqrt(S)/n — but not
// in IEEE-754: the two extra roundings move beta one ULP, which moved the
// seeded node depths and split 405-h-h-elements at the very first routing step.
// SWMMEngine calls this before the initial-state loops; Router::init calls it
// again. It is idempotent: every input (length, slope, the effective n) is a
// stored, unmodified quantity.
// ============================================================================

void applyConduitLengthening(SimulationContext& ctx, RouteModel model) {
    const int n_links = ctx.n_links();

    // Refresh the routing length (legacy conduit_getLength) before anything
    // reads it. It differs from the authored [CONDUITS] length only for an
    // IRREGULAR section, whose authored number is the MAIN CHANNEL's while
    // the routing length is the flood plain's — see conduit_true_length.
    // Filled here rather than at parse so an .inp load, a GeoPackage load
    // and a C-API edit all reach a run with it current.
    {
        auto& CD = ctx.link_subtypes.conduits;
        for (int j = 0; j < n_links; ++j) {
            if (ctx.links.type[static_cast<std::size_t>(j)] != LinkType::CONDUIT)
                continue;
            const int cr = ctx.link_subtypes.conduit_row(j);
            if (cr < 0)
                continue;
            CD.true_length[static_cast<std::size_t>(cr)] =
                openswmm::input::conduit_true_length(ctx, j);
        }
    }

    // The Courant lengthening factor per conduit row (legacy's local
    // `lengthFactor`), carried from the lengthening pass to the conveyance
    // re-derivation below. It cannot be recovered as modLength / length:
    // legacy forms modLength from the ROUTING length (link.c:1118
    // `modLength = lengthFactor * conduit_getLength(j)`) and leaves it at
    // the AUTHORED length when the factor is 1, so on an IRREGULAR conduit
    // the two lengths are not the same number.
    std::vector<double> courant_factor(static_cast<std::size_t>(ctx.link_subtypes.conduits.count()),
                                       1.0);

    // Compute modified conduit lengths for CFL stability
    // (matching legacy link.c conduit_getLengthFactor / conduit_validate:
    //  lengthening is only applied when LENGTHENING_STEP > 0 in OPTIONS
    //  AND the routing is dynamic wave — `RouteModel == DW &&
    //  LengtheningStep > 0.0` (link.c:1109); under kinematic wave or steady
    //  flow modLength stays the conduit's length, and link_getLength reads
    //  that for the continuity solve and the volume. FV shares the dynamic
    //  wave's mesh floor.) small-linear-si-unit-model (LPS, KW,
    //  LENGTHENING_STEP 5) routed its 7.9 m outfall pipe as 19.8 m.
    {
        using constants::PHI;
        using constants::GRAVITY;
        double route_step = ctx.options.linkValidateRoutingStep(); // legacy: the authored RouteStep
        double lengthening_step = ctx.options.lengthening_step;
        const bool dw_like = (model == RouteModel::DYNWAVE || model == RouteModel::FV);

        auto& CD = ctx.link_subtypes.conduits; // Phase 6 Stage B: mod_length authority
        if (lengthening_step <= 0.0 || !dw_like) {
            // Legacy: skip Courant lengthening when LENGTHENING_STEP not set
            for (int r = 0; r < CD.count(); ++r) {
                const auto ur = static_cast<std::size_t>(r);
                CD.mod_length[ur] = CD.length[ur];
            }
        } else {
            double tStep = std::min(route_step, lengthening_step);

            for (int j = 0; j < n_links; ++j) {
                auto uj = static_cast<std::size_t>(j);
                if (ctx.links.type[uj] != LinkType::CONDUIT)
                    continue;
                const int cr = ctx.link_subtypes.conduit_row(j); // ≥0 (conduit)
                const auto ucr = static_cast<std::size_t>(cr);

                // legacy conduit_getLengthFactor divides the Courant length
                // by conduit_getLength(j), and conduit_validate then forms
                // modLength from the same routing length.
                double L = CD.true_length[ucr];
                if (L <= 0.0) {
                    CD.mod_length[ucr] = CD.length[ucr];
                    continue;
                }

                double yFull = ctx.links.xsect_y_full[uj];
                double aFull = ctx.links.xsect_a_full[uj];
                double sFull = ctx.links.xsect_s_full[uj];
                // PARITY link.c:1085-1105: the roughness that feeds
                // conduit_getLengthFactor is the EFFECTIVE n — a transect
                // conduit's channel n (times its meander factor), a force
                // main's equivalent n — not the [CONDUITS] value.
                double n_rough = openswmm::input::conduit_manning_n(ctx, j);
                double slope_abs = std::fabs(CD.slope[ucr]);

                // For open channels, use hydraulic depth (aFull / top-width)
                // rather than geometric full depth for the wave-speed term.
                // Matches legacy link.c:1241-1243:
                //   if (xsect_isOpen(type)) yFull = aFull / getWofY(yFull)
                // xsect_isOpen is Amax == 1 (POWERFUNC, IRREGULAR and STREET
                // included), and W(yFull) is wMax for every open shape — a
                // transect's wMax IS its top-of-table width (transect.c:299).
                // A POLYGON channel is open by its compiled boundary.
                if (link::isOpenSection(ctx.links, uj, ctx.cheb_sections)) {
                    double wFull = ctx.links.xsect_w_max[uj];
                    if (wFull > 0.0)
                        yFull = aFull / wFull;
                }

                if (aFull > 0.0 && n_rough > 0.0 && slope_abs > 0.0) {
                    double vFull = PHI / n_rough * sFull * std::sqrt(slope_abs) / aFull;
                    double ratio = (std::sqrt(GRAVITY * yFull) + vFull) * tStep / L;
                    double factor = (ratio > 1.0) ? ratio : 1.0;
                    courant_factor[ucr] = factor;
                    // legacy conduit_validate only assigns modLength when the
                    // factor differs from 1 — an unlengthened conduit keeps the
                    // AUTHORED length link_setParams gave it (link.c:348).
                    CD.mod_length[ucr] = (factor != 1.0) ? factor * L : CD.length[ucr];
                } else {
                    CD.mod_length[ucr] = CD.length[ucr];
                }
            }
        }
    }

    // Recompute conveyance properties accounting for lengthening
    // (legacy conduit_validate adjusts slope and roughness before computing
    //  beta, roughFactor, qFull when conduit is lengthened)
    {
        using constants::PHI;
        using constants::GRAVITY;
        auto& CD = ctx.link_subtypes.conduits; // Phase 6 Stage B: lengthened conveyance
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.type[uj] != LinkType::CONDUIT)
                continue;
            const int cr = ctx.link_subtypes.conduit_row(j);
            const auto ucr = static_cast<std::size_t>(cr);

            // legacy conduit_validate keys this on its `lengthFactor` local,
            // not on a length ratio (see courant_factor above).
            double factor = courant_factor[ucr];
            if (factor == 1.0)
                continue; // not lengthened

            double slope_abs = std::fabs(CD.slope[ucr]) / factor;
            // PARITY link.c:1113-1116: the lengthening divides the EFFECTIVE
            // n (see conduit_manning_n) by sqrt(factor). Dividing the stored
            // [CONDUITS] value here silently dropped a transect conduit's
            // channel n for every lengthened conduit (50-transects: the two
            // short reaches routed with n = 1.0 instead of 0.1).
            double roughness = openswmm::input::conduit_manning_n(ctx, j) / std::sqrt(factor);

            // Update conveyance with adjusted slope and roughness
            double beta = PHI * std::sqrt(slope_abs) / roughness;
            CD.beta[ucr] = beta;
            // PARITY link.c:1133: GRAVITY * SQR(roughness/PHI) — square first.
            CD.rough_factor[ucr] = GRAVITY * ((roughness / PHI) * (roughness / PHI));
            CD.q_full[ucr] = ctx.links.xsect_s_full[uj] * beta;
            CD.q_max[ucr] = ctx.links.xsect_s_max[uj] * beta;

            // PARITY link.c:1127-1131: a lengthened FORCE MAIN's pressurized
            // friction factor (xsect.sBot = forcemain_getRoughFactor(j,
            // lengthFactor)) compensates the artificial lengthening —
            // H-W: G / (1.318·C·lf^0.54)^1.852, D-W: 1/(8·lf). The resolver
            // formed it before the lengthening (factor 1); the 7 ft force
            // mains of 375-h-h-elements (LENGTHENING_STEP 10) carried 14x
            // legacy's friction on their first full-pipe step.
            if (ctx.links.xsect_shape[uj] == XsectShape::FORCE_MAIN &&
                (model == RouteModel::DYNWAVE || model == RouteModel::FV)) {
                auto fm = static_cast<forcemain::FrictionModel>(ctx.options.force_main_eqn);
                ctx.links.xsect_s_bot[uj] =
                    forcemain::getRoughFactor(fm, ctx.links.xsect_r_bot[uj], factor);
            }
        }
    }
}

// ============================================================================
// Init
// ============================================================================

namespace {

/// Assemble the per-link XSectParams the batch layer is grouped from.
///
/// Factored out of Router::init so Router::refreshConduitGeometry can rebuild
/// the groups after a run-time cross-section change without a second, drifting
/// copy of this field list. @p out must already be sized to ctx.n_links().
void fillXSectParamsArray(SimulationContext& ctx, std::vector<XSectParams>& out) {
    const int n_links = static_cast<int>(out.size());
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT)
            continue;

        auto& xs = out[uj];
        xs.type = link::translateShape(ctx.links.xsect_shape[uj]);
        // Cache translated shape code to avoid per-timestep switch dispatch
        ctx.links.xsect_batch_shape[uj] = xs.type;
        xs.y_full = ctx.links.xsect_y_full[uj];
        xs.a_full = ctx.links.xsect_a_full[uj];
        xs.w_max = ctx.links.xsect_w_max[uj];
        xs.r_full = ctx.links.xsect_r_full[uj];
        xs.s_full = ctx.links.xsect_s_full[uj];

        // Shape-specific parameters for batch kernels
        xs.y_bot = ctx.links.xsect_y_bot[uj]; // bottom width (TRAP), bottom depth (FILLED_CIRC)
        xs.a_bot = ctx.links.xsect_a_bot[uj]; // bottom area
        xs.s_bot = ctx.links.xsect_s_bot[uj]; // side slope (TRAP), C-factor (FORCE_MAIN)
        xs.r_bot = ctx.links.xsect_r_bot[uj]; // side slope2, wetted perimeter

        // Compute full-depth properties if not already set
        if (xs.a_full == 0.0 && xs.y_full > 0.0) {
            double p[4] = {xs.y_full, xs.w_max, 0, 0};
            xsect::setParams(xs, xs.type, p, 1.0);
            // Write back computed values to link SoA
            ctx.links.xsect_a_full[uj] = xs.a_full;
            ctx.links.xsect_r_full[uj] = xs.r_full;
            ctx.links.xsect_s_full[uj] = xs.s_full;
            ctx.links.xsect_w_max[uj] = xs.w_max;
        }
    }
}

} // namespace

void Router::init(SimulationContext& ctx, RouteModel model) {
    checkpoint_context_ = nullptr;
    checkpoint_owned_session_ = false;
    checkpoint_model_.clear();
    checkpoint_time_ = checkpoint_step_end_ = 0.0;
    checkpoint_ready_ = checkpoint_prepared_ = checkpoint_step_finished_ = false;
    model_ = model;

    int n_links = ctx.n_links();
    int n_nodes = ctx.n_nodes();

    // Build XSectParams array from ctx.links SoA fields. LinkData::XsectShape
    // and XSectBatch::XSectShape have different orderings (LinkData follows
    // legacy enums.h with CIRCULAR=0; XSectBatch prepends DUMMY=0 and
    // reorders some shapes) — link::translateShape (Link.cpp) is the single
    // canonical mapping between them.
    std::vector<XSectParams> xsect_params(static_cast<std::size_t>(n_links));
    fillXSectParamsArray(ctx, xsect_params);

    applyConduitLengthening(ctx, model);

    // Build shape-grouped batch index
    groups_.build(xsect_params.data(), n_links);

    // Attach transect tables for IRREGULAR cross-sections
    groups_.attachTransectTables(ctx);

    // Attach compiled Chebyshev boundaries for POLYGON cross-sections (and,
    // under XSECT_GEOMETRY EXACT, any other shape too).
    groups_.attachChebSections(ctx);

    // Cache outfall → connecting-conduit mapping so setAllOutfallDepths
    // skips an O(n_links) inner scan on every Picard iteration.
    openswmm::outfall::buildOutfallLinkMap(ctx);

    // Init solvers
    cycle_detected_ = false;
    switch (model_) {
    case RouteModel::KINWAVE: {
        kw_solver_.init(n_links, groups_);
        kw_solver_.seedInitialState(ctx);
        // Build topological link order for upstream → downstream processing
        std::vector<int> sorted;
        const std::vector<int> divert = buildDivertLinks(ctx);
        int n_sorted = toposort::sortLinks(ctx.links.node1.data(), ctx.links.node2.data(), n_links,
                                           n_nodes, sorted, divert.data());
        // Gap #44: detect routing loop (cycle) — matching legacy ERR_LOOP check
        if (n_sorted < n_links)
            cycle_detected_ = true;
        kw_solver_.setLinkOrder(sorted);
        break;
    }
    case RouteModel::DYNWAVE: {
        // Configure the solver from options BEFORE init(): init() allocates
        // surcharge-method-specific state — e.g. the Dynamic Preissmann Slot
        // (DPS) arrays are resized only when surcharge_method ==
        // DYNAMIC_SLOT. Setting the method after init() left those arrays
        // empty and segfaulted in applyDPSGeometry. EXTRAN (the default) is
        // unaffected since it needs no extra allocation.
        //
        // HEAD_TOLERANCE is entered in project length units (ft for US,
        // m for SI).  Legacy dynwave_init converts the user value to
        // internal feet via `HeadTol /= UCF(LENGTH)` (dynwave.c:183); the
        // compiled default (DEFAULT_HEAD_TOL, already in feet) is left as-is.
        // Skipping this made an SI model's 0.0015 m tolerance act as
        // 0.0015 ft (~3.3× too tight) → chronic non-convergence.
        //
        // A deck may also carry an explicit ZERO for either option.
        // Legacy treats zero as "use the compiled default"
        // (dynwave.c:182-184):
        //     if (HeadTol == 0.0)  HeadTol  = DEFAULT_HEADTOL;
        //     if (MaxTrials == 0)  MaxTrials = DEFAULT_MAXTRIALS;
        // and SWMM itself writes those zeros — project.c:897-898 sets
        // MaxTrials/HeadTol to 0 precisely to "force use of default", so
        // decks saved by the GUI ship them. Without the substitution
        // `while (t_steps < max_trials)` runs ZERO Picard iterations: every
        // link flow and node depth stays at its initial value for the whole
        // simulation, silently, with no error and a clean mass balance.
        // 362 of the 1,396 corpus decks (26%) carry MAX_TRIALS 0.
        const double ucf_len =
            ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
        // dynwave_validate: only a ZERO tolerance takes the default; any
        // written value is in the deck's length unit and is converted.
        // The former `== 0.005 -> default` shortcut left an SI deck's
        // HEAD_TOLERANCE 0.005 (metres, 0.0164 ft) at 0.005 ft, so its
        // Picard loop converged and bypassed differently from step 1
        // (si-very-simple-cfs-flow-import-icm-swmm).
        dw_solver_.head_tol = (ctx.options.head_tol == 0.0) ? constants::DEFAULT_HEAD_TOL
                                                            : ctx.options.head_tol / ucf_len;
        dw_solver_.max_trials =
            (ctx.options.max_trials > 0) ? ctx.options.max_trials : constants::DEFAULT_MAX_TRIALS;
        dw_solver_.surcharge_method =
            static_cast<dynwave::SurchargeMethod>(ctx.options.surcharge_method);
        dw_solver_.node_continuity = ctx.options.node_continuity;
        dw_solver_.anderson_accel = ctx.options.anderson_accel;
        // Unsteady friction (issue #156): dimensionless, no unit
        // conversion.
        dw_solver_.unsteady_friction = ctx.options.unsteady_friction;
        dw_solver_.uf_k3 = ctx.options.uf_k3;
        dw_solver_.tpa_celerity = ctx.options.tpa_celerity; // #156

        dw_solver_.init(n_nodes, n_links, groups_, ctx);
        // A conduit that starts above its crown books its slot water now, before
        // the mass balance records the initial storage (issues #249, #250).
        dw_solver_.seedSurchargedStart(ctx);
        dw_solver_.attachDeviceMarcher(nullptr, ctx);

        // DW_BACKEND: OMP or CUDA runs the Picard loop on the
        // plugin's device marcher (dw/DwDeviceMarcher.hpp) when the model is
        // inside its scope and the plugin is usable; otherwise the CPU solver
        // runs and the run says why, once. AUTO stays on the CPU, as
        // FV_BACKEND AUTO does. OPENSWMM_DW_BACKEND overrides the option as
        // OPENSWMM_FV_BACKEND overrides FV_BACKEND; an unrecognised value acts
        // as CPU.
        fv::Backend dw_backend = ctx.options.dw_backend;
        if (const char* env = std::getenv("OPENSWMM_DW_BACKEND"); env && *env) {
            std::string token(env);
            for (char& c : token)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (!parseDwBackend(token, dw_backend)) {
                ctx.warnings.push_back(format_warning(WARN_DW_BACKEND_CPU, env,
                                                      "(invalid OPENSWMM_DW_BACKEND value)"));
                dw_backend = fv::Backend::CPU;
            }
        }
        if (dw_backend != fv::Backend::CPU && dw_backend != fv::Backend::AUTO) {
            const std::string token = dwBackendToken(dw_backend);
            std::string why = dw_solver_.deviceScope(ctx);
            if (!why.empty()) {
                why = "outside its scope: " + why;
            } else {
                std::string backend = token, label;
                for (char& c : backend)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                try {
                    auto marcher =
                        fv::makeDwDeviceMarcher(backend, ctx.options.num_threads, &label, &why);
                    if (marcher) {
                        dw_solver_.attachDeviceMarcher(std::move(marcher), ctx);
                        if (const char* trace = std::getenv("OPENSWMM_DW_DIAGNOSTICS");
                            trace && std::strcmp(trace, "1") == 0)
                            std::fprintf(stderr, "[openswmm DW] using device backend: %s\n",
                                         label.c_str());
                    }
                } catch (const std::exception& error) {
                    dw_solver_.attachDeviceMarcher(nullptr, ctx);
                    why = std::string("the device marcher failed: ") + error.what();
                }
            }
            if (!dw_solver_.hasDeviceMarcher())
                ctx.warnings.push_back(format_warning(WARN_DW_BACKEND_CPU, token, "(" + why + ")"));
        }
        break;
    }
    case RouteModel::FV: {
        try {
            initFv(ctx);
        } catch (const std::exception& error) {
            fv_solver_.reset();
            fv_errors_.push_back(std::string("FV initialization failed: ") + error.what());
        }
        break;
    }
    case RouteModel::STEADY: {
        // Build topological link order (same as KW — upstream → downstream)
        const std::vector<int> divert = buildDivertLinks(ctx);
        int n_sorted = toposort::sortLinks(ctx.links.node1.data(), ctx.links.node2.data(), n_links,
                                           n_nodes, steady_sorted_links_, divert.data());
        // Gap #44: detect routing loop (cycle)
        if (n_sorted < n_links)
            cycle_detected_ = true;
        break;
    }
    }

    // Divider data now lives in the relational side-table
    // ctx.node_subtypes.dividers, built once at hydraulics init (after this
    // Router::init returns). computeDividerFlows() reads it directly, so the
    // former local DividerSoA build has been removed.
    // See docs/relational/RELATIONAL_NODE_REFACTOR_PLAN.md (Phase 2).
}

// ============================================================================
// Step
// ============================================================================

int Router::step(SimulationContext& ctx, double dt, double evap_rate,
                 dynwave::DWSolver::NonConduitFlowFunc non_conduit_fn) {
    return stepImpl(ctx, dt, evap_rate, std::move(non_conduit_fn), false);
}

std::unique_ptr<Router> Router::privateDynamicWaveWindow() const {
    if (model_ != RouteModel::DYNWAVE || checkpoint_context_ || !dw_solver_.isInitialized())
        throw std::runtime_error(
            "Private Richards routing requires initialized dynamic wave outside a checkpoint session.");
    // Unreachable today (the device scope has no LID nodes); the copy would drop the marcher.
    if (dw_solver_.hasDeviceMarcher())
        throw std::runtime_error("Private Richards routing does not run on a DW_BACKEND device.");
    auto r = std::make_unique<Router>();
    r->model_ = model_;
    r->groups_ = groups_;
    r->dw_solver_ = dw_solver_;
    r->groups_.setBypassMask(nullptr);
    r->dw_solver_.groups_ = &r->groups_;
    r->lstep_enabled_ = lstep_enabled_;
    r->lstep_rs_ = lstep_rs_;
    r->lstep_pmin_ = lstep_pmin_;
    r->lstep_pmax_ = lstep_pmax_;
    r->lstep_pdt_time_ = lstep_pdt_time_;
    r->lstep_ptime_ = lstep_ptime_;
    r->lstep_pbin_ = lstep_pbin_;
    return r;
}
void Router::publishDynamicWaveWindow(Router& r) noexcept {
    static_assert(std::is_nothrow_swappable_v<XSectGroups>);
    static_assert(std::is_nothrow_swappable_v<dynwave::DWSolver>);
    using std::swap;
    swap(groups_, r.groups_);
    swap(dw_solver_, r.dw_solver_);
    groups_.setBypassMask(nullptr);
    r.groups_.setBypassMask(nullptr);
    dw_solver_.groups_ = &groups_;
    r.dw_solver_.groups_ = &r.groups_;
}

int Router::stepImpl(SimulationContext& ctx, double dt, double evap_rate,
                     dynwave::DWSolver::NonConduitFlowFunc non_conduit_fn, bool owned_callback) {
    const bool mesh_richards = lidnode::validateRichardsRouting(ctx, dt);
    if (mesh_richards && model_ != RouteModel::DYNWAVE)
        throw std::runtime_error(
            "Joint Mesh Richards routing is qualified only for native dynamic wave.");
    if (checkpoint_context_)
        checkCheckpointStep(ctx, dt, evap_rate, bool(non_conduit_fn), owned_callback);
    // 1. Old states are saved ONCE per step by SWMMEngine::step() BEFORE
    //    lateral inflows are assembled — matching legacy routing_execute,
    //    which snapshots old hyd state / oldLatFlow (initSystemInflows,
    //    routing.c:431) before addSystemInflows fills the new laterals.
    //    A second save here clobbered old_lat_flow with the CURRENT step's
    //    just-assembled laterals, corrupting the reported (interpolated)
    //    NODE_LATFLOW while leaving solver state untouched. Standalone
    //    Router users (unit tests) must call ctx.nodes/links.save_state()
    //    themselves before step().

    // 2. Init node flows from laterals and losses (includes storage evap)
    {
        perf::ProcessTimer t_init(perf::ProcessPhase::step_init_node_flows);
        initNodeFlows(ctx, dt, evap_rate);
    }

    // 2b. Compute conduit evaporation and seepage loss rates.
    // For DYNWAVE this is done PER Picard iteration inside DWSolver::execute
    // (recomputeConduitLosses), matching legacy dwflow which calls
    // link_getLossRate every iteration with a flow-class gate. Computing it
    // once here (start-of-step, ungated) would leak loss onto dry/up-dry
    // conduits and freeze the rate. KINWAVE/STEADY are non-iterative, so the
    // once-per-step computation matches their legacy behavior.
    if (model_ != RouteModel::DYNWAVE)
        computeConduitLosses(ctx, dt, evap_rate);

    // 3. Set outfall boundary depths (P8-G03) — at the START of the step:
    // legacy's dynamic wave enters iteration 0 with the depth its previous
    // step's last link_setOutfallDepth left (that step's end-of-step stage
    // = this step's start), and re-evaluates at the end of THIS step only
    // from iteration 1 on (dynwave.c:600, inside the iteration loop —
    // DynamicWave.cpp's Step 4b). KW/SF set it once at init (flowrout.c:390).
    {
        perf::ProcessTimer t_outfalls(perf::ProcessPhase::step_outfall_depths);
        outfall::setAllOutfallDepths(ctx, 0.0);
    }

    // 4. Dispatch to solver
    int iters = 0;
    switch (model_) {
    case RouteModel::KINWAVE:
        // Storage nodes are converged INSIDE the sorted-link loop, before
        // the links they drain through are routed (legacy flowrout.c:183).
        // A post-pass cannot do it: an outlet structure's flow depends on
        // the very depth the pass is trying to find.
        iters = kw_solver_.execute(ctx, dt, structures_);
        break;

    case RouteModel::DYNWAVE:
        // Pass evap_rate so dq6 can be recomputed per Picard iteration (Gap #14)
        dw_solver_.evap_rate = evap_rate;
        iters = dw_solver_.execute(ctx, dt, non_conduit_fn);
        break;

    case RouteModel::FV:
        iters = stepFv(ctx, dt, non_conduit_fn);
        break;

    case RouteModel::STEADY:
        iters = executeSteadyFlow(ctx, dt);
        break;
    }

    // Divider flows are computed where legacy computes them — inside the
    // routing passes via divider::getOutflow (node_getOutflow dispatch), not
    // as a post-step overwrite. A post-step pass clobbered the diversion
    // link's routed flow under every model, including DYNWAVE where legacy
    // ignores the divider relation for true conduits.

    // 6. Update link final states (depth, volume)
    //
    // NOT under FV: publishFv has already written every node's head, and an
    // FV head is PIEZOMETRIC. `head = invert + depth` cannot express one that
    // sits below the node's own invert, because the published depth is a
    // water depth floored at zero — so recomputing here silently replaced it
    // with the invert. Measured on the issue #156 TPA sealed-drawdown
    // fixture: the apex head reached 3.5 ft inside the step (invert 6.0) and
    // every reader outside the solver saw exactly 6.0, which is what made the
    // sub-atmospheric gate unfalsifiable. For every node whose head is at or
    // above its invert the two agree exactly, so this changes nothing else.
    //
    // The other routers still need it: they set depth as the primary variable
    // and derive head from it, and DYNWAVE's own head writes happen per
    // Picard pass rather than once at the end.
    if (ctx.options.routing_model != RoutingModel::FV)
        updateLinkStates(ctx);

    if (mesh_richards)
        for (auto& s : ctx.node_subtypes.storages.lid_state)
            if (s.richards_mesh_pending_finish)
                s.richards_mesh_routed = true;
    if (checkpoint_context_)
        checkpoint_step_finished_ = true;
    return iters;
}

// ============================================================================
// getAdaptiveStep
// ============================================================================

double Router::getAdaptiveStep(SimulationContext& ctx, double fixed_step, double courant) {
    // Legacy routing_getRoutingStep (routing.c:170): a model with no links
    // always routes at the user's fixed step — the DW variable-step machinery
    // is never entered. Without this guard the DW path returns MinRouteStep
    // (0.5 s) for the FIRST step, permanently offsetting the routing grid so
    // runoff windows advance one step early relative to every report
    // boundary (all non-interpolated report values shift a window).
    if (ctx.n_links() == 0)
        return fixed_step;
    if (model_ == RouteModel::DYNWAVE) {
        return dw_solver_.getRoutingStep(ctx, fixed_step, courant);
    }
    if (model_ == RouteModel::FV && fv_solver_) {
        // The FV solver substeps internally at its own CFL limit, so the
        // ROUTING step is only the reporting/forcing cadence — there is no
        // stability reason to shrink it. Publishing the substep census as the
        // suggestion anyway lets VARIABLE_STEP models see the same signal DW
        // gives them, and keeps a routing step from spanning so many substeps
        // that structure flows (held constant across them, D-FV3) go stale.
        const double sug = fv_solver_->suggested_step();
        if (courant > 0.0 && sug > 0.0) {
            const double cap = std::max(fixed_step * courant, sug);
            return std::min(fixed_step, cap);
        }
    }
    return fixed_step;
}

// ============================================================================
// Internal helpers
// ============================================================================

// ============================================================================
// Conduit time step summary ([REPORT] LINK_STEPS) — reporting only
// ============================================================================

bool Router::enableLinkStepStats(SimulationContext& ctx) {
    lstep_rs_ = ctx.options.routing_step;
    lstep_enabled_ = false;
    if (model_ == RouteModel::DYNWAVE) {
        lstep_enabled_ = true;
    } else if (model_ == RouteModel::FV) {
        auto* impl = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
        if (impl) {
            const auto n = static_cast<std::size_t>(ctx.n_links());
            lstep_pmin_.assign(n, 0.0);
            lstep_pmax_.assign(n, 0.0);
            lstep_pdt_time_.assign(n, 0.0);
            lstep_ptime_.assign(n, 0.0);
            lstep_pbin_.assign(n * LinkData::N_LSTEP_BINS, 0.0);
            impl->setConduitStepSink(&Router::fvStepSink, this);
            lstep_enabled_ = true;
        }
    }
    return lstep_enabled_;
}

void Router::fvStepSink(void* user, int conduit, double dt, double dur) {
    auto* self = static_cast<Router*>(user);
    const int j = self->fv_mesh_.conduit_link[static_cast<std::size_t>(conduit)];
    if (j < 0)
        return;
    dt = std::min(dt, self->lstep_rs_); // same cap as DW: the routing step
    const auto u = static_cast<std::size_t>(j);
    if (self->lstep_ptime_[u] <= 0.0 || dt < self->lstep_pmin_[u])
        self->lstep_pmin_[u] = dt;
    if (dt > self->lstep_pmax_[u])
        self->lstep_pmax_[u] = dt;
    self->lstep_pdt_time_[u] += dt * dur;
    self->lstep_ptime_[u] += dur;
    self->lstep_pbin_[u * LinkData::N_LSTEP_BINS +
                      static_cast<std::size_t>(LinkData::lstep_bin(dt, self->lstep_rs_))] += dur;
}

void Router::accumulateLinkStepStats(SimulationContext& ctx, double dt, bool in_window) {
    if (!lstep_enabled_)
        return;
    if (model_ == RouteModel::DYNWAVE) {
        if (in_window)
            dw_solver_.accumulateLinkStepStats(ctx, dt, ctx.options.routing_step,
                                               ctx.options.variable_step);
        return;
    }
    // FV: fold the pending samples of this advance() (or drop them), then reset.
    auto& L = ctx.links;
    constexpr auto NB = static_cast<std::size_t>(LinkData::N_LSTEP_BINS);
    for (std::size_t u = 0; u < lstep_ptime_.size(); ++u) {
        if (lstep_ptime_[u] <= 0.0)
            continue;
        if (in_window) {
            if (L.stat_lstep_time[u] <= 0.0 || lstep_pmin_[u] < L.stat_lstep_min[u])
                L.stat_lstep_min[u] = lstep_pmin_[u];
            L.stat_lstep_max[u] = std::max(L.stat_lstep_max[u], lstep_pmax_[u]);
            L.stat_lstep_dt_time[u] += lstep_pdt_time_[u];
            L.stat_lstep_time[u] += lstep_ptime_[u];
            for (std::size_t b = 0; b < NB; ++b)
                L.stat_lstep_bin_time[u * NB + b] += lstep_pbin_[u * NB + b];
        }
        lstep_pmin_[u] = lstep_pmax_[u] = lstep_pdt_time_[u] = lstep_ptime_[u] = 0.0;
        for (std::size_t b = 0; b < NB; ++b)
            lstep_pbin_[u * NB + b] = 0.0;
    }
}

void Router::initNodeFlows(SimulationContext& ctx, double dt, double evap_rate) {
    auto& nodes = ctx.nodes;
    int n = ctx.n_nodes();
    // Track 1A (2026-11-26): every node writes only its own rows, so the pass
    // runs in parallel when the node count warrants it; storage nodes, whose
    // losses read curve tables through the shared lookup cursor, follow in a
    // serial pass in index order. Bit for bit the serial loop's results.
    const auto init_node = [&](int i) {
        auto ui = static_cast<std::size_t>(i);

        // Compute storage node losses (evaporation + seepage)
        // (matching legacy node.c storage_getLosses)
        double loss_rate = 0.0;
        if (nodes.type[ui] == NodeType::STORAGE) {
            // Relational refactor (Phase 4): storage config (evap fraction, seep
            // rate) and per-step losses live in the dense side-table; storage_row
            // is valid for any STORAGE node.
            const int sr = ctx.node_subtypes.storage_row(i);
            auto& st = ctx.node_subtypes.storages;
            const auto sru = static_cast<std::size_t>(sr);
            const double evap_frac = (sr >= 0) ? st.evap_frac[sru] : 0.0;
            const double seep_rate = (sr >= 0) ? st.seep_rate[sru] : 0.0;
            double stor_evap_rate = evap_rate * evap_frac;
            if (sr >= 0 && !st.lid_state[sru].cells.empty()) {
                const auto& state = st.lid_state[sru];
                const double potential = evap_rate * evap_frac * state.cells.front().area;
                // The column has already evaporated retained moisture. Only
                // the unspent demand is allowed to draw mobile water.
                const double area =
                    node::getSurfArea(nodes, i, nodes.depth[ui], &ctx.tables,
                                      ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)),
                                      &ctx.node_subtypes);
                stor_evap_rate =
                    area > 0.0 ? std::max(0.0, potential - state.evap_volume / dt) / area : 0.0;
                if (state.richards)
                    stor_evap_rate = 0; // one ET budget inside the ODE
            }

            // exfil_cfs is pre-computed by ExfilSolver::computeAll() (called before
            // router_.step()) and handed over as the RAW rate in exfil_rate, so
            // the joint cap below sees exactly what legacy storage_getLosses
            // sees (no pre-cap, no volume*dt/dt round-trip).
            double exfil_cfs = (sr >= 0) ? st.exfil_rate[sru] : 0.0;

            if (stor_evap_rate > 0.0 || seep_rate > 0.0 || exfil_cfs > 0.0) {
                double depth = nodes.depth[ui];
                double area =
                    node::getSurfArea(nodes, i, depth, &ctx.tables,
                                      ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)),
                                      &ctx.node_subtypes);

                // Evaporation rate over surface area (cfs). Legacy
                // storage_getLosses (node.c:1069) multiplies by the area ONLY
                // when the stored volume exceeds FUDGE and otherwise leaves
                // `evapRate` as the bare ft/s rate — which it then returns as
                // a cfs loss. v6 zeroed that case; an almost-empty storage
                // therefore lost nothing where legacy books ~4e-8 cfs, and the
                // 1-ULP gap in the node's outflow grew into a deck-wide
                // divergence (usgs-runoff's P005). Quirk reproduced verbatim.
                double evap_cfs = stor_evap_rate;
                if (nodes.volume[ui] > constants::FUDGE)
                    evap_cfs = area * stor_evap_rate;

                // Total loss cannot exceed stored volume
                // (also caps the pre-computed exfil rate from ExfilSolver)
                double total_loss = (evap_cfs + exfil_cfs) * dt;
                if (total_loss > nodes.volume[ui] && total_loss > 0.0) {
                    double ratio = nodes.volume[ui] / total_loss;
                    evap_cfs *= ratio;
                    exfil_cfs *= ratio;
                }

                if (sr >= 0) {
                    st.evap_loss[sru] = evap_cfs * dt;
                    st.exfil_loss[sru] = exfil_cfs * dt;
                }
                loss_rate = evap_cfs + exfil_cfs;
            } else if (sr >= 0) {
                st.evap_loss[sru] = 0.0;
                st.exfil_loss[sru] = 0.0;
            }
        }
        nodes.losses[ui] = loss_rate;

        // Initialize inflow from lateral flow and outflow from losses
        // (matching legacy node.c node_initFlows lines 320-321)
        nodes.inflow[ui] = nodes.lat_flow[ui];
        nodes.outflow[ui] = nodes.losses[ui];

        // Set overflow from excess stored volume
        // (matching legacy node.c node_initFlows lines 324-326)
        // Legacy node_initInflow: overflow = any excess stored volume over
        // legacy's Node.fullVolume — NodeData::rpt_full_volume (0 for a
        // junction, the curve's full volume for storage, a Type-1 pump wet
        // well's curve maximum). The dynamic wave and the tree routers both
        // book node volume in that convention (kinwave::finishRouting's
        // setNewNodeState port); FV keeps its own full_volume. Under KW a
        // ponded junction's whole pond is the overflow that getLinkInflow
        // re-injects (Node.inflow + Node.overflow) — new-mikeurbancn's 6033
        // fed its pipe 0.2816 cfs against legacy's 0.2831 with the engine's
        // MIN_SURFAREA-based full volume subtracted.
        const double full_vol = (ctx.options.routing_model == RoutingModel::FV)
                                    ? nodes.full_volume[ui]
                                    : nodes.rpt_full_volume[ui];
        if (nodes.volume[ui] > full_vol && dt > 0.0) {
            nodes.overflow[ui] = (nodes.volume[ui] - full_vol) / dt;
        } else {
            nodes.overflow[ui] = 0.0;
        }
    };
    const int threads = threadinfo::perObjectThreads(ctx.options.num_threads, n);
    if (threads > 1) {
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(threads)
#endif
        for (int i = 0; i < n; ++i)
            if (nodes.type[static_cast<std::size_t>(i)] != NodeType::STORAGE)
                init_node(i);
        for (int i = 0; i < n; ++i)
            if (nodes.type[static_cast<std::size_t>(i)] == NodeType::STORAGE)
                init_node(i);
    } else {
        for (int i = 0; i < n; ++i)
            init_node(i);
    }
}

// ============================================================================
// computeConduitLosses — evaporation and seepage from conduits
// (matching legacy link.c conduit_getLossRate)
// ============================================================================

void Router::computeConduitLosses(SimulationContext& ctx, double dt, double evap_rate) {
    auto& links = ctx.links;
    int n = ctx.n_links();

    for (int j = 0; j < n; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (links.type[uj] != LinkType::CONDUIT)
            continue;
        auto& CD = ctx.link_subtypes.conduits;
        const auto ucr = static_cast<std::size_t>(ctx.link_subtypes.conduit_row(j));

        double depth = 0.5 * (links.old_depth[uj] + links.depth[uj]);
        double evap_loss = 0.0;
        double seep_loss = 0.0;

        if (depth > constants::FUDGE) {
            // Use the ROUTING length (legacy `conduit_getLossRate`
            // line 1358: `length = conduit_getLength(j)`) — the authored
            // [CONDUITS] length for every section but IRREGULAR, and NOT
            // `Conduit[k].modLength` (lengthened). The lengthened length
            // appears only in the momentum equation (`dwflow.c:133`), not
            // in loss-volume accounting.
            double length = CD.true_length[ucr];
            if (length <= 0.0)
                length = CD.length[ucr];
            if (length <= 0.0)
                length = CD.mod_length[ucr];
            int batch_shape = links.xsect_batch_shape[uj];
            const int cheb_idx = links.xsect_cheb_idx[uj];
            // The compiled boundary decides for a POLYGON (or an EXACT section).
            const bool isOpenShape = link::isOpenSection(links, uj, ctx.cheb_sections);

            // Evaporation for open conduits only.
            //
            // NOTE (IRREGULAR conduit evap, user2/user5): the cross-section
            // GEOMETRY is bit-faithful to legacy (verified: extran8a's IRREGULAR
            // conduits are byte-identical; buildTables + lookup are 1:1 ports).
            // The residual divergence is NOT geometry — it is the conduit-loss
            // ACCOUNTING timing: legacy computes conduit evap PER PICARD ITERATION
            // inside dwflow_findConduitFlow (using the current-iteration depth +
            // the DW volume cap, and skipping bypassed conduits), whereas this
            // runs ONCE per step before the Picard loop using the start-of-step
            // depth. On natural channels this seeds a ~1e-5 cfs difference that
            // the surcharge dynamics amplify. Reproducing legacy bit-for-bit
            // requires moving conduit-loss evaluation into the iteration loop.
            // The transect top-width below uses the linear approximation; the
            // faithful getWofY was tried and does NOT resolve the parity gap
            // (the gap is the timing, not the width). See PARITY_FINDINGS.
            // G-X4: with the aquifer coupled the seepage is signed and
            // `[2D_AQUIFER_LINKS] KC` can give a conduit with no [LOSSES]
            // rate an exchange, so the gate is the effective conductivity.
            const bool gw_two_way = !CD.gw_coupled.empty() && CD.gw_coupled[ucr] != 0;
            const double k_seep = gw_two_way ? CD.gw_kc[ucr] : CD.seep_rate[ucr];
            // isOpenShape (above) is the cheb-aware test; xsect::isOpen(batch_shape)
            // would be blind to a POLYGON / EXACT compiled boundary.
            const bool wantEvap = isOpenShape && evap_rate > 0.0;
            const bool wantSeep = k_seep > 0.0;
            if (wantEvap || wantSeep) {
                // Faithful params (matching DynamicWave.cpp::buildXSP): the
                // previous minimal {type, y_full, a_full, w_max} left y_bot/
                // s_bot/a_bot/r_bot at 0, so getWofY returned width 0 — and
                // seepage/evap were identically zero — for every shape whose
                // width law needs them (TRAPEZOIDAL, TRIANGULAR, PARABOLIC,
                // POWER, RECT_TRIANG, RECT_ROUND, MOD_BASKET) plus every
                // tabulated shape (no transect tables wired). Legacy
                // conduit_getLossRate uses the full xsect for all of them.
                XSectParams xs{};
                xs.type = batch_shape;
                xs.y_full = links.xsect_y_full[uj];
                xs.a_full = links.xsect_a_full[uj];
                xs.w_max = links.xsect_w_max[uj];
                xs.yw_max = links.xsect_yw_max[uj];
                xs.r_full = links.xsect_r_full[uj];
                xs.s_full = links.xsect_s_full[uj];
                xs.s_max = links.xsect_s_max[uj];
                xs.y_bot = links.xsect_y_bot[uj];
                xs.a_bot = links.xsect_a_bot[uj];
                xs.s_bot = links.xsect_s_bot[uj];
                xs.r_bot = links.xsect_r_bot[uj];
                if (batch_shape == static_cast<int>(XSectShape::IRREGULAR) ||
                    batch_shape == static_cast<int>(XSectShape::CUSTOM) ||
                    batch_shape == static_cast<int>(XSectShape::STREET_XSECT)) {
                    const int ci = links.xsect_curve[uj];
                    if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.transect_tables.size()) {
                        const auto& td = ctx.transect_tables[static_cast<std::size_t>(ci)];
                        xs.transect = ci;
                        xs.area_tbl = td.area_tbl;
                        xs.hrad_tbl = td.hrad_tbl;
                        xs.width_tbl = td.width_tbl;
                        xs.area_lut = &td.area_lut;
                        xs.transect_tbl_size = transect::N_TRANSECT_TBL;
                    }
                }
                if (cheb_idx >= 0 && static_cast<std::size_t>(cheb_idx) < ctx.cheb_sections.size())
                    xs.cheb = &ctx.cheb_sections[static_cast<std::size_t>(cheb_idx)];

                if (wantEvap) {
                    double top_width;
                    if (batch_shape == static_cast<int>(XSectShape::IRREGULAR) ||
                        batch_shape == static_cast<int>(XSectShape::CUSTOM)) {
                        // Deliberate linear approximation — see the PARITY
                        // note above (the gap is timing, not the width law).
                        top_width =
                            (xs.y_full > 0.0) ? xs.w_max * std::min(depth / xs.y_full, 1.0) : 0.0;
                    } else {
                        top_width = xsect::getWofY(xs, depth);
                    }
                    evap_loss = top_width * length * evap_rate;
                }

                // Seepage loss
                if (wantSeep) {
                    double d_seep = depth;
                    // Legacy conduit_getLossRate: RECT_CLOSED uses wMax
                    // directly (getWofY's tabulated crown width is 0 exactly
                    // at full depth); every other shape clamps depth to
                    // yw_max first.
                    double width;
                    if (batch_shape == static_cast<int>(XSectShape::RECT_CLOSED)) {
                        width = xs.w_max;
                    } else {
                        if (d_seep >= xs.yw_max)
                            d_seep = xs.yw_max;
                        width = xsect::getWofY(xs, d_seep);
                    }
                    seep_loss = k_seep * width * length;
                    // Monthly conductivity adjustment (legacy link.c:1378:
                    // seepLossRate *= Adjust.hydconFactor). infil_factor
                    // mirrors adjust_hydcon[mon] each step (A2d) and is 1.0
                    // exactly on unadjusted decks.
                    seep_loss *= ctx.climate_state.infil_factor;
                    if (gw_two_way) { // G-X4: signed conductance + gain cap
                        seep_loss *= hydraulics::aquiferSeepFactor(depth, CD.gw_head_rel[ucr],
                                                                   CD.gw_dc[ucr]);
                        seep_loss = hydraulics::capAquiferGain(seep_loss, CD.gw_gain_max[ucr]);
                    }
                }
            }

            // Limit the total to what is actually there. A volume-tracking
            // solver caps on the water it holds (legacy conduit_getLossRate
            // under DW: newVolume / (barrels * tstep)); FV also tracks aggregate
            // volume but loss rates are per barrel. Capping
            // it on |flow| meant standing water in a conduit with no flow
            // never evaporated at all. KINWAVE / STEADY cap on the CURRENT
            // solve's inflow (legacy passes qin*Qfull per barrel into
            // link_getLossRate, `q = ABS(q)`), which the solvers apply
            // themselves and write back — the previous step's outflow used
            // here was 0 on the first wet step, so the rate was capped to 0
            // where legacy lost evaporation from the start (runoff29-sw5).
            // G-X4: a gaining conduit brings water IN, so it is not part of
            // what the conduit can afford to lose; the cap sees the losing
            // components only and the gain passes through (the aquifer's own
            // budget bounds it).
            double total = evap_loss + std::max(seep_loss, 0.0);
            if (total > 0.0 && (model_ == RouteModel::DYNWAVE || model_ == RouteModel::FV)) {
                double q_avail = links.volume[uj] / (dt * CD.barrels[ucr]);
                if (total > q_avail && q_avail >= 0.0) {
                    double ratio = q_avail / total;
                    evap_loss *= ratio;
                    if (seep_loss > 0.0)
                        seep_loss *= ratio;
                }
            }
        }

        hydraulics::applySeepageForcing(ctx, uj, seep_loss); // G-X4

        CD.evap_loss_rate[ucr] = evap_loss;
        CD.seep_loss_rate[ucr] = seep_loss;
    }
}

// ============================================================================
// executeSteadyFlow — Gap #33
// Matches legacy steadyflow_execute() in flowrout.c.
// For each conduit (in topological order):
//   q = upstream_inflow / barrels - loss_rate
//   s = q / beta  →  a = getAofS(xs, s)     (Manning normal-depth area)
//   a is the same at both inlet and outlet (uniform steady state)
// Non-conduits pass inflow through unchanged.
// ============================================================================

int Router::executeSteadyFlow(SimulationContext& ctx, double dt) {
    auto& links = ctx.links;
    auto& nodes = ctx.nodes;

    // Fall back to natural order if topo sort is empty (shouldn't happen)
    const auto& order = steady_sorted_links_.empty() ? [&]() -> const std::vector<int>& {
        static thread_local std::vector<int> fallback;
        int nl = ctx.n_links();
        fallback.resize(static_cast<std::size_t>(nl));
        for (int j = 0; j < nl; ++j)
            fallback[static_cast<std::size_t>(j)] = j;
        return fallback;
    }()
        : steady_sorted_links_;

    steady_storage_updated_.assign(static_cast<std::size_t>(ctx.n_nodes()), 0);
    steady_y_.assign(static_cast<std::size_t>(ctx.n_links()), 0.0);

    for (int idx = 0; idx < static_cast<int>(order.size()); ++idx) {
        int j = order[static_cast<std::size_t>(idx)];
        auto uj = static_cast<std::size_t>(j);

        // PARITY flowrout.c:181-183 — converge a storage unit's depth before
        // routing the links it drains through (see the KINWAVE case).
        {
            int n1s = links.node1[uj];
            if (n1s >= 0 && nodes.type[static_cast<std::size_t>(n1s)] == NodeType::STORAGE &&
                !steady_storage_updated_[static_cast<std::size_t>(n1s)]) {
                kinwave::updateStorageState(ctx, structures_, order, idx, n1s, dt);
                steady_storage_updated_[static_cast<std::size_t>(n1s)] = 1;
            }
        }

        // Non-conduit links are not routed — steadyflow_execute returns
        // *qout = *qin for them — but their INFLOW is their own head-discharge
        // relation, not the upstream node's inflow (legacy getLinkInflow).
        if (links.type[uj] != LinkType::CONDUIT) {
            int n1 = links.node1[uj];
            int n2 = links.node2[uj];
            double q = kinwave::getLinkInflow(ctx, structures_, j, dt);
            links.flow[uj] = q;
            if (n1 >= 0)
                nodes.outflow[static_cast<std::size_t>(n1)] += q;
            if (n2 >= 0)
                nodes.inflow[static_cast<std::size_t>(n2)] += q;
            continue;
        }
        auto& CD = ctx.link_subtypes.conduits;
        const auto ucr = static_cast<std::size_t>(ctx.link_subtypes.conduit_row(j));

        // DUMMY cross-section: routed like every other link in legacy —
        // getLinkInflow (divider/storage dispatch, qLimit and max-outflow
        // caps), steadyflow_execute passes it through, and BOTH end nodes'
        // flow accumulators are updated (flowrout.c:196-197).
        if (links.xsect_shape[uj] == XsectShape::DUMMY) {
            int n1 = links.node1[uj];
            int n2 = links.node2[uj];
            double q = kinwave::getLinkInflow(ctx, structures_, j, dt);
            links.flow[uj] = q;
            if (n1 >= 0)
                nodes.outflow[static_cast<std::size_t>(n1)] += q;
            if (n2 >= 0)
                nodes.inflow[static_cast<std::size_t>(n2)] += q;
            links.depth[uj] = 0.0;
            links.volume[uj] = 0.0;
            continue;
        }

        // Gather inflow at upstream node — legacy getLinkInflow
        // (storage/divider/junction dispatch, qLimit, max-outflow cap).
        int n1 = links.node1[uj];
        double qin = 0.0;
        if (n1 >= 0) {
            qin = kinwave::getLinkInflow(ctx, structures_, j, dt);
        }

        double barrels = static_cast<double>(std::max(CD.barrels[ucr], 1));
        double q = qin / barrels;

        // Subtract the conduit loss rate (evap + seep per barrel), capped on
        // this solve's per-barrel inflow as legacy conduit_getLossRate does
        // for SF (`q = ABS(q)`; both components scaled by q / total and
        // stored for the mass balance).
        double loss_rate = kinwave::capConduitLoss(ctx, ucr, std::fabs(q));
        q -= loss_rate;
        if (q < 0.0)
            q = 0.0;

        // Build cross-section params once (used for getAofS and getYofA below).
        XSectParams xs = buildXSP(ctx, uj);

        // Manning normal-depth area.
        double q_full = CD.q_full[ucr];
        double a_full = links.xsect_a_full[uj];
        double a;
        if (q >= q_full) {
            // Cap at full flow; adjust qin to reflect the cap.
            // Matches legacy: (*qin) = q * barrels when q > qFull.
            q = q_full;
            a = a_full;
            qin = q * barrels;
        } else {
            // s = q / beta  →  a = xsect::getAofS(xs, s)
            // Matches legacy: s = q / beta; a1 = xsect_getAofS(&xsect, s).
            double beta = CD.beta[ucr];
            if (beta > 0.0) {
                double s = q / beta;
                a = xsect::getAofS(xs, s);
            } else {
                a = 0.0;
            }
        }

        // Steady state: same area (and flow) at both inlet and outlet.
        double qout = q * barrels;
        links.flow[uj] = qout;

        // Update node flows.
        if (n1 >= 0)
            nodes.outflow[static_cast<std::size_t>(n1)] += qin;
        int n2 = links.node2[uj];
        if (n2 >= 0)
            nodes.inflow[static_cast<std::size_t>(n2)] += qout;

        // Update link depth and volume.
        // In steady state a1 == a2, so depth and volume are uniform.
        double y = xsect::getYofA(xs, a);
        // legacy flowrout.c:698 books the steady-flow volume over
        // link_getLength(j) — the routing length, not modLength.
        double length = CD.true_length[ucr];
        if (length <= 0.0)
            length = CD.length[ucr];

        links.depth[uj] = y;
        links.volume[uj] = a * length * barrels;
        steady_y_[uj] = y;

        // Gap #57: steady flow — same area at both ends, so both full or neither.
        CD.full_state[ucr] = (a_full > 0.0 && a >= a_full) ? int8_t{3} : int8_t{0};
        // Node depths are raised AFTER the per-node volume/overflow pass, in
        // kinwave::finishRouting — legacy runs setNewNodeState for every node
        // before any setNewLinkState raises a depth (flowrout.c:203-205).
    }

    // Legacy end-of-step passes: setNewNodeState for every node, then
    // setNewLinkState's node-depth raises (steady: same depth at both ends).
    kinwave::finishRouting(ctx, structures_, order, steady_storage_updated_, steady_y_, steady_y_,
                           dt);

    return 1; // steady flow always converges in one pass
}

void Router::updateLinkStates(SimulationContext& ctx) {
    auto& links = ctx.links;

    // Batch-compute depths from areas for all links
    // (area_mid is stored in the DW solver; for KW, compute from a1/a2)
    // For now: depth and volume are set directly by the solvers

    // Update node heads
    node::computeHeads(ctx.nodes.invert_elev.data(), ctx.nodes.depth.data(), ctx.nodes.head.data(),
                       ctx.n_nodes());
}

// ============================================================================
// Explicit finite-volume routing (FLOW_ROUTING FV)
// ============================================================================

/**
 * @brief Build the FV mesh, pick a backend and seed the solver state.
 *
 * Called from Router::init AFTER the Courant-lengthening block has written
 * mod_length/rough_factor: the mesh reuses that lengthening as its Δx floor and
 * the friction closure as its rough_factor, so the two must already agree.
 */
double Router::debitFvNode(SimulationContext& ctx, int node, double volume) {
    auto* native = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    if (model_ != RouteModel::FV || !native)
        return 0.0;
    const double paid = native->debitNode(node, volume);
    const auto un = static_cast<std::size_t>(node);
    ctx.nodes.head[un] = fv_state_.node_head[un];
    ctx.nodes.depth[un] = std::max(0.0, fv_state_.node_head[un] - ctx.nodes.invert_elev[un]);
    ctx.nodes.volume[un] = fv_state_.node_volume[un];
    return paid;
}

void Router::refreshFvNodePonding(SimulationContext& ctx) {
    if (model_ != RouteModel::FV || fv_mesh_.n_nodes() == 0)
        return;
    fv::refreshNodePonding(ctx, fv_mesh_);
    // The built-in solver reads node_can_pond / node_ponded_area through its
    // mesh pointer at use time; a device marcher attached to it holds a copy,
    // which is refreshed here. Any other backend received the mesh once, at
    // initialize: say so rather than let coupled junctions silently clamp at
    // the rim there.
    auto* fv_native = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    if (fv_native)
        fv_native->refreshDeviceMesh();
    if (!fv_native && fv_backend_.rfind("cpu", 0) != 0) {
        bool any_coupled = false;
        for (std::size_t i = 0; i < ctx.coupled_node.size() && !any_coupled; ++i)
            any_coupled = ctx.coupled_node[i] != 0;
        if (any_coupled)
            ctx.warnings.push_back("WARNING: FV backend '" + fv_backend_ +
                                   "' took its mesh before the 2D router assigned the coupled "
                                   "junctions' ponding footprint; those junctions clamp at the "
                                   "rim instead of ponding on the surface. Use FV_BACKEND CPU for "
                                   "a 2D-coupled model.");
    }
}

void Router::initFv(SimulationContext& ctx) {
    fv_warnings_.clear();
    fv_errors_.clear();

    // FV_* keys are entered in project display units; convert to internal feet
    // here, the same treatment HEAD_TOLERANCE gets in the DYNWAVE arm above.
    const double ucf_len =
        ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
    fv_opts_ = ctx.options.fv;
    fv_opts_.cell_length = ctx.options.fv.cell_length / ucf_len;
    fv_opts_.slot_celerity = fv::slotCelerityInternal(ctx.options.fv.slot_celerity, ucf_len);
    fv_opts_.dispersion = ctx.options.fv.dispersion / (ucf_len * ucf_len);
    // Unsteady friction (issue #156): shared [OPTIONS] keys, dimensionless —
    // copied here so the solver keeps seeing only FvOptions.
    fv_opts_.unsteady_friction = ctx.options.unsteady_friction;
    fv_opts_.uf_k3 = ctx.options.uf_k3;

    // Options that are parsed and stored but reach nothing. Saying so at open
    // is the whole point: a model calibrated with FV_DISPERSION set would
    // otherwise run as if the value had been honoured.
    if (ctx.options.fv.dispersion != 0.0)
        fv_warnings_.push_back(format_warning(WARN_FV_OPTION_INERT, "FV_DISPERSION"));
    if (ctx.options.fv.scalar_scheme != fv::ScalarScheme::MUSCL)
        fv_warnings_.push_back(format_warning(WARN_FV_OPTION_INERT, "FV_SCALAR_SCHEME"));

    // Dynamic wave options that carry no meaning for an explicit solver. FV
    // takes one step rather than iterating, resolves transcritical flow
    // natively, and picks its own substep from the Courant limit.
    if (ctx.options.inertial_damping != 1)
        fv_warnings_.push_back(format_warning(WARN_DW_OPTION_UNDER_FV, "INERTIAL_DAMPING"));
    if (ctx.options.surcharge_method != 0)
        fv_warnings_.push_back(format_warning(WARN_DW_OPTION_UNDER_FV, "SURCHARGE_METHOD"));
    if (ctx.options.normal_flow_ltd != 2)
        fv_warnings_.push_back(format_warning(WARN_DW_OPTION_UNDER_FV, "NORMAL_FLOW_LIMITED"));

    const fv::MeshBuildReport rep = fv::buildNetworkMesh(ctx, fv_opts_, fv_mesh_);
    fv_warnings_.insert(fv_warnings_.end(), rep.warnings.begin(), rep.warnings.end());
    fv_errors_ = rep.errors;
    if (!rep.errors.empty())
        return;

    const int nc = fv_mesh_.n_cells();
    const int nn = fv_mesh_.n_nodes();
    fv_state_.resize(nc, nn, 0);

    // Virtual junctions have no [JUNCTIONS] InitDepth row, and the post-parse
    // seeding that interpolates one (issue #156 P1) is DYNWAVE-only by
    // measurement — so under FV a VJ is dry here, links.depth on a conduit
    // that ends at one has averaged in a zero, and a chain the mesh treats as
    // ONE run of cells starts with a hole at every splice. On the mixed-flow
    // study's e2 deck (initial level 0.073 m) the mid reach seeded at 0.001 m
    // and the bore reached the 9.9 m station 3.6x late (P6 finding F1).
    //
    // So interpolate a free surface for every conduit-degree-2 VJ between the
    // nearest NON-virtual nodes reached by walking its spliced chain in both
    // directions — the same walk, with the same at-least-one-wet-endpoint
    // rule, as PostParseResolver's DW seeding — and let the loop below read a
    // VJ end through that surface. A VJ becomes as transparent to the initial
    // condition as its spliced face is to the solution. CELL seeding only:
    // node state is untouched, so the P1 measurement that live VJ node
    // seeding destabilizes FV is not disturbed. Decks without VJs take the
    // any_vj early-out and are bitwise unaffected.
    std::vector<double> vj_eta; // per node; NaN = no surface seeded
    {
        const int n_nodes = ctx.n_nodes();
        const int n_links = ctx.n_links();
        bool any_vj = false;
        for (int n = 0; n < n_nodes && !any_vj; ++n)
            any_vj = ctx.nodes.is_virtual[static_cast<std::size_t>(n)] != 0;
        if (any_vj) {
            vj_eta.assign(static_cast<std::size_t>(n_nodes),
                          std::numeric_limits<double>::quiet_NaN());
            // Incident CONDUITS per virtual node (VJ splices are conduit-only
            // by validation; anything else is rejected by the mesh builder).
            std::vector<int> incA(static_cast<std::size_t>(n_nodes), -1);
            std::vector<int> incB(static_cast<std::size_t>(n_nodes), -1);
            std::vector<int> inc_n(static_cast<std::size_t>(n_nodes), 0);
            for (int j = 0; j < n_links; ++j) {
                const auto ujj = static_cast<std::size_t>(j);
                if (ctx.links.type[ujj] != LinkType::CONDUIT)
                    continue;
                for (int nd : {ctx.links.node1[ujj], ctx.links.node2[ujj]}) {
                    if (nd < 0 || nd >= n_nodes)
                        continue;
                    const auto und = static_cast<std::size_t>(nd);
                    if (ctx.nodes.is_virtual[und] == 0)
                        continue;
                    if (inc_n[und] == 0)
                        incA[und] = j;
                    else if (inc_n[und] == 1)
                        incB[und] = j;
                    ++inc_n[und];
                }
            }
            auto walk = [&](int start_node, int via_link, double& eta_out, double& dist_out,
                            bool& wet_out) -> bool {
                int node = start_node, link = via_link;
                double dist = 0.0;
                for (int guard = 0; guard <= n_links; ++guard) {
                    const auto ul = static_cast<std::size_t>(link);
                    const int cr = ctx.link_subtypes.conduit_row(link);
                    dist += (cr >= 0)
                                ? ctx.link_subtypes.conduits.length[static_cast<std::size_t>(cr)]
                                : 0.0;
                    const int other =
                        (ctx.links.node1[ul] == node) ? ctx.links.node2[ul] : ctx.links.node1[ul];
                    if (other < 0 || other >= n_nodes)
                        return false;
                    const auto uo = static_cast<std::size_t>(other);
                    if (ctx.nodes.is_virtual[uo] == 0) {
                        eta_out = ctx.nodes.invert_elev[uo] + ctx.nodes.depth[uo];
                        dist_out = dist;
                        wet_out = ctx.nodes.depth[uo] > 0.0;
                        return true;
                    }
                    if (inc_n[uo] != 2)
                        return false;
                    link = (incA[uo] == link) ? incB[uo] : incA[uo];
                    if (link < 0)
                        return false;
                    node = other;
                }
                return false; // cycle of VJs (rejected elsewhere)
            };
            for (int i = 0; i < n_nodes; ++i) {
                const auto ui = static_cast<std::size_t>(i);
                if (ctx.nodes.is_virtual[ui] == 0 || inc_n[ui] != 2)
                    continue;
                double eA = 0.0, dA = 0.0, eB = 0.0, dB = 0.0;
                bool wetA = false, wetB = false;
                const bool okA = walk(i, incA[ui], eA, dA, wetA);
                const bool okB = walk(i, incB[ui], eB, dB, wetB);
                // A dry node's surface is just its invert — interpolating
                // between two dry endpoints with differing inverts would
                // MANUFACTURE water on a dry deck. At least one wet endpoint,
                // exactly as the DW seeding requires.
                if (!(okA && wetA) && !(okB && wetB))
                    continue;
                if (okA && okB) {
                    const double d_sum = dA + dB;
                    vj_eta[ui] = (d_sum > 0.0) ? (eA * dB + eB * dA) / d_sum : 0.5 * (eA + eB);
                } else {
                    vj_eta[ui] = okA ? eA : eB;
                }
            }
        }
    }

    // Seed cell state from the model's initial condition. LinkData carries ONE
    // depth per conduit, and that depth is the average of the two end-node
    // DEPTHS — which are measured from different inverts. Laying it down as a
    // uniform depth is therefore only the right projection on a level bed; over
    // a sloping one a uniform depth IS a sloping free surface, which is not at
    // rest, and over a shoreline it is worse than that.
    //
    // On the SWASHES emerged lake-at-rest (a 0.1 m lake split by a bank rising
    // to 0.15 m) the ramp conduit averages the wet bank's 0.1 with the dry
    // crest's 0 and lays 0.05 over a mid-bed of 0.075: a surface at 0.125, i.e.
    // 25 mm of water perched on dry ground. It slumps, and because that pool has
    // no outlet the excess never leaves — the lake settles at 0.102747 m against
    // an analytic 0.1, which is (0.8 + 0.009 + 0.05 + 0.075)/9.09 to six
    // figures. The whole error, and it is an initial condition, not a scheme:
    // the pool it produces is flat and well balanced, just at the wrong height.
    //
    // So where one bank is DRY, project the free SURFACE instead: a dry node
    // reports depth 0 and therefore defines no surface at all, so there is
    // nothing to average — the wet end carries its surface across and each cell
    // takes the depth that leaves over its own bed.
    //
    // Only where one bank is dry. With both ends wet the link's depth is an
    // average of two real surfaces, and which projection is right depends on a
    // regime the deck does not state: an at-rest pool wants a level surface, a
    // channel at normal depth wants a uniform depth parallel to the bed, and a
    // pressurized main wants a linear HGL. Overriding that case is not a fix but
    // a different guess — measured, it starts a 30.09 cfs transient in a force
    // main whose steady flow is the 25 cfs being pumped in. So it is left alone.
    for (int r = 0; r < fv_mesh_.n_conduits(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int begin = fv_mesh_.conduit_cell_begin[ur];
        const int count = fv_mesh_.conduit_cell_count[ur];
        if (begin < 0)
            continue;
        const int j = fv_mesh_.conduit_link[ur];
        const auto uj = static_cast<std::size_t>(j);
        const fv::FvGeometry& g =
            fv_mesh_.geom[static_cast<std::size_t>(fv_mesh_.conduit_section[ur])];
        // areaOfDepth already returns the AGGREGATE section of all barrels, and
        // links.flow is the aggregate discharge, so neither is divided here.
        const double q = ctx.links.flow[uj];

        // Surface at each end, where that end has water to define one. A
        // virtual end carries the surface interpolated across its chain above.
        auto bank_eta = [&](int nd, double& eta) {
            if (nd < 0)
                return false;
            const auto und = static_cast<std::size_t>(nd);
            if (und < vj_eta.size() && ctx.nodes.is_virtual[und] != 0) {
                if (!std::isfinite(vj_eta[und]) || vj_eta[und] <= ctx.nodes.invert_elev[und])
                    return false;
                eta = vj_eta[und];
                return true;
            }
            if (ctx.nodes.depth[und] <= 0.0)
                return false;
            eta = ctx.nodes.invert_elev[und] + ctx.nodes.depth[und];
            return true;
        };
        double eta1 = 0.0, eta2 = 0.0;
        const bool wet1 = bank_eta(ctx.links.node1[uj], eta1);
        const bool wet2 = bank_eta(ctx.links.node2[uj], eta2);
        // ...and only across a BED STEP. Two depths measured from the same
        // invert average to something meaningful; two measured from different
        // inverts do not, and only the latter can perch water on a dry bank. On
        // a level conduit the average is not merely harmless but right: it is
        // the cell mean of a discontinuity, which is what a dam break puts
        // there. Overriding it moves Ritter's dam half a cell downstream and
        // costs 4 % of the L1 depth error (0.0522 -> 0.0544).
        const bool step = (fv_mesh_.cell_dzdx[static_cast<std::size_t>(begin)] != 0.0);
        const bool shoreline = (wet1 != wet2) && step;
        const double eta_wet = wet1 ? eta1 : eta2;

        // links.depth is the average of the two end-node depths, and a virtual
        // end contributed a zero to it. Rebuild the average through the
        // interpolated VJ surfaces so the projection is the one the deck's
        // real nodes define.
        double init_depth = ctx.links.depth[uj];
        {
            const int n1 = ctx.links.node1[uj];
            const int n2 = ctx.links.node2[uj];
            const bool v1 = n1 >= 0 && static_cast<std::size_t>(n1) < vj_eta.size() &&
                            ctx.nodes.is_virtual[static_cast<std::size_t>(n1)] != 0;
            const bool v2 = n2 >= 0 && static_cast<std::size_t>(n2) < vj_eta.size() &&
                            ctx.nodes.is_virtual[static_cast<std::size_t>(n2)] != 0;
            if ((v1 || v2) && n1 >= 0 && n2 >= 0) {
                auto end_depth = [&](int nd, bool v) {
                    const auto und = static_cast<std::size_t>(nd);
                    if (!v)
                        return ctx.nodes.depth[und];
                    return std::isfinite(vj_eta[und])
                               ? std::max(0.0, vj_eta[und] - ctx.nodes.invert_elev[und])
                               : 0.0;
                };
                init_depth = 0.5 * (end_depth(n1, v1) + end_depth(n2, v2));
            } else if (n1 >= 0 && n2 >= 0) {
                // links.depth is legacy initLinkDepths' average of the end-node
                // depths CLAMPED to the full depth, which is right for the
                // dynamic wave (its conduits carry depth, its nodes carry the
                // pressure) and wrong here: the cells ARE the pressure carriers,
                // so a conduit standing between two pressurized nodes was seeded
                // at the crown while its nodes stood on the slot line. Measured
                // on the mixed-flow study's Soares deck (a 45 m column at rest
                // behind a sealed dead end): the first node solve walked the
                // dead end 148 ft down to meet its crown-seeded cells, the
                // column fell to atmospheric pressure, and the reservoir drove a
                // 90 m water hammer through a pipe in which nothing should have
                // moved. Seed the slot depth from the uncapped end-node average
                // (the VJ branch above already does) — only when that average
                // is above the crown, so every free-surface seed is bit-for-bit
                // what it was.
                const double y1 = std::max(0.0, ctx.nodes.depth[static_cast<std::size_t>(n1)] -
                                                    ctx.links.offset1[uj]);
                const double y2 = std::max(0.0, ctx.nodes.depth[static_cast<std::size_t>(n2)] -
                                                    ctx.links.offset2[uj]);
                const double avg = 0.5 * (y1 + y2);
                if (avg > g.y_full && avg > init_depth)
                    init_depth = avg;
                // The same average is also floored at FUDGE (1e-4 ft), which
                // the dynamic wave carries harmlessly. Seeded into the cells it
                // is water: every dry conduit started 1e-4 ft deep, and on the
                // SWASHES Ritter deck that film sat at rest on the dry bed out
                // to the wall, so the front read 84 cells ahead of the analytic
                // one (#226). Seed the end-node average where only the floor
                // lifted it; the VJ branch above never applied the floor.
                else if (avg < constants::FUDGE && init_depth <= constants::FUDGE)
                    init_depth = avg;
            }
        }
        const double uniform = fv::kernels::areaOfDepth(g, init_depth);

        double vol = 0.0, a_len = 0.0, sum_len = 0.0, slot_vol = 0.0;
        for (int c = begin; c < begin + count; ++c) {
            const auto uc = static_cast<std::size_t>(c);
            double a_c = uniform;
            if (shoreline) {
                a_c = fv::kernels::areaOfDepth(g, std::max(0.0, eta_wet - fv_mesh_.cell_zb[uc]));
            }
            fv_state_.cell_a[uc] = a_c;
            // A cell the projection leaves dry carries no discharge either:
            // keeping q on it would divide by the area floor on the first
            // refresh and launch a velocity that was never in the model.
            fv_state_.cell_q[uc] = (a_c > fv::kernels::kDryArea) ? q : 0.0;

            const double dx = fv_mesh_.cell_dx[uc];
            sum_len += dx;
            a_len += a_c * dx;
            vol += a_c * dx;
            slot_vol += std::max(0.0, a_c - g.a_crown) * dx;
        }

        // Publish what was actually seeded, by the same reduction publishFv
        // uses. initMassBalance books the run's initial storage from
        // links.volume AFTER this returns, so without it the ledger opens on the
        // DW-shaped volume while the solver integrates the projected one, and
        // the difference is reported as water lost during the run: on the
        // emerged lake-at-rest that is the dry ramp cells, 688 ft^3 = 0.016
        // acre-feet, reported as a 17 % continuity error on a model where
        // nothing moves and nothing leaves.
        if (sum_len > 0.0) {
            ctx.links.volume[uj] = vol;
            ctx.links.slot_volume[uj] = slot_vol;
            // R0b: published depth truncated to y_full (see publishFv).
            ctx.links.depth[uj] = std::min(fv::kernels::depthOfArea(g, a_len / sum_len), g.y_full);
        }
    }
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        fv_state_.node_head[un] = ctx.nodes.invert_elev[un] + ctx.nodes.depth[un];
    }

    std::string fv_fallback, fv_device_notice;
    fv_solver_ = fv::makeNetworkSolver(fv_opts_, &fv_backend_, nc, ctx.options.num_threads,
                                       &fv_fallback, &fv_device_notice);
    // A requested device backend that could not be used is said here, not only on stderr: a GUI
    // or library caller never sees stderr and would read a CPU run as a device run.
    if (!fv_fallback.empty())
        fv_warnings_.push_back(
            format_warning(WARN_FV_OPTION_INERT, "FV_BACKEND",
                           "(" + fv_fallback + "; the CPU solver runs instead)"));
    // The run uses the device, but not the GPU device this process asked for (an advisory, code 0).
    if (!fv_device_notice.empty())
        fv_warnings_.push_back("FV backend '" + fv_backend_ + "': " + fv_device_notice);
    if (std::any_of(ctx.nodes.storage_area.begin(), ctx.nodes.storage_area.end(),
                    [](double area) { return area > 0.0; }) &&
        !dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get())) {
        throw std::runtime_error(
            "Junction StorageArea requires the CPU finite-volume backend; select FV_BACKEND CPU");
    }

    // A device backend integrates only what its marcher covers. Outside that
    // scope the request is dropped here, before it can change anything else.
    auto* fv_native = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    if (fv_native && fv_native->hasDeviceMarcher()) {
        std::string why;
        if (!fv::ExplicitFvSolver::deviceSupports(fv_opts_, fv_state_.n_species, &why)) {
            if (fv_backend_.rfind("metal", 0) == 0)
                throw std::runtime_error("Metal FV network does not support " + why);
            fv_native->attachDeviceMarcher(nullptr);
            fv_warnings_.push_back(
                format_warning(WARN_FV_OPTION_INERT, "FV backend '" + fv_backend_ + "'",
                               "(outside its scope: " + why + "; the CPU solver runs instead)"));
            fv_backend_ = "cpu (explicit finite volume)";
        }
    }

    // The per-substep refresh is a callback into HydStructures, which a device
    // backend cannot reach. Say so rather than letting the option go quiet.
    if (fv_opts_.structure_coupling == fv::StructureCoupling::SUBSTEP &&
        (!fv_native || fv_native->hasDeviceMarcher())) {
        fv_opts_.structure_coupling = fv::StructureCoupling::ROUTING_STEP;
        fv_warnings_.push_back(format_warning(
            WARN_FV_OPTION_INERT, "FV_STRUCTURE_COUPLING SUBSTEP on the '" + fv_backend_ +
                                      "' backend, which cannot call the structure equations; "
                                      "clamped to ROUTING_STEP"));
    }
    fv_solver_->initialize(fv_mesh_, fv_state_, fv_opts_);
    if (dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get()))
        for (int n = 0; n < nn; ++n)
            ctx.nodes.volume[n] =
                ctx.nodes.type[n] == NodeType::OUTFALL ? 0 : fv_state_.node_volume[n];

    if (openswmm::io::trace_env("OPENSWMM_FV_RECEIPT_TRACE") ||
        (!ctx.options.ignore_quality && ctx.options.quality_solver == QualitySolverKind::LEGACY &&
         (ctx.n_pollutants() > 0 || ctx.reactions.n_species() > 0 || ctx.options.water_age ||
          ctx.options.heat_transport)))
        if (auto* native = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get())) {
            native->trackAcceptedWater(true);
            native->requireConservativeNodeBalance(
                !ctx.options.ignore_quality &&
                ctx.options.quality_solver == QualitySolverKind::LEGACY &&
                (ctx.n_pollutants() > 0 || ctx.reactions.n_species() > 0 || ctx.options.water_age ||
                 ctx.options.heat_transport));
        }

    fv_lateral_.assign(static_cast<std::size_t>(nn), 0.0);
    fv_fixed_head_.assign(static_cast<std::size_t>(nn), std::numeric_limits<double>::quiet_NaN());
    fv_struct_flow_.assign(static_cast<std::size_t>(ctx.n_links()), 0.0);
    fv_cond_loss_.assign(static_cast<std::size_t>(fv_mesh_.n_conduits()), 0.0);
    fv_struct_int_.assign(static_cast<std::size_t>(ctx.n_links()), 0.0);
    fv_link_q_cap_.assign(static_cast<std::size_t>(ctx.n_links()), -1.0);
}

/**
 * @brief One FV routing step: assemble forcing, advance, publish.
 *
 * Structure equations are evaluated here, against the current node heads, and
 * under FV_STRUCTURE_COUPLING SUBSTEP (the default) re-evaluated at the top of
 * every substep through the forcing's refresh hook. That hook is a callback
 * into the engine, so it exists only on the CPU path: a device backend cannot
 * reach HydStructures and clamps to ROUTING_STEP.
 *
 * Control RULES are not re-evaluated — they run on the engine's own rule step
 * and are tuned for DW-scale cadence; only the head-dependent discharge of the
 * structures they set is refreshed.
 */
int Router::stepFv(SimulationContext& ctx, double dt,
                   dynwave::DWSolver::NonConduitFlowFunc non_conduit_fn) {
    if (!fv_solver_)
        return 0;
    // Self time: the forcing assembly and publishFv; the solver's phases are its own.
    perf::GatedTimer _pt(perf::sec_fv_router);
    fv_step_dt_ = dt;

    const int nn = ctx.n_nodes();
    const int nl = ctx.n_links();
    auto* native = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    bool has_withdrawals = false;
    auto user_rate = [&](std::size_t n) {
        double q = ctx.nodes.user_lat_flow[n];
        if (n < ctx.forcing.node_lat_inflow_mode.size()) {
            if (ctx.forcing.node_lat_inflow_mode[n] == ForcingMode::OVERRIDE)
                q = ctx.forcing.node_lat_inflow_value[n];
            else if (ctx.forcing.node_lat_inflow_mode[n] == ForcingMode::ADD)
                q += ctx.forcing.node_lat_inflow_value[n];
        }
        return q;
    };

    // Lateral inflows exactly as assembled by SWMMEngine::assembleLateralInflows.
    // A virtual junction may carry one too; the solver splits it into the two
    // cells adjoining its spliced face (ExplicitFvSolver::refreshStructFlows).
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        // Net of the node's own losses. `nodes.losses` carries storage
        // evaporation and Green-Ampt exfiltration, computed by the SHARED
        // Router::initNodeFlows — the dynamic-wave solver drains it by seeding
        // nodes.outflow with it, and publishFv reports it as outflow, but
        // nothing ever removed it from the FV node's water. The mass balance
        // was charged for water the solver still held, a continuity error
        // scaling with the number of storage units that lose.
        fv_lateral_[un] = ctx.nodes.lat_flow[un] - ctx.nodes.losses[un];
        if (native) {
            double withdrawal = 0;
            for (double q :
                 {ctx.nodes.ext_inflow[un], ctx.nodes.dwf_inflow[un], ctx.nodes.gw_inflow[un],
                  ctx.nodes.rdii_inflow[un], ctx.nodes.iface_inflow[un], user_rate(un)})
                withdrawal += std::max(0.0, -q);
            native->withdrawalRates()[un] = withdrawal;
            has_withdrawals |= withdrawal > 0;
            if (withdrawal > 0 && native->acceptedWater().face_forward.empty())
                native->trackAcceptedWater(true);
        }

        // Outfalls (and anything else the engine pins) are stage boundaries:
        // setAllOutfallDepths has already written the head for this step.
        fv_fixed_head_[un] = (ctx.nodes.type[un] == NodeType::OUTFALL)
                                 ? ctx.nodes.invert_elev[un] + ctx.nodes.depth[un]
                                 : std::numeric_limits<double>::quiet_NaN();
    }

    // Non-conduit structures, evaluated against the CURRENT node heads.
    //
    // DUMMY conduits are in the callback's list too (StructureSolver::
    // nc_indices_ matches mesh.struct_is_dummy), but the discharge it computes
    // for them is not usable here: its pass-through reads ctx.nodes.inflow,
    // which under FV holds only laterals and structure scatter until publishFv
    // writes the real boundary fluxes at end of step. So the flow it produces
    // is dropped by the CONDUIT test below and the solver derives its own from
    // the fluxes it is actually integrating (ExplicitFvSolver::
    // refreshDummyFlows). What the solver cannot see is the control setting and
    // the FLOW_LIMIT, so those are forwarded as a cap.
    auto evaluate_structures = [&]() {
        if (non_conduit_fn)
            non_conduit_fn(ctx, dt, 0);
        for (int j = 0; j < nl; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            fv_struct_flow_[uj] =
                (ctx.links.type[uj] == LinkType::CONDUIT) ? 0.0 : ctx.links.flow[uj];
            if (ctx.links.xsect_shape[uj] == XsectShape::DUMMY) {
                const double lim = ctx.links.q_limit[uj];
                fv_link_q_cap_[uj] =
                    (ctx.links.setting[uj] == 0.0) ? 0.0 : ((lim > 0.0) ? lim : -1.0);
            }
        }
    };
    // Spill first. The 2D surface took this 1D->2D spill during the co-advance
    // that just ended, sized against the pond the node held then
    // (ExplicitInertialSolver: spill <= volume - full_volume), and the engine
    // delivers it in this one step (assembleLateralInflows). Pay it out of the
    // node now, before the structures are evaluated and the faces drain it. As
    // a lateral it was paid last, after the pipes and weirs had spent the same
    // pond, and the bucket floor raised the shortfall from nothing: 278,295 m3
    // created on the coupled Bellinge 48 h run, 96 % at the CSO chamber
    // G70F62Y/G70F62X. A negative coupling inflow can also carry the 2D
    // aquifer's node exchange, which is not sized against stored water:
    // debitNode pays only what the node holds above its floor, and the rest
    // stays in the lateral, paid with the step's inflow as before.
    if (native && dt > 0.0) {
        for (int n = 0; n < nn; ++n) {
            const auto un = static_cast<std::size_t>(n);
            const double spill = -ctx.nodes.coupling_inflow[un] * dt;
            if (!(spill > 0.0) || ctx.nodes.type[un] == NodeType::OUTFALL ||
                fv_mesh_.node_kind[un] == fv::kNodeVirtual)
                continue;
            const double paid = native->debitNode(n, spill);
            fv_lateral_[un] += paid / dt;
            // The structures read the published state.
            ctx.nodes.head[un] = fv_state_.node_head[un];
            ctx.nodes.depth[un] =
                std::max(0.0, fv_state_.node_head[un] - ctx.nodes.invert_elev[un]);
            ctx.nodes.volume[un] = fv_state_.node_volume[un];
        }
    }

    std::fill(fv_struct_int_.begin(), fv_struct_int_.end(), 0.0);
    fv_struct_t_prev_ = 0.0;
    evaluate_structures();

    // Distributed conduit losses as a rate per unit length (ft²/s): the solver
    // subtracts them from the cell AREA, so the per-barrel volumetric rate has
    // to be divided by the conduit's meshed length.
    for (int r = 0; r < fv_mesh_.n_conduits(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const auto& CD = ctx.link_subtypes.conduits;
        const int begin = fv_mesh_.conduit_cell_begin[ur];
        if (begin < 0) {
            fv_cond_loss_[ur] = 0.0;
            continue;
        }
        // computeConduitLosses returns the rate for ONE barrel while the cell
        // carries the aggregate section, so the loss is charged for all of
        // them — which is also what the mass balance books
        // (SWMMEngine.cpp:3270, rate x barrels). Dividing by the count instead
        // made a two-barrel conduit shed a quarter of its seepage.
        const double rate = (CD.evap_loss_rate[ur] + CD.seep_loss_rate[ur]) *
                            static_cast<double>(std::max(1, CD.barrels[ur]));
        const double len = fv_mesh_.cell_dx[static_cast<std::size_t>(begin)] *
                           static_cast<double>(fv_mesh_.conduit_cell_count[ur]);
        fv_cond_loss_[ur] = (len > 0.0) ? rate / len : 0.0;
        if (native && rate != 0.0 && native->acceptedWater().face_forward.empty())
            native->trackAcceptedWater(true);
    }

    fv::FvStepForcing forcing;
    forcing.node_lateral = fv_lateral_.data();
    forcing.node_withdrawal =
        native && has_withdrawals ? native->withdrawalRates().data() : nullptr;
    forcing.node_fixed_head = fv_fixed_head_.data();
    forcing.node_source_max =
        ctx.surface_outfall_link_limit.empty() ? nullptr : ctx.surface_outfall_link_limit.data();
    forcing.structure_flow = fv_struct_flow_.data();
    forcing.link_q_cap = fv_link_q_cap_.data();
    forcing.conduit_loss = fv_cond_loss_.data();
    forcing.n_nodes = nn;
    forcing.n_links = nl;

    // Per-substep refresh (FV_STRUCTURE_COUPLING SUBSTEP). The structures read
    // ctx.nodes.head, which the solver has not published mid-advance, so the
    // hook publishes the heads it is holding, re-runs the SAME shared code the
    // dynamic wave solver calls — setAllOutfallDepths for the stage boundaries
    // and the non-conduit callback for the structures — and refills the two
    // forcing arrays in place.
    struct RefreshCtx {
        Router* self;
        SimulationContext* ctx;
        const std::function<void()>* eval;
    };
    std::function<void()> eval_fn = evaluate_structures;
    RefreshCtx rctx{this, &ctx, &eval_fn};
    if (fv_opts_.structure_coupling == fv::StructureCoupling::SUBSTEP) {
        forcing.refresh_user = &rctx;
        forcing.refresh = [](void* user, double t_elapsed) {
            auto* r = static_cast<RefreshCtx*>(user);
            r->self->refreshFvBoundaryFlows(*r->ctx, t_elapsed, *r->eval);
        };
        forcing.refresh_structures = [](void* user, double) {
            auto* r = static_cast<RefreshCtx*>(user);
            r->self->refreshFvStructureFlows(*r->ctx, *r->eval);
        };
    }

    std::vector<double> trace_start_cells, trace_start_nodes, trace_start_carry;
    auto* trace_native = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    const char* trace_path = openswmm::io::trace_env("OPENSWMM_FV_RECEIPT_TRACE");
    if (trace_path && trace_native) {
        trace_start_cells = fv_state_.cell_a;
        trace_start_nodes = fv_state_.node_volume;
        trace_start_carry = trace_native->node_continuity_carry();
    }
    fv::advanceNetworkChecked(*fv_solver_, 0.0, dt, forcing);
    if (trace_path && trace_native) {
        std::ofstream os(trace_path, std::ios::app);
        os << std::setprecision(17);
        const auto& water = trace_native->acceptedWater();
        for (int c = 0; c < fv_mesh_.n_cells(); ++c) {
            double net = water.cell_lateral[c] - water.cell_loss[c];
            for (int side = 0; side < 2; ++side) {
                int f = side ? fv_mesh_.cell_face1[c] : fv_mesh_.cell_face0[c];
                int owns = side ? fv_mesh_.cell_side1[c] : fv_mesh_.cell_side0[c];
                net += (owns ? 1. : -1.) * (water.face_forward[f] - water.face_reverse[f]);
            }
            const double oldv = trace_start_cells[c] * fv_mesh_.cell_dx[c];
            const double newv = fv_state_.cell_a[c] * fv_mesh_.cell_dx[c];
            os << ctx.current_time << ",cell," << c << ',' << oldv << ',' << newv << ',' << net
               << ',' << (newv - oldv - net) << ",0,0," << water.cell_lateral[c] << ','
               << water.cell_loss[c] << "\n";
        }
        for (int n = 0; n < fv_mesh_.n_nodes(); ++n) {
            double net = 0;
            for (int pp = fv_mesh_.node_face_ptr[n]; pp < fv_mesh_.node_face_ptr[n + 1]; ++pp) {
                int f = fv_mesh_.node_face_idx[pp];
                net +=
                    fv_mesh_.node_face_sign[pp] * (water.face_forward[f] - water.face_reverse[f]);
            }
            for (std::size_t s = 0; s < fv_mesh_.struct_link.size(); ++s) {
                double volume = water.structure_forward[s] - water.structure_reverse[s];
                if (fv_mesh_.struct_n1[s] == n)
                    net -= volume;
                if (fv_mesh_.struct_n2[s] == n)
                    net += volume;
            }
            net += fv_lateral_[n] * dt - trace_native->node_flood_volume()[n];
            const double oldv = trace_start_nodes[n], newv = fv_state_.node_volume[n];
            os << ctx.current_time << ",node," << n << ',' << oldv << ',' << newv << ',' << net
               << ',' << (newv - oldv - net) << ',' << trace_start_carry[n] << ','
               << trace_native->node_continuity_carry()[n] << ',' << fv_lateral_[n] * dt << ','
               << water.node_deficit[n] << "\n";
        }
    }

    if (native && has_withdrawals && dt > 0) {
        std::vector<double> refused = native->unmetWithdrawalVolumes();
        // Virtual/direct-cell sources own their unavailable extraction at
        // the source port. Gross face directions never cancel this refund.
        const auto& water = native->acceptedWater();
        if (!water.face_forward.empty()) {
            std::vector<double> source_port(ctx.n_nodes(), 0.0);
            for (int f = 0; f < fv_mesh_.n_faces(); ++f) {
                int n = fv_mesh_.face_node[f];
                if (n < 0)
                    n = fv_mesh_.face_vj_node[f];
                if (n >= 0)
                    source_port[n] += water.face_lateral_left[f] + water.face_lateral_right[f];
            }
            // A negative source-port receipt means some portion of the
            // window was delivered through cells. Its magnitude cannot exceed
            // that window's requested net removal. A full-window cell
            // diversion leaves no node-side unmet amount.
            for (int n = 0; n < ctx.n_nodes(); ++n)
                if (fv_mesh_.node_kind[n] == fv::kNodeVirtual && fv_lateral_[n] < 0)
                    refused[n] += std::max(0.0, -fv_lateral_[n] * dt + source_port[n]);
        }
        for (int n = 0; n < ctx.n_nodes(); ++n) {
            const auto un = static_cast<std::size_t>(n);
            const double requested = native->withdrawalRates()[un];
            const double refund = std::min(requested, std::max(0.0, refused[un] / dt));
            const double fraction = requested > 0 ? refund / requested : 0;
            const double accepted_user = std::max(0.0, -user_rate(un)) * (1 - fraction);
            ctx.mass_balance.step_ext_withdrawal += accepted_user;
            native->withdrawalRates()[un] = std::max(0.0, requested - refund);
            if (refund <= 0)
                continue;
            auto reduce = [&](double& q, double& category, double sign) {
                if (q >= 0)
                    return;
                const double accepted_refund = -q * fraction;
                q += accepted_refund;
                category += sign * accepted_refund;
            };
            reduce(ctx.nodes.ext_inflow[un], ctx.mass_balance.step_ext_withdrawal, -1);
            reduce(ctx.nodes.dwf_inflow[un], ctx.mass_balance.step_dw_inflow, 1);
            reduce(ctx.nodes.gw_inflow[un], ctx.mass_balance.step_gw_inflow, 1);
            reduce(ctx.nodes.rdii_inflow[un], ctx.mass_balance.step_rdii_inflow, 1);
            reduce(ctx.nodes.iface_inflow[un], ctx.mass_balance.step_ext_inflow, 1);
            // Runtime forcing is persistent requested input; never overwrite it.
            ctx.nodes.lat_flow[un] += refund;
        }
    }
    if (native && dt > 0 && !native->acceptedWater().face_forward.empty()) {
        auto& cd = ctx.link_subtypes.conduits;
        const auto& accepted = native->acceptedWater();
        for (int row = 0; row < fv_mesh_.n_conduits(); ++row) {
            int begin = fv_mesh_.conduit_cell_begin[row], count = fv_mesh_.conduit_cell_count[row];
            if (begin < 0 || count <= 0)
                continue;
            const double requested = (cd.seep_loss_rate[row] + cd.evap_loss_rate[row]) *
                                     std::max(1, cd.barrels[row]) * dt;
            double actual = 0;
            for (int c = begin; c < begin + count; ++c)
                actual += accepted.cell_loss[c];
            if (requested != 0) {
                const double ratio = actual / requested;
                cd.seep_loss_rate[row] *= ratio;
                cd.evap_loss_rate[row] *= ratio;
            }
        }
    }
    publishFv(ctx, dt);
    return static_cast<int>(fv_solver_->last_num_steps());
}

// ============================================================================
// accumulateStructureFlows — time-weighted structure discharge
// ============================================================================

void Router::accumulateStructureFlows(const SimulationContext& ctx, double t_now) {
    const double span = t_now - fv_struct_t_prev_;
    if (span <= 0.0)
        return;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] == LinkType::CONDUIT)
            continue;
        fv_struct_int_[uj] += fv_struct_flow_[uj] * span;
    }
    fv_struct_t_prev_ = t_now;
}

// ============================================================================
// refreshFvBoundaryFlows — mid-advance re-evaluation of head-dependent forcing
// ============================================================================

void Router::refreshFvBoundaryFlows(SimulationContext& ctx, double t_elapsed,
                                    const std::function<void()>& eval_structures) {
    auto* impl = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    if (!impl)
        return;

    // Bank the discharge that has been in force since the last refresh, before
    // replacing it. The solver applied exactly this over exactly this span.
    accumulateStructureFlows(ctx, t_elapsed);

    // Publish the heads the solver is holding so the structure equations and
    // the outfall stage relations see the state they are being asked about.
    // Depth and head only — this is not publishFv: flows, volumes and the node
    // ledger belong to the end of the step.
    const int nn = ctx.n_nodes();
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (fv_mesh_.node_kind[un] == fv::kNodeVirtual)
            continue;
        const double depth = fv_state_.node_head[un] - fv_mesh_.node_invert[un];
        ctx.nodes.depth[un] = std::max(0.0, depth);
        ctx.nodes.head[un] = fv_state_.node_head[un];
    }

    // Street inlets re-solve their exchange against the heads just published
    // (#32); the change in each node's lateral flow carries into the solver's
    // lateral forcing, which refreshStructFlows re-diverts for the new cycle.
    if (fv_lateral_refresh_ && fv_step_dt_ > 0.0) {
        fv_lat_before_.assign(ctx.nodes.lat_flow.begin(), ctx.nodes.lat_flow.end());
        fv_lateral_refresh_(ctx, fv_step_dt_, t_elapsed);
        for (int n = 0; n < nn; ++n) {
            const auto un = static_cast<std::size_t>(n);
            fv_lateral_[un] += ctx.nodes.lat_flow[un] - fv_lat_before_[un];
        }
    }

    // Stage boundaries first — a FREE or NORMAL outfall's depth is a function
    // of the conduit that feeds it, so it moves within the step exactly as the
    // structures do. A TIDAL / TIMESERIES stage is read at the substep's own
    // instant (start of step + t_elapsed).
    outfall::setAllOutfallDepths(ctx, t_elapsed);
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (ctx.nodes.type[un] != NodeType::OUTFALL)
            continue;
        fv_fixed_head_[un] = ctx.nodes.invert_elev[un] + ctx.nodes.depth[un];
    }

    eval_structures();
}

bool Router::fvJunctionHoldsWater(int node) const noexcept {
    const auto* impl = dynamic_cast<const fv::ExplicitFvSolver*>(fv_solver_.get());
    if (!impl)
        return false;
    const auto un = static_cast<std::size_t>(node);
    return un < impl->node_algebraic().size() && fv_mesh_.node_kind[un] == fv::kNodeJunction &&
           !impl->node_algebraic()[un];
}

double Router::fvPondBase(int node) const noexcept {
    const auto* impl = dynamic_cast<const fv::ExplicitFvSolver*>(fv_solver_.get());
    if (model_ != RouteModel::FV || !impl || node < 0 || node >= fv_mesh_.n_nodes())
        return 0.0;
    return impl->nodePondBase(node);
}

bool Router::fvNative() const noexcept {
    // The model check: a handle reopened on a DW deck keeps the old FV solver.
    return model_ == RouteModel::FV &&
           dynamic_cast<const fv::ExplicitFvSolver*>(fv_solver_.get()) != nullptr;
}

std::string fvDeviceStepCauses(const SimulationContext& ctx) {
    const auto& opt = ctx.options;
    bool evaporation = opt.evap_type >= 2; // TIMESERIES, TEMPERATURE or FILE
    for (int m = 0; m < 12; ++m)
        evaporation = evaporation || opt.evap_values[m] > 0.0 || ctx.adjust_evap[m] > 0.0;
    bool open_conduit = false;
    bool seepage = false;
    const auto& CD = ctx.link_subtypes.conduits;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT)
            continue;
        // This runs on an opened model, before initialize() fills xsect_batch_shape (0, DUMMY,
        // an open shape): a link without a compiled section answers by its authored shape.
        open_conduit =
            open_conduit || (ctx.links.xsect_cheb_idx[uj] >= 0
                                 ? link::isOpenSection(ctx.links, uj, ctx.cheb_sections)
                                 : xsect::isOpen(link::translateShape(ctx.links.xsect_shape[uj])));
        const int cr = ctx.link_subtypes.conduit_row(j);
        seepage = seepage || (cr >= 0 && static_cast<std::size_t>(cr) < CD.seep_rate.size() &&
                              CD.seep_rate[static_cast<std::size_t>(cr)] > 0.0);
    }
    std::string causes;
    auto add = [&causes](const char* cause) {
        if (!causes.empty())
            causes += "; ";
        causes += cause;
    };
    if (evaporation && open_conduit)
        add("conduit evaporation");
    if (seepage)
        add("conduit seepage");
    if (opt.rpt_link_steps)
        add("the LINK_STEPS report");
    return causes;
}

std::string Router::fvDeviceFallbackSummary() const {
    const auto* native = model_ == RouteModel::FV
                             ? dynamic_cast<const fv::ExplicitFvSolver*>(fv_solver_.get())
                             : nullptr;
    if (!native || !native->hasDeviceMarcher() || !native->deviceFallbackReason())
        return {};
    const long total = native->deviceAdvances() + native->deviceFallbacks();
    return format_warning(
        WARN_FV_OPTION_INERT, "FV backend '" + fv_backend_ + "'",
        "(" + std::to_string(native->deviceFallbacks()) + " of " + std::to_string(total) +
            " routing steps ran on the CPU loop: " + native->deviceFallbackReason() + ")");
}

bool Router::fvNodeKeepsOverflow(int node) const noexcept {
    if (!fvNative() || node < 0 || node >= fv_mesh_.n_nodes())
        return false;
    return fv_mesh_.node_can_pond[static_cast<std::size_t>(node)] != 0;
}

double Router::inletNodeStorageArea(int node) const {
    if (fvNative() && node >= 0 && node < fv_mesh_.n_nodes()) {
        const auto un = static_cast<std::size_t>(node);
        double area = fv_mesh_.node_area[un];
        for (int p = fv_mesh_.node_face_ptr[un]; p < fv_mesh_.node_face_ptr[un + 1]; ++p) {
            const auto uf =
                static_cast<std::size_t>(fv_mesh_.node_face_idx[static_cast<std::size_t>(p)]);
            const int c = (fv_mesh_.face_cl[uf] >= 0) ? fv_mesh_.face_cl[uf] : fv_mesh_.face_cr[uf];
            if (c < 0)
                continue;
            const auto uc = static_cast<std::size_t>(c);
            const fv::FvGeometry& g =
                fv_mesh_.geom[static_cast<std::size_t>(fv_mesh_.cell_geom[uc])];
            area += 0.5 * fv_mesh_.cell_dx[uc] * fv::kernels::widthOfDepth(g, fv_state_.cell_h[uc]);
        }
        return std::max(area, constants::MIN_SURFAREA);
    }
    if (model_ == RouteModel::DYNWAVE && node >= 0)
        return dw_solver_.nodeSurfArea(node);
    return constants::MIN_SURFAREA;
}

void Router::refreshFvStructureFlows(SimulationContext& ctx,
                                     const std::function<void()>& eval_structures) {
    if (!dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get()))
        return;
    for (std::size_t s = 0; s < fv_mesh_.struct_link.size(); ++s) {
        for (const int n : {fv_mesh_.struct_n1[s], fv_mesh_.struct_n2[s]}) {
            const auto un = static_cast<std::size_t>(n);
            if (fv_mesh_.node_kind[un] == fv::kNodeVirtual)
                continue;
            ctx.nodes.depth[un] = std::max(0.0, fv_state_.node_head[un] - fv_mesh_.node_invert[un]);
            ctx.nodes.head[un] = fv_state_.node_head[un];
        }
    }
    eval_structures();
}

/**
 * @brief Map cell/node state back onto the per-link and per-node reporting
 *        contracts (plan §4.3).
 *
 * Link flow is the length-weighted MEAN over the routing step, not an
 * end-of-step snapshot: a routing step can span hundreds of substeps and the
 * snapshot aliases badly against them. Depth and volume are instantaneous,
 * matching what DW reports.
 */
void Router::publishFv(SimulationContext& ctx, double dt) {
    auto* impl = dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get());
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    // Plan N3: a device marcher that kept the cells on the device formed the per-row sums there,
    // in this loop's order and arithmetic. OPENSWMM_FV_PUBLISH_CHECK=1 (test switch) pulls the
    // cells as well and reports the rows whose host sums differ from the packet's.
    const auto* packet = impl ? impl->publishPacket() : nullptr;
    static const bool check_packet = std::getenv("OPENSWMM_FV_PUBLISH_CHECK") != nullptr;
    const fv::ExplicitFvSolver::PublishPacket checked =
        (packet && check_packet) ? *packet : fv::ExplicitFvSolver::PublishPacket{};
    if (packet && check_packet) {
        impl->ensureHostCells();
        packet = nullptr; // the host loop below runs; the comparison follows per row
    }

    // ---- links ------------------------------------------------------------
    for (int r = 0; r < fv_mesh_.n_conduits(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int begin = fv_mesh_.conduit_cell_begin[ur];
        const int count = fv_mesh_.conduit_cell_count[ur];
        if (begin < 0 || count <= 0)
            continue;
        const int j = fv_mesh_.conduit_link[ur];
        const auto uj = static_cast<std::size_t>(j);
        const fv::FvGeometry& g =
            fv_mesh_.geom[static_cast<std::size_t>(fv_mesh_.conduit_section[ur])];
        // Cell area and discharge are ALREADY the aggregate of all barrels
        // (FvGeometry::barrel_scale), so nothing here is scaled by the count.
        double sum_len = 0.0, q_len = 0.0, a_len = 0.0, vol = 0.0;
        double slot_vol = 0.0;
        if (packet) {
            sum_len = packet->sum_len[ur];
            q_len = packet->q_len[ur];
            a_len = packet->a_len[ur];
            vol = a_len; // the same sum
            slot_vol = packet->slot_vol[ur];
        } else {
            for (int c = begin; c < begin + count; ++c) {
                const auto uc = static_cast<std::size_t>(c);
                const double dx = fv_mesh_.cell_dx[uc];
                const double q =
                    (impl && dt > 0.0) ? impl->cell_flow_integral()[uc] / dt : fv_state_.cell_q[uc];
                sum_len += dx;
                q_len += q * dx;
                a_len += fv_state_.cell_a[uc] * dx;
                vol += fv_state_.cell_a[uc] * dx;
                // Slot share of the cell's storage: area above a_crown is water
                // standing in the Preissmann slot (the crown-band taper's tiny
                // content lives inside a_crown and is deliberately not counted).
                slot_vol += std::max(0.0, fv_state_.cell_a[uc] - g.a_crown) * dx;
            }
        }
        if (check_packet && !checked.sum_len.empty()) {
            const double pk[4] = {checked.sum_len[ur], checked.q_len[ur], checked.a_len[ur],
                                  checked.slot_vol[ur]};
            const double host[4] = {sum_len, q_len, a_len, slot_vol};
            const char* names[4] = {"sum_len", "q_len", "a_len", "slot_vol"};
            for (int i = 0; i < 4; ++i)
                if (std::memcmp(&pk[i], &host[i], sizeof(double)) != 0)
                    std::fprintf(stderr,
                                 "[openswmm FV] publish packet differs: row %d link %d %s host "
                                 "%.17g packet %.17g\n",
                                 r, j, names[i], host[i], pk[i]);
        }
        const double q_mean = (sum_len > 0.0) ? q_len / sum_len : 0.0;
        const double a_mean = (sum_len > 0.0) ? a_len / sum_len : 0.0;

        ctx.links.flow[uj] = q_mean;
        // Slot program R0b: the PUBLISHED depth is a water depth, truncated
        // to the pipe's true max height — matching the dynamic-wave
        // convention (DynamicWave.cpp links.depth = min(depth_mid, yf)).
        // Above the crown the piezometric surplus lives in node heads and
        // links.slot_volume; the .out depth column stops doubling as a head
        // channel, and stat_max_filling reads ≤ 1 like legacy. The clamp is
        // publish-only: every internal use of the mean state works from
        // a_mean, and widthOfDepth(y_full) == widthOfDepth(piezo) == t_slot,
        // so the derived hyd-depth/Froude below are unchanged.
        ctx.links.depth[uj] = std::min(fv::kernels::depthOfArea(g, a_mean), g.y_full);
        // Inlet control was applied inside the solver, at the culvert's
        // upstream face; only the report flag comes back out here.
        if (impl) {
            const int cr = ctx.link_subtypes.conduit_row(j);
            if (cr >= 0)
                ctx.link_subtypes.conduits.inlet_control[static_cast<std::size_t>(cr)] =
                    impl->inlet_control()[ur];
        }
        ctx.links.volume[uj] = vol;
        ctx.links.slot_volume[uj] = slot_vol;
        // Conveyance velocity: above the crown the conserved area carries
        // Preissmann-slot content that conveys no momentum, so Q/a_mean is
        // slot-diluted — the same rationale as the implicit face law
        // (PressurizedHeadSolver). Open sections have no slot; their area
        // above y_full is genuine conveyance and stays uncapped.
        const double a_conv = (!g.is_open && a_mean > g.a_crown) ? g.a_crown : a_mean;
        const double v = (a_conv > 0.0) ? q_mean / a_conv : 0.0;
        const double hyd_depth = (fv::kernels::widthOfDepth(g, ctx.links.depth[uj]) > 0.0)
                                     ? a_conv / fv::kernels::widthOfDepth(g, ctx.links.depth[uj])
                                     : 0.0;
        ctx.links.froude[uj] = (hyd_depth > 0.0) ? hydkernels::froudeNumber(v, hyd_depth) : 0.0;

        // Flow class and the end-full flags. Neither was ever written under FV,
        // so the Flow Classification Summary read 100 % dry on every model and
        // the Conduit Surcharge Summary was permanently empty — both plausible
        // and both wrong.
        //
        // The classes FV can honestly report are the dry ones and the
        // sub/supercritical split, read from the cells themselves. UP_CRITICAL
        // and DN_CRITICAL are DW's END-CONDITION patches: FV imposes no
        // critical-depth boundary because the Riemann solver resolves the
        // transition natively, so those columns stay zero — that is the scheme
        // reporting what it does, not a gap.
        const auto uc_first = static_cast<std::size_t>(begin);
        const auto uc_last = static_cast<std::size_t>(begin + count - 1);
        const bool up_dry = fv_state_.cell_h[uc_first] <= fv::kernels::kDryDepth;
        const bool dn_dry = fv_state_.cell_h[uc_last] <= fv::kernels::kDryDepth;
        FlowClass fc;
        if (up_dry && dn_dry)
            fc = FlowClass::DRY;
        else if (up_dry)
            fc = FlowClass::UP_DRY;
        else if (dn_dry)
            fc = FlowClass::DN_DRY;
        else
            fc = (ctx.links.froude[uj] > 1.0) ? FlowClass::SUPERCRITICAL : FlowClass::SUBCRITICAL;
        ctx.links.flow_class[uj] = fc;

        const int cr_fs = ctx.link_subtypes.conduit_row(j);
        if (cr_fs >= 0) {
            const double yf = g.y_full;
            const int8_t fs = static_cast<int8_t>(((fv_state_.cell_h[uc_first] >= yf) ? 1 : 0) |
                                                  ((fv_state_.cell_h[uc_last] >= yf) ? 2 : 0));
            ctx.link_subtypes.conduits.full_state[static_cast<std::size_t>(cr_fs)] = fs;
        }
    }

    // ---- nodes ------------------------------------------------------------
    for (int n = 0; n < ctx.n_nodes(); ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (fv_mesh_.node_kind[un] == fv::kNodeVirtual) {
            // A virtual junction has no volume of its own — its faces became
            // interior faces. Report the shared face state so the node still
            // has a sensible head in the .out file.
            continue;
        }
        double head = fv_state_.node_head[un];
        // Storage-less clean junctions, ANY degree: publish the
        // face-consistent stage — the same reconstruction the
        // virtual-junction loop below uses — instead of the solver's own
        // head, which sits ~S0·dx/2 above the face stage on steep COARSE
        // chains and steps against the VJ rule in the plotted HGL
        // (mechanism B).
        //
        // Originally this covered degree-2 pass-through junctions only,
        // because that is the set the SOLVER splices. Measured on Example1
        // under FLOW_ROUTING FV, that left two thirds of nodes publishing the
        // raw head and standing up to 0.91 ft above their own adjacent cell
        // at FV_MIN_CELLS 1 — falling ~first-order under refinement, so a
        // datum term, not physics. Nodes inside the set never exceeded
        // 0.0002 ft at any refinement, and the excess survives on nodes with
        // NO lateral inflow, which rules out "head needed to drive the
        // inflow out". See tests/manual/fv_node_stage/RESULTS.md.
        //
        // Culvert-inlet and flap-gate faces are excluded: those node heads
        // are genuine headwaters that must not be reconstructed away. So are
        // nodes carrying a structure flow or an unbled carry.
        //
        // REPORTING only, on purpose: changing the solver-internal head
        // instead destabilized the lake-at-rest diameter-change case through
        // the LTS-hold ghost channel (70 cfs standing oscillation from a
        // 0.007 cfs residual).
        // A dry cell's vote is bare ground, so only wet neighbours vote; the
        // all-dry case keeps the solver's lowest-adjacent-bed contract.
        if (impl && un < impl->node_publish_stage().size() && impl->node_publish_stage()[un]) {
            const int b0 = fv_mesh_.node_face_ptr[un];
            const int e0 = fv_mesh_.node_face_ptr[un + 1];
            double eta = -1.0e30;
            bool wet = false;
            for (int p = b0; p < e0; ++p) {
                const auto uf =
                    static_cast<std::size_t>(fv_mesh_.node_face_idx[static_cast<std::size_t>(p)]);
                const int c =
                    (fv_mesh_.face_cl[uf] >= 0) ? fv_mesh_.face_cl[uf] : fv_mesh_.face_cr[uf];
                if (c < 0)
                    continue;
                const auto uc = static_cast<std::size_t>(c);
                if (fv_state_.cell_h[uc] <= fv::kernels::kDryDepth)
                    continue;
                // A face perched ABOVE the node's own water surface is
                // discharging as a free overfall (manual §8.6, ghost state
                // 8-28: "a node standing below the face invert presents a dry
                // ghost"). Its stage describes the pipe, not the node, and
                // letting it vote reads the pipe's OFFSET as node depth --
                // measured on Example1's J11, where conduit C2 enters 4 ft
                // above the invert and an unguarded vote drove the reported
                // average depth from 0.28 ft to 4.11 ft. The solver head is
                // used only as the submergence THRESHOLD here, never as the
                // published value, so its datum bias cannot leak back in.
                if (fv_mesh_.face_zb[uf] > head)
                    continue;
                eta = std::max(eta, std::min(fv_mesh_.cell_zb[uc], fv_mesh_.face_zb[uf]) +
                                        fv_state_.cell_h[uc]);
                wet = true;
            }
            if (wet)
                head = eta;
        }
        const double depth = head - fv_mesh_.node_invert[un];
        ctx.nodes.depth[un] = std::max(0.0, depth);
        ctx.nodes.head[un] = head;
        // Volume through the ENGINE's own storage relation, not the solver's
        // flattened table, so the reported mass balance stays on one authority.
        //
        // ABOVE THE RIM that relation stops describing the node, and DW writes
        // the volume directly there rather than deriving it from depth
        // (getFloodedDepth). FV must do the same or the mass balance misreads
        // the node: the flooding term is only booked while volume <=
        // full_volume, so a surcharged junction whose linear getVolume kept
        // climbing had its flooding silently dropped, and a ponded junction
        // whose retained water was reported as MIN_SURFAREA x depth lost the
        // pond from Final Stored Volume. Both showed up as tens of percent of
        // routing continuity error.
        const double full_d = fv_mesh_.node_full_depth[un];
        if (full_d > 0.0 && ctx.nodes.depth[un] > full_d) {
            ctx.nodes.volume[un] = fv_mesh_.node_can_pond[un] ? std::max(fv_state_.node_volume[un],
                                                                         ctx.nodes.full_volume[un])
                                                              : ctx.nodes.full_volume[un];
        } else {
            ctx.nodes.volume[un] = node::getVolume(ctx.nodes, n, ctx.nodes.depth[un], &ctx.tables,
                                                   us, &ctx.node_subtypes);
        }
        // Head may be a reconstructed diagnostic at an algebraic junction;
        // its bucket must not be reconstructed into conserved water/quality.
        if (impl)
            ctx.nodes.volume[un] =
                ctx.nodes.type[un] == NodeType::OUTFALL ? 0 : fv_state_.node_volume[un];
        if (impl && dt > 0.0)
            ctx.nodes.overflow[un] = impl->node_flood_volume()[un] / dt;

        // SWMM's node ledger keeps inflow and outflow as separate MAGNITUDES,
        // not a net figure — the mass balance books an outfall's system
        // discharge from `inflow` alone (SWMMEngine's node_getSystemOutflow
        // port), so publishing only the net would make every outfall discharge
        // vanish and drive routing continuity to ~100 %.
        //
        // The magnitudes come from the solver's accumulated BOUNDARY FLUXES,
        // not from the published mean link flow: the face flux at the node is
        // the water that actually crossed into it, which is what continuity
        // has to balance.
        if (impl && dt > 0.0) {
            const double lat = ctx.nodes.lat_flow[un];
            ctx.nodes.inflow[un] = impl->node_inflow_volume()[un] / dt + ((lat > 0.0) ? lat : 0.0);
            ctx.nodes.outflow[un] = impl->node_outflow_volume()[un] / dt +
                                    ((lat < 0.0) ? -lat : 0.0) + ctx.nodes.losses[un];
            // A lateral the solver credits straight into the incident cells
            // (pass-through junction) is booked into node_out_ by the solver
            // per substep (bookDivertedLateral), so the split above already
            // carries it.
        }
    }

    // Structure discharge is the routing-step MEAN, for the same reason link
    // flow is: under per-substep coupling the discharge moves within the step,
    // and the solver applied that whole trajectory. Publishing the last
    // substep's sample instead reported a number the mass balance never saw —
    // and it aliased badly, a weir peaking at 12.1 / 14.3 / 7.4 cfs as the mesh
    // refined while the pump and orifice converged smoothly.
    if (dt > 0.0) {
        const_cast<Router*>(this)->accumulateStructureFlows(ctx, dt);
        for (int j = 0; j < ctx.n_links(); ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (ctx.links.type[uj] == LinkType::CONDUIT)
                continue;
            ctx.links.flow[uj] = fv_struct_int_[uj] / dt;
        }
        // The CPU solver pays a structure only what its donor holds and
        // refreshes it inside LTS macro cycles, which the integral above cannot
        // see and a rejected cycle would leave it holding; report the water it
        // moved (ExplicitFvSolver::limitStructureFlows).
        if (impl) {
            const auto& applied = impl->structure_applied_volume();
            for (std::size_t s = 0; s < applied.size(); ++s) {
                if (fv_mesh_.struct_is_dummy.empty() || !fv_mesh_.struct_is_dummy[s])
                    ctx.links.flow[static_cast<std::size_t>(fv_mesh_.struct_link[s])] =
                        applied[s] / dt;
            }
        }
    }

    // DUMMY links carry no section, so publishFv's conduit loop skipped them
    // (their mesh row is unmeshed). Their discharge is the solver's own
    // pass-through integral, published as the step mean for the same reason
    // structure flow is. Depth and volume are zero by definition — legacy
    // link_getYnorm returns 0 for a DUMMY xsect (link.c:798) — and have to be
    // written rather than left at whatever the previous step held.
    if (impl && dt > 0.0) {
        const auto& dvol = impl->dummy_volume();
        for (std::size_t s = 0; s < fv_mesh_.struct_link.size(); ++s) {
            if (fv_mesh_.struct_is_dummy.empty() || !fv_mesh_.struct_is_dummy[s])
                continue;
            const auto uj = static_cast<std::size_t>(fv_mesh_.struct_link[s]);
            ctx.links.flow[uj] = dvol[s] / dt;
            ctx.links.depth[uj] = 0.0;
            ctx.links.volume[uj] = 0.0;
        }
    }

    // Non-conduit structures move water between node ledgers exactly as they do
    // under DW (DynamicWave.cpp:2723-2727): positive flow leaves node1 and
    // arrives at node2. DUMMY links are included — the pass-through really did
    // take water out of the upstream node and put it in the downstream one, and
    // omitting it leaves the mass balance charging an outfall for water that
    // never reached it.
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] == LinkType::CONDUIT &&
            ctx.links.xsect_shape[uj] != XsectShape::DUMMY)
            continue;
        const int n1 = ctx.links.node1[uj];
        const int n2 = ctx.links.node2[uj];
        if (n1 < 0 || n2 < 0)
            continue;
        const double q = ctx.links.flow[uj];
        const auto u1 = static_cast<std::size_t>(n1);
        const auto u2 = static_cast<std::size_t>(n2);
        if (q > 0.0) {
            ctx.nodes.outflow[u1] += q;
            ctx.nodes.inflow[u2] += q;
        } else {
            ctx.nodes.inflow[u1] -= q;
            ctx.nodes.outflow[u2] -= q;
        }
    }

    // Virtual junctions take the head at their spliced face, reconstructed
    // from BOTH adjacent cells. The face→node association comes from the mesh
    // (face_vj_node, recorded at build); re-deriving it by matching inverts
    // collided whenever two virtual junctions shared a bit-identical invert,
    // leaving the loser permanently unreported (depth 0 for the whole run).
    //
    // Each cell's WSE extrapolated to the face is bracketed by its two
    // first-order models: flat water surface (cell_zb + h — exact when the
    // reach is ponded or pressurized) and uniform depth along the bed
    // (face_zb + h — exact in steep shallow flow, where the flat-surface
    // form from the downhill cell reads below the invert and used to clamp
    // the reported depth to zero). Taking the per-cell MIN of the bracket and
    // the MAX across the two cells reproduces the correct head in all three
    // regimes: the uphill cell's uniform-depth vote carries shallow flow, the
    // downhill cell's flat-surface vote carries ponding and surcharge.
    for (int f = 0; f < fv_mesh_.n_faces(); ++f) {
        const auto uf = static_cast<std::size_t>(f);
        if (!fv_mesh_.face_virtual[uf])
            continue;
        const int n = fv_mesh_.face_vj_node[uf];
        if (n < 0)
            continue;
        const auto un = static_cast<std::size_t>(n);
        const double zf = fv_mesh_.face_zb[uf];
        // TPA (issue #156): a FLAGGED side carries a signed piezometric
        // level cell_zb + cell_h with no zf floor — the station VJ is
        // exactly where E3's sub-atmospheric trace is measured. Unflagged
        // sides keep the legacy wetting convention bit-for-bit.
        double eta = zf; // both sides dry ⇒ dry node
        bool any_tpa = false;
        double eta_tpa = 0.0;
        for (const int c : {fv_mesh_.face_cl[uf], fv_mesh_.face_cr[uf]}) {
            if (c < 0)
                continue;
            const auto uc = static_cast<std::size_t>(c);
            if (!fv_state_.cell_tpa.empty() && fv_state_.cell_tpa[uc] != 0) {
                const double e_t = fv_mesh_.cell_zb[uc] + fv_state_.cell_h[uc];
                eta_tpa = any_tpa ? std::max(eta_tpa, e_t) : e_t;
                any_tpa = true;
                continue;
            }
            eta = std::max(eta, std::min(fv_mesh_.cell_zb[uc], zf) + fv_state_.cell_h[uc]);
        }
        // A TPA side sets the head; an unflagged side only competes when it
        // is genuinely wet above the floor (the bare zf floor must not mask
        // a signed TPA level).
        if (any_tpa)
            eta = (eta > zf) ? std::max(eta, eta_tpa) : eta_tpa;
        ctx.nodes.head[un] = eta;
        ctx.nodes.depth[un] = std::max(0.0, eta - fv_mesh_.node_invert[un]);
        ctx.nodes.volume[un] = 0.0;   // zero-storage by construction
        ctx.nodes.overflow[un] = 0.0; // sealed: never floods

        // The spliced face transfers one accepted volume through this
        // zero-storage node. Conduit means also contain changes in conduit
        // storage and therefore cannot serve as node-boundary receipts.
        const double q_in = (impl && dt > 0.0) ? impl->node_inflow_volume()[un] / dt : 0.0;
        const double q_out = (impl && dt > 0.0) ? impl->node_outflow_volume()[un] / dt : 0.0;
        const double lat = ctx.nodes.lat_flow[un];
        ctx.nodes.inflow[un] = q_in + ((lat > 0.0) ? lat : 0.0);
        ctx.nodes.outflow[un] = q_out + ((lat < 0.0) ? -lat : 0.0);
        // The virtual junction's lateral went straight into the two spliced
        // cells (half each); the through-flow above does not carry it, so it
        // is node outflow for the node's own ledger (same as the pass-through
        // case in publishFv).
        if (lat > 0.0)
            ctx.nodes.outflow[un] += lat;
    }
}

// ============================================================================
// Router::refreshConduitGeometry — run-time cross-section change (Phase 7)
// ============================================================================

namespace {

/// The mesh row a link owns, or -1: conduit_link is the mesh's own row -> link
/// map, so this stays correct even if the FV mesh skipped conduits the context
/// still carries (a DUMMY conduit is left unmeshed on purpose).
int fvConduitRow(const fv::NetworkMeshData& mesh, int link_j) {
    for (int r = 0; r < mesh.n_conduits(); ++r)
        if (mesh.conduit_link[static_cast<std::size_t>(r)] == link_j)
            return r;
    return -1;
}

} // namespace

bool Router::canRefreshConduitGeometry(const SimulationContext& ctx, int link_j,
                                       const XSectParams& candidate) const {
    if (model_ != RouteModel::FV || !fv_solver_)
        return false;
    if (link_j < 0 || link_j >= ctx.n_links())
        return false;
    const int row = fvConduitRow(fv_mesh_, link_j);
    if (row < 0)
        return false;
    if (!(candidate.y_full > 0.0) || !(candidate.a_full > 0.0))
        return false;
    // The same construction refreshConduitGeometry performs, on a scratch
    // geometry: a closure without a slot would divide by t_slot == 0 above the
    // crown, so it is refused here rather than discovered as a NaN mid-run.
    fv::FvGeometry g{};
    fv::buildGeometry(
        candidate, xsect::isOpen(candidate), fv_opts_.slot_celerity, g,
        fv_mesh_
            .geom[static_cast<std::size_t>(fv_mesh_.conduit_section[static_cast<std::size_t>(row)])]
            .barrels);
    return g.t_slot > 0.0;
}

bool Router::refreshConduitGeometry(SimulationContext& ctx, int link_j, fv::GeomChangePolicy policy,
                                    double t_now, double bed_offset, double* displaced) {
    if (displaced)
        *displaced = 0.0;
    if (model_ != RouteModel::FV || !fv_solver_)
        return false;
    if (link_j < 0 || link_j >= ctx.n_links())
        return false;

    // Batch SoA first: the FV closure is built from an XSectParams assembled
    // out of the same link fields, so a stale group entry would otherwise be
    // the one copy that still describes the old section.
    if (!groups_.refreshLink(ctx, link_j)) {
        std::vector<XSectParams> params(static_cast<std::size_t>(ctx.n_links()));
        fillXSectParamsArray(ctx, params);
        groups_.build(params.data(), ctx.n_links());
        groups_.attachTransectTables(ctx);
        groups_.attachChebSections(ctx);
    }

    // Find the conduit row this link owns a mesh entry for.
    const int row = fvConduitRow(fv_mesh_, link_j);
    if (row < 0)
        return false;

    const auto ur = static_cast<std::size_t>(row);
    XSectParams xs = link::buildXSectParams(ctx.links, static_cast<std::size_t>(link_j),
                                            &ctx.transect_tables, &ctx.cheb_sections);
    if (!(xs.y_full > 0.0) || !(xs.a_full > 0.0))
        return false;

    fv::FvGeometry g_new{};
    // mesh.geom is indexed by SECTION (sections are shared between conduits
    // with identical geometry), not by conduit row — conduit_section maps one
    // to the other.
    fv::buildGeometry(
        xs, xsect::isOpen(xs), fv_opts_.slot_celerity, g_new,
        fv_mesh_.geom[static_cast<std::size_t>(fv_mesh_.conduit_section[ur])].barrels);

    // A section whose area does not grow with depth above the crown has no
    // invertible closure: depthOfArea's `y_full + (a - a_crown)/t_slot` branch
    // divides by t_slot, so t_slot == 0 turns any surcharged cell into an
    // infinite depth. buildGeometry only produces that from a degenerate
    // section, and refusing here converts a mid-run NaN into a rejected call.
    if (!(g_new.t_slot > 0.0))
        return false;

    // Friction and loss scalars are per-CONDUIT, not per-section — and since
    // the shared-section refactor they LIVE per conduit, on the mesh
    // (conduit_roughness / _rough_factor / _loss_inlet / _loss_outlet /
    // _slope), not on FvGeometry. So a replacement section carries none of
    // them and there is nothing to copy across: the conduit keeps its own
    // roughness and losses untouched. (This used to copy them off the old
    // FvGeometry, which also indexed mesh.geom by conduit ROW — wrong now
    // that geom is indexed by SECTION via mesh.conduit_section.)
    g_new.bed_offset = bed_offset;

    const double vol = fv_solver_->refreshConduitGeometry(row, g_new, t_now, policy);

    // Re-derive the link's reported storage from the reconciled cells. Without
    // this the cached value stays at whatever the last completed routing step
    // wrote, so the displaced volume would be invisible to every consumer that
    // reads links.volume — and, more practically, unverifiable: the identity
    // that makes the returned number checkable is
    // `volume_before - volume_after == displaced`.
    {
        const int c0 = fv_mesh_.conduit_cell_begin[ur];
        const int nc = fv_mesh_.conduit_cell_count[ur];
        double v = 0.0;
        for (int i = 0; i < nc; ++i) {
            const auto uc = static_cast<std::size_t>(c0 + i);
            v += fv_state_.cell_a[uc] * fv_mesh_.cell_dx[uc];
        }
        ctx.links.volume[static_cast<std::size_t>(link_j)] = v;
    }

    if (displaced)
        *displaced = vol;
    return true;
}

} // namespace openswmm

namespace openswmm {
void Router::addAcceptedQualityTransfer(const SimulationContext& ctx,
                                        quality::FvTransportWater& out, std::size_t donor,
                                        std::size_t receiver, double v) const {
    if (v <= 0 || donor == receiver)
        return;
    const std::size_t nn = ctx.n_nodes();
    auto& w = out.water;
    if (donor < nn && ctx.nodes.type[donor] == NodeType::OUTFALL) {
        // A reservoir's returning water uses its prescribed/held boundary
        // quality, independently of this window's exported mixture.
        out.boundary_imports.push_back({donor, receiver, v});
        w.source_volume[receiver] += v;
    } else {
        w.transfers.push_back({donor, receiver, v});
        if (receiver < nn && ctx.nodes.type[receiver] == NodeType::OUTFALL)
            w.exported[receiver] += v;
    }
}

void Router::acceptedQualityWater(const SimulationContext& ctx, double dt,
                                  quality::FvTransportWater& out) const {
    out.ready = false;
    const auto* native = dynamic_cast<const fv::ExplicitFvSolver*>(fv_solver_.get());
    if (!native || dt <= 0 || native->acceptedWater().face_forward.empty())
        return;
    const std::size_t nn = ctx.n_nodes(), nl = ctx.n_links(), n = nn + nl;
    auto& w = out.water;
    auto& r = native->acceptedWater();
    w.old_volume.assign(n, 0);
    w.new_volume.assign(n, 0);
    w.source_volume.assign(n, 0);
    w.exported.assign(n, 0);
    w.seeped.assign(n, 0);
    w.evaporated.assign(n, 0);
    w.transfers.clear();
    out.boundary_imports.clear();
    out.withdrawal.assign(nn, 0);
    out.flooding.assign(nn, 0);
    for (std::size_t i = 0; i < nn; ++i) {
        if (ctx.nodes.type[i] != NodeType::OUTFALL) {
            // Water, not the published volume: a ponding (demoted) pondable
            // algebraic junction publishes base + pond, and the base is not
            // water (ExplicitFvSolver::pondBase). Every step a coupled
            // junction started or stopped ponding left the graph a whole
            // base short or over (1,236.8 ft3 at a 30 m junction) and the run
            // aborted: coupled FV with any pollutant never completed.
            const double base = native->nodePondBase(static_cast<int>(i));
            auto water = [base](double v) { return base > 0 && v >= base ? v - base : v; };
            w.old_volume[i] = water(ctx.nodes.old_volume[i]);
            w.new_volume[i] = water(ctx.nodes.volume[i]);
        }
        const int row = ctx.node_subtypes.storage_row(static_cast<int>(i));
        if (row >= 0) {
            const auto& st = ctx.node_subtypes.storages;
            w.seeped[i] = st.exfil_loss[row];
            w.evaporated[i] = st.evap_loss[row];
        }
        if (!fv_mesh_.node_can_pond[i])
            out.flooding[i] = native->node_flood_volume()[i];
        out.withdrawal[i] = native->withdrawalRates()[i] * dt;
        if (ctx.nodes.type[i] == NodeType::OUTFALL && out.withdrawal[i] > 0) {
            out.boundary_imports.push_back({i, i, out.withdrawal[i]});
            w.source_volume[i] += out.withdrawal[i];
        }
        w.exported[i] = out.withdrawal[i] + out.flooding[i];
        if (ctx.nodes.type[i] != NodeType::OUTFALL) {
            // The 1D->2D spill leaves the node, the part paid out of it before
            // the advance and any part left in the lateral alike; water a
            // floor raised to pay it is a (concentration-free) source.
            w.exported[i] += std::max(0.0, -ctx.nodes.coupling_inflow[i]) * dt;
            w.source_volume[i] += r.node_deficit[i];
        }
    }
    for (std::size_t j = 0; j < nl; ++j) {
        if (ctx.links.type[j] != LinkType::CONDUIT || ctx.links.xsect_shape[j] == XsectShape::DUMMY)
            continue;
        w.old_volume[nn + j] = ctx.links.old_volume[j];
        w.new_volume[nn + j] = ctx.links.volume[j];
        int cr = ctx.link_subtypes.conduit_row(static_cast<int>(j));
        if (cr >= 0) {
            const auto& cd = ctx.link_subtypes.conduits;
            w.seeped[nn + j] =
                std::max(0.0, cd.seep_loss_rate[cr]) * std::max(1, cd.barrels[cr]) * dt;
            w.evaporated[nn + j] =
                std::max(0.0, cd.evap_loss_rate[cr]) * std::max(1, cd.barrels[cr]) * dt;
        }
    }
    auto transfer = [&](std::size_t donor, std::size_t receiver, double v) {
        addAcceptedQualityTransfer(ctx, out, donor, receiver, v);
    };
    auto cellcv = [&](int c) {
        return nn + static_cast<std::size_t>(fv_mesh_.conduit_link[fv_mesh_.cell_conduit[c]]);
    };
    for (int f = 0; f < fv_mesh_.n_faces(); ++f) {
        int cl = fv_mesh_.face_cl[f], cr = fv_mesh_.face_cr[f], nd = fv_mesh_.face_node[f];
        int vj = fv_mesh_.face_vj_node[f];
        if (cl >= 0 && cr >= 0 && fv_mesh_.cell_conduit[cl] == fv_mesh_.cell_conduit[cr])
            continue;
        if (vj >= 0) {
            transfer(cellcv(cl), vj, r.face_forward[f]);
            transfer(vj, cellcv(cr), r.face_forward[f]);
            transfer(cellcv(cr), vj, r.face_reverse[f]);
            transfer(vj, cellcv(cl), r.face_reverse[f]);
            nd = vj;
        } else if (nd >= 0) {
            auto left = cl >= 0 ? cellcv(cl) : static_cast<std::size_t>(nd);
            auto right = cr >= 0 ? cellcv(cr) : static_cast<std::size_t>(nd);
            transfer(left, right, r.face_forward[f]);
            transfer(right, left, r.face_reverse[f]);
        }
        if (nd >= 0) {
            for (int side = 0; side < 2; ++side) {
                int c = side ? cr : cl;
                if (c < 0)
                    continue;
                double v = side ? r.face_lateral_right[f] : r.face_lateral_left[f];
                if (v >= 0)
                    transfer(nd, cellcv(c), v);
                else
                    transfer(cellcv(c), nd, -v);
            }
            if (r.face_spill[f] > 0)
                transfer(cellcv(cl >= 0 ? cl : cr), nd, r.face_spill[f]);
        }
    }
    for (std::size_t i = 0; i < fv_mesh_.struct_link.size(); ++i) {
        transfer(fv_mesh_.struct_n1[i], fv_mesh_.struct_n2[i], r.structure_forward[i]);
        transfer(fv_mesh_.struct_n2[i], fv_mesh_.struct_n1[i], r.structure_reverse[i]);
    }
    out.ready = true;
}
} // namespace

namespace openswmm {
void Router::restoreFvClassicState(SimulationContext& ctx) {
    if (ctx.options.routing_model != RoutingModel::FV ||
        !dynamic_cast<fv::ExplicitFvSolver*>(fv_solver_.get()))
        return;
    // Classic records hold aggregate conduit volume, not a cell profile.
    // Restore that inventory exactly on the existing mesh rather than retaining
    // the pre-hotstart cells (including their dry-start seed water).
    for (int r = 0; r < fv_mesh_.n_conduits(); ++r) {
        const int begin = fv_mesh_.conduit_cell_begin[r], count = fv_mesh_.conduit_cell_count[r];
        if (begin < 0 || count <= 0)
            continue;
        const int j = fv_mesh_.conduit_link[r];
        double length = 0;
        for (int c = begin; c < begin + count; ++c)
            length += fv_mesh_.cell_dx[c];
        const double area = length > 0 ? ctx.links.volume[j] / length : 0;
        for (int c = begin; c < begin + count; ++c) {
            fv_state_.cell_a[c] = area;
            fv_state_.cell_q[c] = area > fv::kernels::kDryArea ? ctx.links.flow[j] : 0;
        }
    }
    for (int n = 0; n < fv_mesh_.n_nodes(); ++n)
        fv_state_.node_head[n] = ctx.nodes.invert_elev[n] + ctx.nodes.depth[n];
    // A restart boundary is the only reinitialization here. It resets pending
    // receipts, RK2/LTS history and closure caches before the next routed step.
    fv_solver_->initialize(fv_mesh_, fv_state_, fv_opts_);
    for (int n = 0; n < fv_mesh_.n_nodes(); ++n)
        fv_state_.node_volume[n] = ctx.nodes.type[n] == NodeType::OUTFALL ? 0 : ctx.nodes.volume[n];
}
}
