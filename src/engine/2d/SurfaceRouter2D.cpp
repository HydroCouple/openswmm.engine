#include "../quality/LivePassiveStorageExchange.hpp"
#include "../quality/PeerPassiveStorageExchange.hpp"
/**
 * @file      SurfaceRouter2D.cpp
 * @brief     Implementation of the 2D surface routing orchestrator.
 *
 * @see SurfaceRouter2D.hpp
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "SurfaceRouter2D.hpp"
#include "Math2D.hpp"
#include "../transport/components/HeatFluxModules/HeatOverrides.hpp"
#include "../hydrology/LidNode.hpp"
#include "../hydraulics/Routing.hpp"
#include "gw/GwSourceResolver.hpp"
#include "mesh/MeshBuilder.hpp"
#include "mesh/VertexReconstruction.hpp"
#include "mesh/VfrClosure.hpp"
#include "mesh/QuadVfr.hpp"
#include "mesh/RefinementForest.hpp"
#include "mesh/StateTransfer.hpp"
#include "heat/MeshHeat.hpp"
#include "solver/SurfaceFluxCalculator.hpp"
#include "solver/ExplicitInertialSolver.hpp"
#include "solver/InertialKernels.hpp"
#include "subsurface/CommonSourceStage.hpp"
#ifdef OPENSWMM_HAS_2D
#include "solver/SurfaceSolverFactory.hpp"
#include "uncertainty/CorrelatedFieldGenerator.hpp"
#include "../uncertainty/UncertaintyConfig.hpp"
#include "../uncertainty/GridMappingWeights.hpp"
#include "solver/SurfaceCapabilities.hpp"
#endif
#include "../core/Constants.hpp"
#include "../core/PolygonRings.hpp"
#include "../core/DateTime.hpp"
#include "../core/NodeCoupling2D.hpp"
#include "coupling/PondModel.hpp"
#include "../hydrology/LidNodeAquifer.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/PerfTimers.hpp"
#include "../core/ProcessPerf.hpp"
#include "../core/ThreadInfo.hpp"
#include "../hydrology/Gage.hpp"
#include "../transport/components/ReactionModule/ReactionArdBinding.hpp" // S4
#include "../transport/components/ReactionModule/ReactionExplicitKernel.hpp"
#include "../transport/components/ReactionModule/ReactionLegacyBinding.hpp"
#include "../transport/TransportPolicy.hpp" // E2
#include "../input/InputParseUtils.hpp"
#include "subsurface/SubsurfaceSections.hpp" // G1

#include <stdexcept>
#include <chrono>
#include <cmath>
#include <algorithm>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#if defined(SWMM_USE_OPENMP)
#include <omp.h>
#else
/**
 * @brief Supply serial fallback thread count when OpenMP is unavailable.
 * @return One. Allocation-free, no state mutation; only compiled without SWMM_USE_OPENMP.
 */
static inline int omp_get_max_threads() {
    return 1;
}
#endif

namespace openswmm::twoD {

namespace {

/**
 * @brief Rebuild unrestricted/limited derived gradients when 2D reporting is enabled.
 * @param[in] mesh Prepared topology/stencil geometry.
 * @param[in,out] state Matching head/depth fields and gradient scratch.
 * @param[in] opts Report flag, limiter epsilon and worker count.
 * @note Disabled report returns. Delegates two gradient passes; no canonical water/clock change.
 * Requires valid prepared extents and exclusive scratch; allocation/delegated failures may
 * partially update.
 */
void refreshOutputGradients(const MeshData& mesh, SurfaceStateData& state,
                            const SolverOptions2D& opts) {
    if (!opts.report_2d)
        return;
    computeUnlimitedGradients(mesh, state, opts.num_threads);
    computeLimitedGradients(mesh, state, opts.limiter_epsilon, opts.num_threads);
}

// Free surface of cell i at MEAN depth d under the configured closure —
// mirrors the solvers' reconstructFromVolume (FLAT: tri_cz + d; VFR: the
// regularized planar-bed inverse). d == 0 gives the closure's dry head, which
// under VFR is the η(V=0) anchor the solver's head→volume seeding maps back
// to exactly zero volume.
/**
 * @brief Convert one cell's mean initial water depth to the configured closure's free-surface
 * head.
 * @param[in] mesh Prepared SI triangle/quad geometry and VFR arrays.
 * @param[in] opts FLAT/VFR closure and regularized minimum wet fraction.
 * @param[in] i Valid zero-based mesh cell.
 * @param[in] d Nonnegative finite mean water depth m; zero uses the closure dry anchor.
 * @return Absolute head m. No state mutation/allocation or general index/finite checks; VFR uses
 * quad or sorted triangle elevations, while FLAT returns centroid bed+d.
 */
double headFromMeanDepth(const MeshData& mesh, const SolverOptions2D& opts, int i, double d) {
    if (opts.cell_closure == CellClosure2D::VFR) {
        if (mesh.cell_vertex_count(i) == 4) {
            const auto u = static_cast<std::size_t>(i);
            return quadEtaFromMeanDepth(&mesh.quad_vfr_z[u * kQuadVfrZ], mesh.quad_vfr_a[u * 2],
                                        mesh.quad_vfr_a[u * 2 + 1], d, opts.vfr_min_wet_frac);
        }
        double z1 = mesh.vz[mesh.cell_vertex(i, 0)];
        double z2 = mesh.vz[mesh.cell_vertex(i, 1)];
        double z3 = mesh.vz[mesh.cell_vertex(i, 2)];
        vfrSort3(z1, z2, z3);
        return vfrEtaFromMeanDepth(z1, z2, z3, d, opts.vfr_min_wet_frac);
    }
    return mesh.tri_cz[i] + d;
}

/**
 * @brief Convert a prescribed free-surface elevation to one cell's mean water depth under the
 * configured closure; the inverse of headFromMeanDepth.
 * @param[in] mesh Prepared SI triangle/quad geometry and VFR arrays.
 * @param[in] opts FLAT/VFR closure and regularized minimum wet fraction.
 * @param[in] i Valid zero-based mesh cell.
 * @param[in] eta Finite absolute elevation m.
 * @return Nonnegative mean depth m, exactly 0 when eta is at or below the cell invert (VFR: the
 * lowest vertex; FLAT: the centroid bed). No state mutation or allocation.
 */
double meanDepthFromHead(const MeshData& mesh, const SolverOptions2D& opts, int i, double eta) {
    double d;
    if (opts.cell_closure == CellClosure2D::VFR) {
        if (mesh.cell_vertex_count(i) == 4) {
            const auto u = static_cast<std::size_t>(i);
            d = quadMeanDepthFromEta(&mesh.quad_vfr_z[u * kQuadVfrZ], mesh.quad_vfr_a[u * 2],
                                     mesh.quad_vfr_a[u * 2 + 1], eta, opts.vfr_min_wet_frac);
        } else {
            double z1 = mesh.vz[mesh.cell_vertex(i, 0)];
            double z2 = mesh.vz[mesh.cell_vertex(i, 1)];
            double z3 = mesh.vz[mesh.cell_vertex(i, 2)];
            vfrSort3(z1, z2, z3);
            d = vfrMeanDepthFromEta(z1, z2, z3, eta, opts.vfr_min_wet_frac);
        }
    } else {
        d = eta - mesh.tri_cz[i];
    }
    return d > 0.0 ? d : 0.0;
}

/// Largest conduit area at each node, SI m² (xsect_a_full is 1D ft²). Feeds the exchange-area
/// sanity warning and COUPLING_AREA AUTO.
std::vector<double> largestConduitAreaM2(const SimulationContext& ctx, const SolverOptions2D& o) {
    std::vector<double> a_pipe_max_m2(static_cast<std::size_t>(ctx.n_nodes()), 0.0);
    for (int l = 0; l < ctx.n_links(); ++l) {
        const auto ul = static_cast<std::size_t>(l);
        // Conduits only: a weir's or an orifice's opening says nothing about the inlet the
        // surface drains through (an overflow chamber's 2 m2 weir gave its manhole a 2 m2 orifice).
        if (ctx.links.type[ul] != LinkType::CONDUIT)
            continue;
        for (const int n : {ctx.links.node1[ul], ctx.links.node2[ul]}) {
            if (n < 0)
                continue;
            auto& a = a_pipe_max_m2[static_cast<std::size_t>(n)];
            a = std::max(a, ctx.links.xsect_a_full[ul]);
        }
    }
    for (auto& a : a_pipe_max_m2)
        a *= o.len_1d_to_2d * o.len_1d_to_2d;
    return a_pipe_max_m2;
}

} // namespace

void SurfaceRouter2D::drainPendingRows() {
    if (mesh_.n_triangles() < 1)
        return; // nothing to drain into

    // Initialize per-edge boundary condition storage (n_cells * kMaxCellVerts
    // slots, all initialized to WALL with zero head/slope/cum_flux).
    boundary_.resize(mesh_.n_edge_slots());

    // V-E3 — drain any [2D_BOUNDARY_CONDITIONS] rows the parser accumulated
    // into boundary_. Out-of-range rows are silently skipped — defensive
    // against partial INPs.
    {
        const int n_edges = boundary_.size();
        for (const auto& r : pending_bc_rows_) {
            if (r.tri < 0 || r.tri >= mesh_.n_triangles() || r.edge < 0 ||
                r.edge >= mesh_.cell_vertex_count(r.tri)) {
                if (r.bc_type == 0 && r.param1 > 0)
                    throw std::invalid_argument("WALL_DRAG names an invalid cell/edge.");
                continue;
            }
            const int idx = MeshData::slot(r.tri, r.edge);
            if (idx < 0 || idx >= n_edges)
                continue;
            boundary_.edge_bc_type[idx] = static_cast<int8_t>(r.bc_type);
            switch (static_cast<BoundaryType>(r.bc_type)) {
            case BoundaryType::NORMAL_FLOW:
                boundary_.edge_bed_slope[idx] = r.param1;
                break;
            case BoundaryType::SPECIFIED_STAGE:
                if (!r.name.empty()) {
                    boundary_.edge_bc_tseries_name.set(idx, r.name);
                    boundary_.edge_bc_tseries[idx] = -2; // deferred resolve
                } else {
                    boundary_.edge_bc_head[idx] = r.param1;
                }
                break;
            case BoundaryType::SPECIFIED_FLOW:
                if (!r.name.empty()) {
                    boundary_.edge_bc_flow_tseries_name.set(idx, r.name);
                    boundary_.edge_bc_flow_tseries[idx] = -2;
                } else {
                    boundary_.edge_bc_flow[idx] = r.param1;
                }
                break;
            case BoundaryType::RATING_CURVE:
                boundary_.edge_bc_rating_curve_name.set(idx, r.name);
                boundary_.edge_bc_rating_curve[idx] = -2;
                break;
            case BoundaryType::WALL:
                boundary_.edge_wall_drag[idx] = r.param1;
                break;
            }
        }
        // pending_bc_rows_ NOT cleared: retained so InpWriter / GeoPackage can
        // serialize the authored rows (group label, TS-vs-constant choice,
        // authored NORMAL_FLOW slope=0 sentinel are unrecoverable from
        // boundary_). Re-draining is idempotent (resize re-defaults first).
    }

    // §11A — drain [2D_EDGE_CONVEYANCE] rows. Build a one-shot vertex-pair ->
    // list-of-(tri*3+edge_local) slot map, then write each parsed factor into
    // every matching slot (naturally mirroring interior edges).
    {
        /// @cond LOCAL_EDGE_KEYS
        struct EdgeKey {
            std::int64_t packed; /**
             * @brief < (min_v << 32) | max_v
             *
             * @details Compare canonical undirected vertex-pair key bits.
             * @param[in] o Other packed sorted vertex pair.
             * @return True iff packed keys match; no mutation/allocation.
             */
            bool operator==(EdgeKey o) const noexcept { return packed == o.packed; }
        };
        struct EdgeKeyHash {
            /**
             * @brief Hash the packed canonical undirected vertex-pair key.
             * @param[in] k Sorted nonnegative zero-based vertex pair packed into int64.
             * @return Standard int64 hash, used only for topology lookup. No
             * mutation/allocation.
             */
            std::size_t operator()(EdgeKey k) const noexcept {
                return std::hash<std::int64_t>{}(k.packed);
            }
        };
        /// @endcond
        auto makeKey = [](int va, int vb) -> EdgeKey {
            const std::int64_t lo = std::min(va, vb);
            const std::int64_t hi = std::max(va, vb);
            return EdgeKey{(lo << 32) | (hi & 0xFFFFFFFFLL)};
        };

        std::unordered_map<EdgeKey, std::vector<int>, EdgeKeyHash> edge_key_to_slots;
        edge_key_to_slots.reserve(static_cast<std::size_t>(mesh_.n_edge_slots()));

        const int nt = mesh_.n_triangles();
        for (int t = 0; t < nt; ++t) {
            const int nvc = mesh_.cell_vertex_count(t);
            for (int e = 0; e < nvc; ++e) {
                int va, vb;
                mesh_.cell_edge_vertices(t, e, va, vb);
                edge_key_to_slots[makeKey(va, vb)].push_back(MeshData::slot(t, e));
            }
        }

        // Authoring APIs run before buildMeshTopology. Classify actual
        // exterior faces from this existing endpoint map, without consulting
        // cell_nbr (not built yet) or rescanning the mesh per edit.
        for (const auto& entry : edge_key_to_slots)
            if (entry.second.size() == 1)
                boundary_.edge_is_exterior[entry.second.front()] = 1;

        for (const auto& r : pending_edge_conveyance_rows_) {
            if (r.v_from < 0 || r.v_from >= mesh_.n_vertices() || r.v_to < 0 ||
                r.v_to >= mesh_.n_vertices()) {
                throw std::runtime_error("[2D_EDGE_CONVEYANCE]: vertex index out of range (" +
                                         std::to_string(r.v_from) + ", " + std::to_string(r.v_to) +
                                         "); n_vertices = " + std::to_string(mesh_.n_vertices()));
            }
            auto it = edge_key_to_slots.find(makeKey(r.v_from, r.v_to));
            if (it == edge_key_to_slots.end()) {
                throw std::runtime_error("[2D_EDGE_CONVEYANCE]: vertices (" +
                                         std::to_string(r.v_from) + ", " + std::to_string(r.v_to) +
                                         ") do not form a mesh edge");
            }
            for (const int slot : it->second) {
                mesh_.edge_conveyance[slot] = r.conveyance;
            }
        }
        ++mesh_.edge_conveyance_epoch;
    }

    // From here on the drained arrays are the live state (API mutators edit
    // them, not the pending rows) — tell the serialization collectors to read
    // the arrays instead of the now-stale rows.
    const auto drags = boundary_.edge_wall_drag.entries();
    options_.wall_drag_enabled =
        std::any_of(drags.begin(), drags.end(), [](const auto& drag) { return drag.second > 0; });
    options_.pending_rows_drained = true;
}

void SurfaceRouter2D::prepareForEdit() {
    // Make the parsed mesh editable in OPENED (not INITIALIZED) state: size
    // BoundaryData and move the authored BC / conveyance rows into the live
    // arrays so per-edge API edits take effect and serialize on save. Guarded
    // so it never re-drains over edits already made (initialize() re-defaults;
    // this must not).
    if (!options_.pending_rows_drained)
        drainPendingRows();
}

void SurfaceRouter2D::checkRowNames(SimulationContext& ctx) const {
    // initialize() reads none of the rows without a mesh or under IGNORE_2D.
    if (mesh_.n_vertices() < 3 || mesh_.n_triangles() < 1 || ctx.options.ignore_2d)
        return;
    const int nt = mesh_.n_triangles();
    const int nc = mesh_.n_cells();
    // A row's first bad name, in the order initialize() checks them: ERROR 209 at its line. A
    // row of the .2dm has no report location, so its text names the file and line (owner D-1,
    // 2026-12-15, slice d).
    const auto bad = [&](const char* section, int line, const std::string& token,
                         const std::string& what, bool in_mesh_file = false) {
        std::string msg =
            input::token_error(ERR_NAME, token, "[" + std::string(section) + "] " + what);
        if (in_mesh_file)
            ctx.push_error_at(
                input::file_row_error(std::move(msg), section, options_.mesh_file.str(), line), {},
                0);
        else
            ctx.push_error_at(std::move(msg), section, line);
    };
    const auto tagged = [&](const std::string& tag, int n) {
        for (int c = 0; c < n && static_cast<std::size_t>(c) < mesh_.tri_tag.size(); ++c)
            if (mesh_.tri_tag[static_cast<std::size_t>(c)] == tag)
                return true;
        return false;
    };
    const std::string beyond_nt = "(beyond the mesh, " + std::to_string(nt) + " triangles)";
    const std::string beyond_nc = "(beyond the mesh, " + std::to_string(nc) + " cells)";

    // The [REACTION_SUBSURFACE] laws and [GW_BOUNDARY_QUALITY] rows initialize() reads for the
    // aquifer kernel, when [2D_AQUIFER] rows are authored (benchmarks #10 P9b slice d2). A row
    // of the reactions component file names the file and line in its text (owner D-1).
    if (!aquifer_cfg_.empty()) {
        const auto& rx = ctx.reactions;
        const auto bad_law = [&](int line, const std::string& token, const std::string& what) {
            std::string msg = input::token_error(ERR_NAME, token, "[REACTION_SUBSURFACE] " + what);
            if (rx.config_file.empty())
                ctx.push_error_at(std::move(msg), "REACTION_SUBSURFACE", line);
            else
                ctx.push_error_at(input::file_row_error(std::move(msg), "REACTION_SUBSURFACE",
                                                        rx.config_file, line),
                                  {}, 0);
        };
        for (const auto& law : rx.subsurface_laws) {
            if (law.line <= 0)
                continue;
            if (law.scope == 1 && !tagged(law.tag, nc))
                bad_law(law.line, law.tag, "TAG (matches no mesh cell)");
            else if (law.scope == 2 && law.cell >= nc)
                bad_law(law.line, std::to_string(law.cell + 1), "CELL " + beyond_nc);
        }
        for (const auto& r : gw_.boundary_quality) {
            if (r.line <= 0 || r.kind != "MASSFLUX")
                continue;
            const int m = rx.find_species(r.species);
            if (m >= 0 && !rx.species_is_wall[static_cast<std::size_t>(m)] &&
                !gwNativeAmountUnits(rx.species_units[static_cast<std::size_t>(m)]))
                ctx.push_error_at(
                    input::token_error(ERR_KEYWORD, rx.species_units[static_cast<std::size_t>(m)],
                                       "[GW_BOUNDARY_QUALITY] MASSFLUX units of species '" +
                                           r.species +
                                           "' (MG|UG|G|KG|MOL|MMOL|UMOL|COUNT|#, per L or not)"),
                    "GW_BOUNDARY_QUALITY", r.line);
        }
    }

    // The rows initialize() carries on the mesh; without one it refuses the rows by their
    // section, not by a name.
    const transport::RowLayout L = transport::canonicalRows(ctx, transport::surface2DEnables(ctx));
    if (L.ns <= 0)
        return;
    const auto row_of = [&](const std::string& name) {
        for (std::size_t i = 0; i < L.names.size(); ++i)
            if (L.names[i] == name)
                return static_cast<int>(i);
        return -1;
    };

    // [2D_COVERAGES] / [2D_LOADINGS] / [2D_CURB_LENGTH] (SurfaceQuality2D::resolve), when
    // coverages name land uses there are.
    const auto& sq = surface_quality_;
    if (!sq.coverage_rows.empty() && ctx.n_landuses() > 0) {
        for (const auto& r : sq.coverage_rows) {
            if (r.line <= 0)
                continue;
            const auto use = std::find_if(r.uses.begin(), r.uses.end(), [&](const auto& u) {
                return ctx.landuse_names.find(u.first) < 0;
            });
            if (use != r.uses.end())
                bad("2D_COVERAGES", r.line, use->first, "land use");
            else if (r.key.scope == SqScope::TAG && !tagged(r.key.tag, nt))
                bad("2D_COVERAGES", r.line, r.key.tag, "TAG (matches no cell)");
            else if (r.key.scope == SqScope::CELL && (r.key.cell < 0 || r.key.cell >= nt))
                bad("2D_COVERAGES", r.line, std::to_string(r.key.cell + 1), "CELL " + beyond_nt);
        }
        for (const auto& r : sq.curb_rows) {
            if (r.line <= 0)
                continue;
            if (r.key.scope == SqScope::TAG && !tagged(r.key.tag, nt))
                bad("2D_CURB_LENGTH", r.line, r.key.tag, "TAG (matches no cell)");
            else if (r.key.scope == SqScope::CELL && (r.key.cell < 0 || r.key.cell >= nt))
                bad("2D_CURB_LENGTH", r.line, std::to_string(r.key.cell + 1), "CELL " + beyond_nt);
        }
        for (const auto& r : sq.loading_rows) {
            if (r.line <= 0)
                continue;
            const int s = row_of(r.species);
            if (s < 0 || s >= L.n_pollut + L.n_msx)
                bad("2D_LOADINGS", r.line, r.species,
                    "species (a pollutant or reactions-component species; age and temperature "
                    "do not build up)");
            else if (r.key.scope == SqScope::TAG && !tagged(r.key.tag, nt))
                bad("2D_LOADINGS", r.line, r.key.tag, "TAG (matches no cell)");
            else if (r.key.scope == SqScope::CELL && (r.key.cell < 0 || r.key.cell >= nt))
                bad("2D_LOADINGS", r.line, std::to_string(r.key.cell + 1), "CELL " + beyond_nt);
        }
    }

    const std::string carried = "species (a carried pollutant or reactions-component species, or "
                                "__WATER_AGE__ / __TEMPERATURE__ with that option on)";
    for (const auto& r : pending_iq_rows_) {
        if (r.line <= 0)
            continue;
        if (row_of(r.species) < 0)
            bad("2D_INITIAL_QUALITY", r.line, r.species, carried, r.in_mesh_file);
        else if (!r.all && r.tri < 0 && !tagged(r.tag, nt))
            bad("2D_INITIAL_QUALITY", r.line, r.tag, "TAG (matches no triangle)", r.in_mesh_file);
        else if (!r.all && r.tri >= nt)
            bad("2D_INITIAL_QUALITY", r.line, std::to_string(r.tri + 1), "CELL " + beyond_nt,
                r.in_mesh_file);
    }
    for (const auto& r : pending_ibq_rows_) {
        if (r.line <= 0)
            continue;
        const int sp = row_of(r.species);
        if (sp < 0 || sp == L.temp_row)
            bad("2D_INITIAL_BED_QUALITY", r.line, r.species,
                "bed species (a carried pollutant or __WATER_AGE__, not __TEMPERATURE__)",
                r.in_mesh_file);
        else if (!r.all && r.tri < 0 && !tagged(r.tag, nc))
            bad("2D_INITIAL_BED_QUALITY", r.line, r.tag, "TAG (matches no mesh cell)",
                r.in_mesh_file);
        else if (!r.all && r.tri >= nc)
            bad("2D_INITIAL_BED_QUALITY", r.line, std::to_string(r.tri + 1), "CELL " + beyond_nc,
                r.in_mesh_file);
    }
    for (const auto& r : pending_bq_rows_) {
        if (r.line <= 0)
            continue;
        if (r.tri < 0 || r.tri >= nt)
            bad("2D_BOUNDARY_QUALITY", r.line, std::to_string(r.tri),
                "TRI (off the mesh, " + std::to_string(nt) + " triangles)", r.in_mesh_file);
        else if (row_of(r.species) < 0)
            bad("2D_BOUNDARY_QUALITY", r.line, r.species, carried, r.in_mesh_file);
    }
}

/**
 * @brief Prepare authored mesh, coupling, physical source owners and selected solver for a new
 * run.
 * @param[in,out] ctx Fully parsed matching engine context with prepared node/link/gage/tables,
 * quality/reaction/heat configuration; borrowed context/node/thermal views must outlive routing.
 * @note Requires serial lifecycle access and no concurrent retained mutable mesh/state views.
 * Clears source/checkpoint bindings and channel contacts, refuses unqualified surface recharge
 * ownership, and disables routing for missing mesh or IGNORE_2D. Converts authored geometry and
 * boundary units to SI, builds/validates topology and stencils, resolves named coupling and pond
 * footprints, selects CPU/plugin eligibility and initializes native rows,
 * groundwater/heat/snow/quality/infiltration. 1D remains internally ft/ft3, even for metric
 * display projects. Surface/GW native inventories use concentration*m3, age s*m3, temperature
 * degC*m3. Authored age concentrations convert hours to s.
 * @details Seeds initial water/native/bed storage, source rate capacities, report/render fields
 * and water ledgers. May alter options from environment, coupling/pond/exfiltration ownership in
 * ctx, quality queues and warnings. Does not advance the engine calendar. Channel contacts are
 * separately bound after 1D heat initialization. Profile/name/layout/ownership errors throw
 * std::runtime_error; allocation and delegated validation can throw after partial setup. This is
 * not a transactional reinitialization or a safe way to preserve an evolved model's inventories.
 */
void SurfaceRouter2D::initialize(SimulationContext& ctx) {
    paired_water_checkpoint_ = false;
    channel_ground_.clear();
    ctx.heat_state.mesh_contact_link.clear();
    common_stage_ = nullptr;
    source_context_ = nullptr;
    joint_hydraulic_ = nullptr;
    source_router_model_.clear();
    source_boundary_ready_ = false;
    if (!checkpoint_owned_initialization_ && !aquifer_cfg_.surface_owners.empty())
        throw std::runtime_error(
            "[2D_SURFACE_OWNERSHIP] Reviewed authoring is available; runtime recharge is unavailable until the R4 completed-interval water/quality/ET adapter is qualified. Remove ownership records to run the existing formulation.");
    ctx.surface_outfall_link_limit.clear();
    // Check if 2D sections were parsed (vertices present)
    if (mesh_.n_vertices() < 3 || mesh_.n_triangles() < 1) {
        active_ = false;
        return;
    }

    // IGNORE_2D: the module toggle. The mesh stays parsed/editable, but the
    // solver never activates — the model runs 1D-only.
    if (ctx.options.ignore_2d) {
        std::fprintf(stderr, "[openswmm 2D] IGNORE_2D YES — 2D surface routing "
                             "disabled; running 1D-only.\n");
        active_ = false;
        return;
    }

    // Resolve unit-system conversion factors. The 2D solver runs internally in
    // SI, but the 1D engine ALWAYS computes internally in feet (g=32.2,
    // PHI=1.486) — even for SI/metric FLOW_UNITS, whose metric inputs the 1D
    // reader converts to feet on load and only converts back at the display
    // boundary. So the 1D⇄2D coupling ALWAYS converts feet⇄metres, regardless
    // of FLOW_UNITS. (These factors were previously tied to FLOW_UNITS and
    // collapsed to 1.0 for SI projects, leaving every coupled head/depth off
    // by 3.28× and every exchanged flow/volume off by 35× — corrupting the
    // coupled mass balance. They describe the 1D side, which is always feet.)
    options_.len_1d_to_2d = ucf::FT_TO_M;
    options_.len_2d_to_1d = 1.0 / ucf::FT_TO_M;
    options_.vol_1d_to_2d = ucf::FT_TO_M * ucf::FT_TO_M * ucf::FT_TO_M;
    options_.flow_1d_to_2d = options_.vol_1d_to_2d;
    options_.flow_2d_to_1d = 1.0 / options_.vol_1d_to_2d;

    // The MESH, by contrast, is authored in the project's display length units
    // (feet for US, metres for SI), so its scaling to the SI solver IS driven
    // by FLOW_UNITS: US → ft→m (0.3048); SI → already metres (no-op).
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double mesh_to_si = (us == 0) ? ucf::FT_TO_M : 1.0;

    // CONSTANT SPECIFIED_STAGE heads live in the mesh sections and share the
    // mesh's vertical datum, so they convert with the same factor and under
    // the same condition as vz: rows authored in the project's display units
    // (feet for US) scale to the SI metres the solver compares against bed
    // elevations; an SI-tagged mesh file's rows are already metres. Scaled
    // once after drainPendingRows() below.
    bc_stage_scale_ = (!options_.mesh_units_si && mesh_to_si != 1.0) ? mesh_to_si : 1.0;

    // TS_STAGE / rating-curve STAGE values come from the 1D [TIMESERIES] /
    // [CURVES] tables, which are authored in the project's display units
    // whatever the mesh file is tagged — an SI-tagged mesh in a feet project
    // still references a feet stage series. So this factor is FLOW_UNITS-
    // driven only (like bc_flow_scale_), applied at every lookup in
    // resolveBoundaryValues(). Previously tied to the mesh header, which
    // read feet series as metres after any post-run save wrote the header.
    bc_stage_ts_scale_ = mesh_to_si;

    // SPECIFIED_FLOW / TS_FLOW / RATING_CURVE discharges are authored in the
    // project's display flow units PER METRE of edge (the GUI's contract —
    // "Flow/m" in display units); the solver works in m³/s/m. Indexed by the
    // FlowUnits enum order (CFS, GPM, MGD, CMS, LPS, MLD). Rating-curve
    // STAGE (x-axis) shares the mesh vertical datum and converts with
    // bc_stage_scale_ at lookup time.
    {
        const int fu = static_cast<int>(ctx.options.flow_units);
        bc_flow_scale_ = (fu >= 0 && fu < 6) ? ucf::FLOW_TO_M3S_EXACT[fu] : 1.0;
    }

    // Record the factor that applies to this mesh — metres per model-CRS
    // linear unit — outside the guard below, so a repeated initialize() that
    // short-circuits the in-place scaling still reports the factor the stored
    // coordinates carry. Consumed by Default2DOutputPlugin's `/crs` variable
    // (issue #155).
    options_.mesh_to_si_factor = (!options_.mesh_units_si && mesh_to_si != 1.0) ? mesh_to_si : 1.0;

    // Convert mesh geometry from project length units (feet for US) to the SI
    // internal units the 2D solver expects. MUST run BEFORE buildMeshTopology
    // so all derived geometry (areas, edge lengths, centroids, midpoint Z) is
    // computed in SI. No-op for SI projects (factor 1.0). Coupling areas given
    // in the .inp are project-length² and scale by the squared factor.
    //
    // Skipped entirely when the producer declared `;; UNITS: SI (m)` on the
    // mesh file (options_.mesh_units_si == true): the values are already SI
    // and applying the factor a second time would scale the mesh down by
    // 0.3048 on US-FLOW_UNITS projects.  Driven by mesh_to_si (FLOW_UNITS),
    // NOT the coupling factors above, which describe the always-feet 1D side.
    if (!options_.mesh_units_si && !options_.mesh_scaled_to_si && mesh_to_si != 1.0) {
        const double f = mesh_to_si;
        const double f2 = f * f;
        for (auto& v : mesh_.vx)
            v *= f;
        for (auto& v : mesh_.vy)
            v *= f;
        for (auto& v : mesh_.vz)
            v *= f;
        for (auto& a : mesh_.vert_coupling_area)
            a *= f2;
        for (auto& a : mesh_.tri_coupling_area)
            a *= f2;
        for (auto& r : mesh_.tri_couplings)
            r.area *= f2;
        // INIT_DEPTH shares the mesh's vertical datum (it is a depth above the
        // bed), so it converts with the same factor and under the same guards
        // as vz — otherwise a US-unit deck's authored depth is read as metres.
        for (auto& d : mesh_.tri_init_depth)
            d *= f;
        // [2D_INITIAL_HGL] is an elevation on the vz datum (NaN = unset stays NaN).
        mesh_.tri_init_hgl.transform([f](double h) { return h * f; });
        options_.mesh_scaled_to_si = true;
    }

    // Connectivity must be checked BEFORE the topology build: buildMeshTopology
    // indexes vx/vy/vz by every cell's vertex ids, and validateMesh (which also
    // range-checks them) needs the areas that build computes. A deck whose
    // [2D_TRIANGLES]/[2D_QUADS] row names a vertex [2D_VERTICES] never defined
    // read past the vertex arrays here (found by fuzz_inp_open, 2026-11-24).
    // The heat-preview path in openswmm_mesh_heat_impl.cpp already does this.
    {
        const int nv_total = mesh_.n_vertices();
        for (int t = 0; t < mesh_.n_triangles(); ++t) {
            const int nv = mesh_.cell_vertex_count(t);
            if (nv != 3 && nv != 4)
                throw std::runtime_error("2D mesh validation failed: Cell " + std::to_string(t) +
                                         " has unsupported vertex count " + std::to_string(nv));
            for (int k = 0; k < nv; ++k) {
                const int v = mesh_.cell_vertex(t, k);
                if (v < 0 || v >= nv_total)
                    throw std::runtime_error(std::string("2D mesh validation failed: ") +
                                             (nv == 4 ? "Quad " : "Triangle ") + std::to_string(t) +
                                             " has out-of-range vertex index " + std::to_string(v) +
                                             " (mesh has " + std::to_string(nv_total) +
                                             " vertices)");
            }
        }
    }

    // Build mesh topology (neighbours, edge geometry, areas)
    buildMeshTopology(mesh_);

    // Validate mesh
    auto err = validateMesh(mesh_);
    if (!err.empty()) {
        throw std::runtime_error("2D mesh validation failed: " + err);
    }

    // [2D_REFINEMENT] (AMR A2'): attach the tree and compare its closure to the cells. A
    // tree that does not match is reported once and ignored; the run uses the authored mesh
    // either way.
    refinement_valid_ = false;
    std::string refinement_why;
    if (mesh_.has_refinement()) {
        refinement_why = refinementMismatch(mesh_);
        if (refinement_why.empty())
            refinement_valid_ = true;
        else
            ctx.warnings.push_back("WARNING: [2D_REFINEMENT] ignored: " + refinement_why);
    }
    // AMR DYNAMIC (plan §3.2): the authored mesh is the finest, the run coarsens from it by the
    // tree, so the tree must be there and match. Quads and the two-stage RK2 scheme are outside
    // this release (HANCOCK order 2 runs: a fresh marcher recomputes its gradients); the
    // optional momentum physics hold per-cell state the transfer does not carry.
    amr_dynamic_ = false;
    forest_.reset();
    run_ = RunMesh{};
    authored_run_ = RunMesh{};
    amr_level_authored_.clear();
    amr_publish_error_.clear();
    amr_stats_ = AmrStats{};
    amr_batches_ = 0;
    amr_force_ = 0;
    amr_force_alternate_ = false;
    amr_force_coarsen_ = false;
    amr_infil_rate_.clear();
    amr_applied_run_.clear();
    published_stale_ = false;
    solver_announced_ = false;
    if (options_.amr != 0 && amr_checkpointed_)
        ctx.warnings.push_back("[2D_OPTIONS] AMR DYNAMIC stands down: this run keeps engine "
                               "checkpoints, which run the mesh as authored, so it runs as AMR "
                               "OFF does.");
    if (options_.amr != 0 && !amr_checkpointed_) {
        if (!refinement_valid_)
            throw std::runtime_error(
                "[2D_OPTIONS] AMR DYNAMIC needs a [2D_REFINEMENT] tree whose closure is "
                "[2D_TRIANGLES]: " +
                (mesh_.has_refinement() ? refinement_why
                                        : std::string("the mesh has no [2D_REFINEMENT] section")) +
                ". Mesh with the hierarchical refinement method, or set AMR OFF.");
        if (mesh_.n_quads() != 0)
            throw std::runtime_error("[2D_OPTIONS] AMR DYNAMIC runs on all-triangle meshes.");
        if (options_.rk2Stages())
            throw std::runtime_error(
                "[2D_OPTIONS] AMR DYNAMIC runs RECONSTRUCTION_ORDER 2 with ORDER2_TIME_SCHEME "
                "HANCOCK only: RK2's two-stage bookkeeping is not carried across an adapt. Set "
                "ORDER2_TIME_SCHEME HANCOCK or RECONSTRUCTION_ORDER 1.");
        if (options_.momentumPhysics())
            throw std::runtime_error("[2D_OPTIONS] AMR DYNAMIC does not run with Coriolis, "
                                     "turbulence or wall drag.");
    }

    // Build pseudo-Laplacian vertex reconstruction stencils
    buildVertexStencils(mesh_);

    // Fold the OPENSWMM_2D_RAINFALL_MODE env override into options_ (outside the
    // OPENSWMM_HAS_2D block — rainfall is applied whether or not the 2D solver
    // is compiled). Mirrors the OPENSWMM_2D_MOMENTUM override below.
    if (const char* rm = std::getenv("OPENSWMM_2D_RAINFALL_MODE")) {
        if (std::strcmp(rm, "system") == 0)
            options_.rainfall_mode = RainfallMode::SYSTEM;
        else if (std::strcmp(rm, "natural") == 0)
            options_.rainfall_mode = RainfallMode::NATURAL_NEIGHBOUR;
        else if (std::strcmp(rm, "nearest") == 0)
            options_.rainfall_mode = RainfallMode::NEAREST_NEIGHBOUR;
        else if (std::strcmp(rm, "none") == 0)
            options_.rainfall_mode = RainfallMode::NONE;
    }

    // Fold the remaining env override into options_ per run (used to be a
    // function-local static cache — process-lifetime, wrong for multi-model /
    // library use). Behavior-neutral when the env var is unset.
    if (const char* s = std::getenv("OPENSWMM_2D_FLUX_DH_EPS")) {
        const double v = std::atof(s);
        if (v >= 0.0)
            options_.flux_dh_eps = v;
    }

    // Precompute the static rainfall-interpolation weights. Gage POSITIONS are
    // fixed for the run, so the natural-neighbour / IDW weights are built once
    // here and only the per-step gage VALUES vary (see updateRainfall). The
    // [SYMBOLS] gage coords are in project map units; mesh_to_si brings them into
    // the SI mesh frame the centroids now live in. Rebuilds cleanly, so a
    // repeated initialize() is idempotent.
    interp_.build(mesh_.tri_cx, mesh_.tri_cy, ctx.spatial.gage_x, ctx.spatial.gage_y, ctx.n_gages(),
                  mesh_to_si,
                  options_.rainfall_mode == RainfallMode::NEAREST_NEIGHBOUR
                      ? RainfallInterpolator::Method::NearestNeighbour
                      : RainfallInterpolator::Method::NaturalNeighbour);
    if (options_.rainfall_mode == RainfallMode::NATURAL_NEIGHBOUR ||
        options_.rainfall_mode == RainfallMode::NEAREST_NEIGHBOUR) {
        const auto& d = interp_.diagnostics();
        if (d.unlocated || d.invalid || d.duplicates)
            ctx.warnings.push_back("2D rainfall gages: " + std::to_string(d.unlocated) +
                                   " without a location (0,0), " + std::to_string(d.invalid) +
                                   " invalid coordinates, " + std::to_string(d.duplicates) +
                                   " duplicate locations (first gage retained).");
        if (!interp_.ready())
            ctx.warnings.push_back("2D rainfall: no located gages; using the uniform system mean.");
        if (d.idwCells)
            ctx.warnings.push_back("2D rainfall: inverse-distance fallback used for " +
                                   std::to_string(d.idwCells) +
                                   " cells outside the gage hull or with degenerate weights.");
    }
    tag_rain_ = resolveTagRain(ctx, mesh_);
    for (const auto& row : ctx.rainfall_2d) {
        bool used = false;
        for (std::size_t i = 0; !used && i < mesh_.tri_tag.size(); ++i)
            used = mesh_.tri_tag[i] == row.tag;
        if (!used)
            throw std::runtime_error("[2D_RAINFALL] tag '" + row.tag + "' is on no mesh cell.");
    }

    // Resolve deferred coupling node names → indices
    for (int v = 0; v < mesh_.n_vertices(); ++v) {
        auto& name = mesh_.vert_coupled_node_name[v];
        if (name.empty())
            continue;

        int node_idx = ctx.node_names.find(name);
        if (node_idx >= 0) {
            mesh_.vert_coupled_node[v] = node_idx;
        } else {
            throw std::runtime_error("2D vertex " + std::to_string(v) +
                                     " coupled to unknown node '" + name + "'");
        }
    }

    // Cell couplings — the row vector is the source of truth (repeated-row
    // [2D_TRIANGLE_NODE_MAP]; several nodes may share one triangle). Paths
    // that still author only the legacy per-triangle arrays (GeoPackage
    // reader, direct writes) are folded in by synthesising rows first.
    if (mesh_.tri_couplings.empty()) {
        for (int t = 0; t < mesh_.n_triangles(); ++t) {
            const bool named = !mesh_.tri_coupled_node_name[t].empty();
            const bool indexed = mesh_.tri_coupled_node[t] >= 0;
            if (!named && !indexed)
                continue;
            MeshData::TriCouplingRow row;
            row.tri = t;
            row.node = indexed ? mesh_.tri_coupled_node[t] : -1;
            row.node_name = mesh_.tri_coupled_node_name[t];
            row.cd = mesh_.tri_coupling_cd[t];
            row.cd_set = true; // the arrays carry an explicit value
            row.area = mesh_.tri_coupling_area[t];
            mesh_.tri_couplings.push_back(std::move(row));
        }
    }

    for (auto& row : mesh_.tri_couplings) {
        if (row.node < 0) {
            if (row.node_name.empty())
                continue;
            int node_idx = ctx.node_names.find(row.node_name);
            if (node_idx < 0) {
                throw std::runtime_error("2D triangle " + std::to_string(row.tri) +
                                         " coupled to unknown node '" + row.node_name + "'");
            }
            row.node = node_idx;
        }
        // Mirror into the legacy arrays (last row wins) so the existing
        // getter API and the GeoPackage writer keep working for the
        // single-coupling case.
        mesh_.tri_coupled_node[row.tri] = row.node;
        mesh_.tri_coupling_cd[row.tri] = row.cd;
        mesh_.tri_coupling_area[row.tri] = row.area;
    }

    // Initialize surface state
    state_.resize(mesh_.n_triangles(), mesh_.n_vertices());

    // Drain pending [2D_BOUNDARY_CONDITIONS] / [2D_EDGE_CONVEYANCE] rows into
    // BoundaryData / mesh edge slots (sizes boundary_, flips the drained flag).
    drainPendingRows();

    // Constant stage heads / flow discharges just re-drained from the
    // authored rows are in project display units — bring them into SI.
    // TS-driven entries (tseries slot == -2, name pending) are excluded:
    // their value is overwritten from the table each step and scaled at
    // lookup time; rating-curve discharges are likewise resolved per step.
    // NOT guarded across initializes: drainPendingRows() above re-defaults
    // boundary_ and re-applies the AUTHORED (display-unit) rows every time,
    // so scaling once per drain IS exactly-once per value — a scaled-once
    // flag here made a repeated initialize() revert the constants to their
    // raw authored numbers (drain re-applied them, the guard skipped the
    // rescale) and the writer then divided the raw flow a second time.
    for (int idx = 0; idx < boundary_.size(); ++idx) {
        const auto bt = static_cast<BoundaryType>(boundary_.edge_bc_type[idx]);
        if (bt == BoundaryType::SPECIFIED_STAGE && boundary_.edge_bc_tseries[idx] == -1)
            boundary_.edge_bc_head[idx] *= bc_stage_scale_;
        else if (bt == BoundaryType::SPECIFIED_FLOW && boundary_.edge_bc_flow_tseries[idx] == -1)
            boundary_.edge_bc_flow[idx] *= bc_flow_scale_;
    }
    // Tells the writers to divide edge_bc_flow back to display units.
    options_.bc_flow_to_si_applied = bc_flow_scale_;

    // A NORMAL_FLOW edge with zero bed slope produces zero Manning flux —
    // it silently behaves as a Wall (no auto-compute from bed geometry
    // exists). Warn once with a count so the authored intent isn't lost.
    {
        int n_zero_slope = 0;
        for (std::size_t i = 0; i < boundary_.edge_bc_type.size(); ++i) {
            if (boundary_.edge_bc_type[i] == static_cast<int8_t>(BoundaryType::NORMAL_FLOW) &&
                boundary_.edge_bed_slope[i] == 0.0)
                ++n_zero_slope;
        }
        if (n_zero_slope > 0) {
            ctx.warnings.push_back("WARNING: " + std::to_string(n_zero_slope) +
                                   " 2D NORMAL_FLOW boundary edge(s) have zero bed slope "
                                   "(PARAM_1) — Manning outflow is zero, so they behave as "
                                   "WALL edges. Author a non-zero slope to enable outflow.");
        }
    }

    // AMR DYNAMIC: attach the forest and the identity run mesh here, after every authored
    // column, row and boundary slot has landed and before the water is seeded.
    if (options_.amr != 0 && !amr_checkpointed_)
        amrAttach(ctx, mesh_to_si);

    // Set initial heads from ground elevation plus the per-triangle
    // [2D_TRIANGLES] INIT_DEPTH column (default 0 = dry). FLAT: the bed
    // centroid. VFR: the closure's dry anchor η(V=0) — chosen so the
    // solver's head → volume seeding returns exactly V = 0 for every dry
    // cell; nonzero initial depths seed the corresponding volume and are
    // captured as initial storage by the mass-balance ledger below.
    //
    // A cell with a [2D_INITIAL_HGL] elevation starts from that instead: the
    // elevation is converted to the closure's mean depth, which is 0 for an
    // HGL at or below the cell invert, so such a cell seeds exactly like a
    // dry INIT_DEPTH 0 cell (depths are clamped at the bed, never negative).
    int n_hgl = 0, n_hgl_wet = 0;
    for (int i = 0; i < mesh_.n_triangles(); ++i) {
        double d = mesh_.tri_init_depth[i];
        if (std::isfinite(mesh_.tri_init_hgl[i])) {
            d = meanDepthFromHead(mesh_, options_, i, mesh_.tri_init_hgl[i]);
            ++n_hgl;
            if (d > 0.0)
                ++n_hgl_wet;
        }
        state_.head[i] = headFromMeanDepth(mesh_, options_, i, d);
        // Volume is the marcher's primary state (reconstructAll derives
        // head/depth from it) — seed it directly; mean-depth * area holds
        // for both FLAT and VFR closures by definition of the mean depth.
        state_.volume[i] = d * mesh_.tri_area[i];
    }
    if (n_hgl > 0 && n_hgl_wet == 0) {
        ctx.warnings.push_back("WARNING: [2D_INITIAL_HGL] is at or below the bed of all " +
                               std::to_string(n_hgl) +
                               " cell(s) it is prescribed for; they start dry. Check the "
                               "elevation datum and units.");
    }
    // Seed the vertex heads once from the dry cell heads: the all-vertex pass
    // now runs per accepted window (not per RHS eval), so pre-first-window
    // consumers (output snapshots, first inject) must not read zeros.
    reconstructVertexHeads(mesh_, state_, options_.num_threads);

    // The coupling points, resolved for this mesh (an AMR DYNAMIC adapt resolves them again).
    resolveCouplingPoints(ctx, /*announce=*/true);

    // Auto-align ponded storage on 2D-coupled junctions with the 2D surface.
    //
    // A coupled junction must be able to surcharge above its crown so the 1D
    // HGL tracks the overlying 2D water surface and the spill/inlet exchange
    // can fire. The dynamic-wave solver only lets a node pond above the crown
    // when it has a non-zero ponded_area, so instead of zeroing it (which
    // pinned the HGL at the crown and disabled junction spill — see
    // docs/1D_2D_COUPLING_GATE_REVIEW.md §6 C3a) we OVERRIDE ponded_area with
    // the footprint of the surrounding 2D cells (median-dual area), and flag
    // the node in ctx.coupled_node so setNodeDepth treats it as pond-capable
    // regardless of the global ALLOW_PONDING option.
    //
    // Outfalls are excluded: they couple through a prescribed tailwater head
    // BC (updateOutfallBoundaries / setAllOutfallDepths), not surface ponding.
    //
    // Tradeoff: the 1D pond and the stencil 2D cells represent the same near-
    // manhole surface, so storage there is double-counted; the median-dual
    // share (Σ incident tri_area / 3) keeps that area minimal, and a real
    // flood spreads onto the broader mesh (cells beyond the stencil), which
    // stays single-counted.
    ctx.coupled_node.assign(static_cast<std::size_t>(ctx.n_nodes()), std::uint8_t{0});
    {
        const auto n = static_cast<std::size_t>(ctx.n_nodes());
        ctx.coupled_lid_sealed.assign(n, SimulationContext::kLidOpen);
        ctx.coupled_blowout_remaining.assign(n, -1.0);
        ctx.coupled_blowout_count.assign(n, 0);
        ctx.coupled_time_blown.assign(n, 0.0);
        ctx.coupled_first_blowout.assign(n, 0.0);
        ctx.coupled_spill_asked.assign(n, 0.0);
        ctx.coupled_spill_withheld.assign(n, 0.0);
        ctx.coupled_spill_capped_steps.assign(n, 0);
        ctx.coupled_spill_first_capped.assign(n, 0.0);
        ctx.coupled_blowout_duration.assign(n, 0.0);
        ctx.coupled_lid_release.assign(n, 0.0);
        ctx.coupled_lid_nodes.clear();
    }

    // 2D cell areas are SI m²; 1D ponded_area is 1D-internal ft² (the engine
    // works in feet for every project). No dedicated area factor exists, so
    // convert by squaring the length factor (len_2d_to_1d² ≈ 10.764).
    const double area_2d_to_1d = options_.len_2d_to_1d * options_.len_2d_to_1d;

    // Largest conduit area at each node, SI m²: the exchange-area sanity warning below.
    const std::vector<double> a_pipe_max_m2 = largestConduitAreaM2(ctx, options_);

    for (const auto& cp : coupling_points_) {
        if (cp.is_outfall)
            continue;
        auto ni = static_cast<std::size_t>(cp.node_idx);
        const double a_pipe_max = a_pipe_max_m2[ni];

        // First time we touch this node: warn about any overridden user values
        // and reset ponded_area before accumulating the auto footprint. A node
        // mapped to several vertices accumulates each vertex's share (the
        // `else` below just adds for subsequent coupling points).
        if (!ctx.coupled_node[ni]) {
            const auto& nname = ctx.node_names.name_of(cp.node_idx);
            // A surcharge depth seals a covered structure's lid: no ponding and no exchange until
            // the head reaches rim + SurDepth (updateSealedLids). An OPEN structure has no lid, so
            // its SurDepth is ignored, as every coupled node's was before sealed lids.
            const bool open_structure =
                nodecoupling2d::effectiveType(ctx, cp.node_idx) == NodeCoupling2DType::OPEN;
            if (ctx.nodes.sur_depth[ni] > 0.0 && open_structure) {
                ctx.warnings.push_back("WARNING: 2D-coupled node '" + nname +
                                       "' has SurDepth > 0 — ignored: an OPEN structure has no "
                                       "lid, so the node ponds and exchanges at the rim "
                                       "(invert + full_depth).");
            } else if (ctx.nodes.sur_depth[ni] > 0.0) {
                ctx.coupled_lid_sealed[ni] = SimulationContext::kLidSealed;
                ctx.coupled_lid_nodes.push_back(cp.node_idx);
                double duration = options_.coupling_blowout_duration;
                if (const int row = ctx.node_coupling_2d.row_of(cp.node_idx); row >= 0) {
                    const double v = ctx.node_coupling_2d.params[static_cast<std::size_t>(
                        row)][static_cast<std::size_t>(NodeCoupling2DKey::BLOWOUT_DURATION)];
                    if (!std::isnan(v))
                        duration = v;
                }
                ctx.coupled_blowout_duration[ni] = duration;
            }
            if (ctx.nodes.ponded_area[ni] > 0.0) {
                ctx.warnings.push_back("WARNING: 2D-coupled node '" + nname +
                                       "' has ponded_area > 0 — it is being overridden with the "
                                       "surrounding 2D-cell footprint so the 1D HGL stays "
                                       "aligned with the 2D surface.");
            }
            ctx.nodes.ponded_area[ni] = 0.0;
            ctx.coupled_node[ni] = std::uint8_t{1};

            // Exchange-area sanity: an exchange area far larger than any
            // conduit the node connects to lets the orifice inject water much
            // faster than the pipe can convey it — the node then fills within
            // a window and spills straight back (drain/spill churn: spiky
            // lateral inflows, large node continuity "errors", and 2D solver
            // grind at the coupling stencils). Skipped when no conduit area is
            // resolved yet (a_max == 0) — the guard, not the warning, is load-
            // bearing. A WEIR_ORIFICE point is sized by its physical structure
            // (a manhole is routinely 10–16× its pipe's area), not by this
            // map-row AREA, so the heuristic does not apply to it.
            if (cp.law == static_cast<int8_t>(CouplingLaw2D::ORIFICE) && a_pipe_max > 0.0 &&
                cp.area > 10.0 * a_pipe_max) {
                char abuf[320];
                std::snprintf(abuf, sizeof(abuf),
                              "WARNING: 2D-coupled node '%s' has exchange AREA %.3f m² — "
                              "%.0fx the largest connected conduit area (%.4f m²). The "
                              "orifice can inject far more than the pipe can convey; "
                              "expect the node to fill and spill back each window. "
                              "Consider AREA ~ the inlet/barrel area.",
                              nname.c_str(), cp.area, cp.area / a_pipe_max, a_pipe_max);
                ctx.warnings.push_back(abuf);
            }
        }

        // Median-dual footprint of the cells around the coupling point (SI m²).
        double foot_m2 = 0.0;
        if (cp.vertex_idx >= 0) {
            const int s = mesh_.vert_stencil_ptr[cp.vertex_idx];
            const int e = mesh_.vert_stencil_ptr[cp.vertex_idx + 1];
            // Each cell contributes ~1/nv of its area per vertex (1/3 for a
            // triangle, 1/4 for a quad). Triangle-only meshes keep the
            // historical Σ/3 arithmetic exactly.
            double foot_tri = 0.0, foot_quad = 0.0;
            for (int k = s; k < e; ++k) {
                const int c = mesh_.vert_stencil_idx[k];
                if (mesh_.cell_vertex_count(c) == 4)
                    foot_quad += mesh_.tri_area[c];
                else
                    foot_tri += mesh_.tri_area[c];
            }
            foot_m2 = foot_tri / 3.0 + foot_quad / 4.0;
        } else {
            foot_m2 = mesh_.tri_area[cp.cell_idx];
        }
        ctx.nodes.ponded_area[ni] += foot_m2 * area_2d_to_1d;
    }

    // Above-rim pond of the coupled junctions (plan §4.2). FOOTPRINT with no
    // rim band is the legacy step onto ponded_area: nothing is published and
    // the dynamic wave is untouched. Otherwise the pond area ramps in over the
    // band ABOVE the rim, and is the footprint (FOOTPRINT), the chamber
    // (CHAMBER), or relaxes from the chamber toward the wet footprint
    // (TRACKING, updated each routing step in updateTrackingPonds).
    buildNodeCoupling(ctx, /*announce=*/true);

    // C3b: vertical-datum-consistency guard for 1D↔2D coupling.
    //
    // computeCouplingExchange forms its driving head as dh = h_2d - h_1d,
    // directly subtracting the 1D node head (invert + depth, converted from the
    // engine's internal feet) from the 2D surface elevation (mesh bed + depth,
    // SI metres). That is only physical when the 2D mesh and the 1D inverts
    // share one vertical datum. If they don't — e.g. a model whose 1D geometry
    // was silently rescaled (a repeated metre↔foot save round-trip inflates the
    // inverts AND MaxDepth together) — the node's ground sits far from the 2D
    // surface, dh is dominated by the datum offset, and the coupling drives a
    // spurious exchange (it can drown an outfall under tens of metres of phantom
    // tailwater and back the 1D network up, wrecking 1D continuity).
    //
    // We can't safely auto-correct (the true offset is unknown), so warn with
    // the numbers. Test the node ground (rim = invert + full_depth) against the
    // 2D mesh's own elevation envelope — the un-rescaled reference. The margin
    // scales with the mesh relief, never with the node depth (the same
    // corruption inflates the depth, so it can't be trusted as a yardstick).
    if (!mesh_.vz.empty()) {
        const double ft_to_m = options_.len_1d_to_2d; // 0.3048 (1D feet → SI)
        double zmin = mesh_.vz[0], zmax = mesh_.vz[0];
        for (double z : mesh_.vz) {
            zmin = std::min(zmin, z);
            zmax = std::max(zmax, z);
        }
        const double margin = std::max(10.0, 10.0 * (zmax - zmin)); // metres
        for (const auto& cp : coupling_points_) {
            auto ni = static_cast<std::size_t>(cp.node_idx);
            const double bed_z =
                (cp.vertex_idx >= 0) ? mesh_.vz[cp.vertex_idx] : mesh_.tri_cz[cp.cell_idx];
            const double rim_m = (ctx.nodes.invert_elev[ni] + ctx.nodes.full_depth[ni]) * ft_to_m;
            if (rim_m < zmin - margin || rim_m > zmax + margin) {
                char buf[512];
                std::snprintf(buf, sizeof(buf),
                              "WARNING: 2D-coupled node '%s' is on a different vertical "
                              "datum than the 2D mesh: node ground (invert+MaxDepth) = "
                              "%.2f m, but the mesh spans %.2f..%.2f m (bed = %.2f m at "
                              "the coupling cell) — a ~%.1f m offset. The coupling head "
                              "dh = h_2d - h_1d is dominated by this offset and will "
                              "drive a spurious exchange (it can drown an outfall or back "
                              "the 1D network up). Check that the 1D inverts/MaxDepth and "
                              "the 2D mesh elevations use the same datum and units.",
                              ctx.node_names.name_of(cp.node_idx).c_str(), rim_m, zmin, zmax, bed_z,
                              rim_m - bed_z);
                ctx.warnings.push_back(buf);
            }
        }
    }

    // Resolve the OpenMP thread count for the serial-CPU 2D solver's
    // per-cell / per-vertex loops. Mirror DWSolver::setNumThreads: honour the
    // global THREADS option (0 = all cores), cap at the available threads, and
    // single-thread small meshes where fork/join overhead would dominate (the
    // 2D work unit is the triangle, so gate on n_triangles like dynwave gates
    // on its link count). Resolved here once because the topology is final and
    // it must be set whether or not OPENSWMM_HAS_2D — the post-step diagnostic
    // loops (computeCellContinuity / computeFaceVelocity / update_statistics)
    // read options_.num_threads outside the OPENSWMM_HAS_2D block below.
#if defined(SWMM_USE_OPENMP)
    // Same resolution rules as the 1D solvers (threadinfo::twoDThreads): 0 =
    // auto, N honoured exactly with warnings; the triangle gate still applies.
    thread_warnings_.clear();
    options_.requested_threads = ctx.options.num_threads;
    options_.num_threads =
        threadinfo::twoDThreads(ctx.options.num_threads, mesh_.n_triangles(), &thread_warnings_);
#else
    options_.num_threads = 1;
#endif

    // Attach the per-edge boundary conditions to the state so the flux kernels
    // (CPU and Kokkos explicit marchers) apply them at boundary
    // edges instead of walling them. Non-owning: boundary_ outlives state_.
    state_.boundary = &boundary_;

    // Seed output gradients for the initial output/API state. Vertex-head
    // timing is left on the solver RHS path to preserve coupling behaviour.
    refreshOutputGradients(mesh_, state_, options_);

#ifdef OPENSWMM_HAS_2D
    // The explicit marcher IS a local-inertial scheme: it owns state_.edge_flux
    // (prognostic q projection + availability-clamped boundary fluxes), so the
    // router never recomputes edge fluxes post-advance.

    // Outfall batch ledger and per-routing-step donor reservations.
    window_outfall_accum_.assign(coupling_points_.size(), 0.0);
    outfall_exchange_.initialize(mesh_, coupling_points_, ctx);

    // Subcatchments that deliver straight to cells ([2D_SUBCATCHMENT_CELL_MAP]). The rows are
    // resolved again here, so edits made since the model opened are seen, then built against
    // the mesh's holes in SI coordinates (polygons scale by the mesh's factor).
    if (!mesh_.subcatch_cells.empty())
        if (const auto errors = SubcatchCells::validate(ctx, mesh_); !errors.empty())
            throw std::runtime_error(errors.front());
    if (auto error = subcatch_cells_.build(ctx, mesh_, options_.mesh_to_si_factor); !error.empty())
        throw std::runtime_error(error);
    outfall_state_changed_ = false;
    pinned_edits_uploaded_ = false;

    // Construct the time integrator: the Kokkos marcher plugin when installed
    // and eligible (OPENSWMM_2D_BACKEND policy + small-mesh gate), else the
    // serial ExplicitInertialSolver.
    // S1 (overland transport): size the species state BEFORE the solver
    // initialises, since the marcher sizes its face accumulators from it.
    // Rows are the [POLLUTANTS] species only in S1; age, temperature and MSX
    // rows arrive with S4 in the 1D engines' row order. Initial mass is zero
    // — a `[2D_INITIAL_QUALITY]` surface is S2's — so a deck with pollutants
    // and no 2D initial quality starts clean and stays clean until S2/S3
    // give rainfall, boundaries and the coupling their concentrations.
    // Sized to zero (transport off) when the model carries no pollutants or
    // quality is ignored, so hydrodynamics-only models allocate nothing.
    {
        // S4: the 1D engines' row layout, verbatim (ArdEngine::initialize is
        // the reference): pollutants, MSX species (when a reactions component
        // is active and declares no WALL species — the same fallback the ARD
        // engine takes, with the same warning), the reserved age row, the
        // reserved temperature row LAST. IGNORE_QUALITY turns off the
        // pollutant and MSX rows only: age and temperature are their own
        // options, exactly as on the 1D side.
        // E2: the class enables come from the one policy (TransportPolicy:
        // the 1D rule plus the [2D_OPTIONS] TRANSPORT_* keys); the row order
        // is the canonical SpeciesRegistry order (pollutants, MSX, age,
        // temperature) that ArdEngine also uses. Same values as the pre-E2
        // inline derivation whenever no TRANSPORT_* key is set.
        const transport::ClassEnables en = transport::surface2DEnables(ctx);
        if (!ctx.options.ignore_quality && options_.transport_msx &&
            transport::ardReactionsActive(ctx) && en.msx_has_wall) {
            ctx.warnings.push_back("2D transport: WALL species have no transport semantics on "
                                   "the surface yet — MSX rows are not carried on the mesh "
                                   "(the LEGACY element-local binding still runs them in 1D).");
        }
        const transport::RowLayout L = transport::canonicalRows(ctx, en);
        const int np = L.n_pollut;
        const int nm = L.n_msx;
        const int na = en.age ? 1 : 0;
        const int nt = en.temperature ? 1 : 0;
        const int ns = L.ns;
        state_.transport.resize(ns, mesh_.n_triangles(),
                                static_cast<int>(node_coupling_points_.size()));
        auto& tr = state_.transport;
        tr.n_pollut = np;
        tr.n_msx = nm;
        tr.age_row = L.age_row;
        tr.temp_row = L.temp_row;
        tr.row_names = L.names;
        (void)na;
        (void)nt;
        ctx.nodes.coupling_tuple_age = (tr.age_row >= 0);
        ctx.nodes.coupling_tuple_temp = (tr.temp_row >= 0);
        // See the coupling exchange booking; set again on every window it queues.
        ctx.nodes.coupling_gross = tr.n_species > 0 && !live_passive_exchange_ &&
                                   !peer_passive_exchange_ &&
                                   ctx.options.routing_model != RoutingModel::FV;
        if (tr.active()) {
            // S4: the temperature row starts at the INITIAL_STATE source
            // temperature (H1's convention for water in the network at t=0),
            // as temperature-volume; age starts at 0. [2D_INITIAL_QUALITY]
            // below may override either by name.
            if (tr.temp_row >= 0) {
                const double t0 = ctx.heat_config.source_temp(HeatSource::INITIAL_STATE, -1);
                for (int c = 0; c < tr.n_cells; ++c)
                    tr.cell_mass[tr.idx(tr.temp_row, c)] = t0 * state_.volume[c];
            }
            // S3: outfall discharge onto the mesh carries the outfall's
            // concentration through a per-cell mass-rate density that
            // scatters exactly as coupling_flux does. Sized only when an
            // outfall point exists; junction spill is booked live instead.
            if (std::any_of(coupling_points_.begin(), coupling_points_.end(),
                            [](const CouplingPoint& c) { return c.is_outfall; }))
                tr.coupling_src.assign(static_cast<std::size_t>(ns) *
                                           static_cast<std::size_t>(mesh_.n_triangles()),
                                       0.0);
            // S2: rainfall carries the [POLLUTANTS] rain concentration —
            // the same column the 1D runoff path uses, so a species that rains
            // in at 10 mg/L on a subcatchment rains in at 10 mg/L on the mesh.
            // S4: age rains in at 0 (new water), the temperature row at the
            // RAINFALL source temperature. Multispecies Phase 2: reaction
            // species rain in at their [REACTION_RAINFALL] concentration
            // (0 when absent, as before).
            tr.rain_conc.assign(static_cast<std::size_t>(ns), 0.0);
            for (int p = 0; p < np; ++p)
                tr.rain_conc[static_cast<std::size_t>(p)] =
                    ctx.pollutants.c_rain[static_cast<std::size_t>(p)];
            for (int m = 0; m < tr.n_msx; ++m)
                if (static_cast<std::size_t>(m) < ctx.reactions.rain_conc.size())
                    tr.rain_conc[static_cast<std::size_t>(tr.n_pollut + m)] =
                        ctx.reactions.rain_conc[static_cast<std::size_t>(m)];
            if (tr.temp_row >= 0)
                tr.rain_conc[static_cast<std::size_t>(tr.temp_row)] =
                    ctx.heat_config.source_temp(HeatSource::RAINFALL, -1);
            // S2: [2D_BOUNDARY_QUALITY] rows, species resolved by name here;
            // the edge slot is resolved by the solver against its own
            // boundary-edge list at initialize (it owns that list).
            for (const auto& r : pending_bq_rows_) {
                if (r.tri < 0 || r.tri >= mesh_.n_triangles())
                    throw std::runtime_error("[2D_BOUNDARY_QUALITY] TRI " + std::to_string(r.tri) +
                                             " is off the mesh (" +
                                             std::to_string(mesh_.n_triangles()) + " triangles).");
                const int sp = tr.rowIndex(r.species); // S4: any carried row
                if (sp < 0)
                    throw std::runtime_error("[2D_BOUNDARY_QUALITY] unknown species '" + r.species +
                                             "' — declare it in [POLLUTANTS] / the reactions "
                                             "component, or name __WATER_AGE__ / __TEMPERATURE__ "
                                             "with that option on.");
                if (!std::isfinite(r.conc) || (r.conc < 0 && !tr.signedRow(sp)))
                    throw std::runtime_error(
                        "[2D_BOUNDARY_QUALITY] negative values require the active temperature row; all values must be finite.");
                // S4b: the age row is authored in HOURS like the 1D
                // [INITIAL_QUALITY] / water-age sources and carried in
                // seconds internally (D-A21).
                const double conc = (sp == tr.age_row) ? r.conc * 3600.0 : r.conc;
                tr.bc_quality_rows.push_back({MeshData::slot(r.tri, r.edge), sp, conc});
            }
        } else if (!pending_bq_rows_.empty()) {
            throw std::runtime_error("[2D_BOUNDARY_QUALITY] rows are present but the model carries "
                                     "no transported species ([POLLUTANTS] empty or IGNORE_QUALITY "
                                     "set), so they could carry nothing.");
        }
        // S4: the node row-value publisher the marcher and the outfall
        // injector read (spill / discharge arrive at the NODE's values).
        material_publisher_ms_ = -1;
        node_row_conc_.assign(
            static_cast<std::size_t>(ns) * static_cast<std::size_t>(ctx.n_nodes()), 0.0);
        state_.node_row_conc = &node_row_conc_;
    }
    spill_owed_.clear();
    spill_credited_.clear();
    spill_unapplied_.clear();
    spill_unapplied_warned_ = false;
    fv_pending_ = {};
    fv_due_ = {};
    fv_unapplied_.clear();
    fv_unapplied_warned_ = false;
    fv_in_step_ = false;
    seepage_deferred_.clear();
    seepage_conc_.clear();
    // Roof subcatchments mapped to cells wash their pollutants off onto the cells, on the
    // mesh's pollutant rows, through the species coupling source.
    if (subcatch_cells_.active() && ctx.n_pollutants() > 0 && !ctx.options.ignore_quality) {
        auto& tr = state_.transport;
        if (tr.n_pollut != ctx.n_pollutants())
            throw std::runtime_error(
                "[2D_SUBCATCHMENT_CELL_MAP] subcatchments wash their pollutants off onto 2D "
                "cells, so the mesh must carry them: remove TRANSPORT_POLLUTANTS NO from "
                "[2D_OPTIONS].");
        if (tr.coupling_src.empty())
            tr.coupling_src.assign(static_cast<std::size_t>(tr.n_species) *
                                       static_cast<std::size_t>(mesh_.n_triangles()),
                                   0.0);
        subcatch_cells_.enableWashoff(tr.n_pollut);
    }

    // S7: cell coverages → buildup / washoff / sweeping. Resolved here, once
    // the rows (species layout) and the mesh (tags, areas) are final; an
    // "ERROR" diagnostic is fatal exactly like a bad [2D_INITIAL_QUALITY]
    // row, the rest are warnings (inert under RAINFALL_MODE NONE, the
    // double-counting notice). The marcher accumulates each cell's outflow
    // only while `cell_runoff_vol` is sized.
    if (surface_quality_.authored()) {
        auto diags = surface_quality_.resolve(ctx, mesh_, state_.transport, options_);
        for (auto& d : diags) {
            if (d.rfind("ERROR", 0) == 0)
                throw std::runtime_error(d.substr(6));
            ctx.warnings.push_back(std::move(d));
        }
        if (surface_quality_.active()) {
            state_.transport.cell_runoff_vol.assign(static_cast<std::size_t>(mesh_.n_triangles()),
                                                    0.0);
            state_.transport.gained_washoff.assign(
                static_cast<std::size_t>(state_.transport.n_species), 0.0);
        }
    }

    const bool gw_wanted =
        options_.groundwater < 0 ? !aquifer_cfg_.empty() : options_.groundwater > 0;
    attachSolver(ctx);

    // G1: the two-zone groundwater kernel, if [2D_AQUIFER] was authored. It
    // shares the marcher's unique-edge topology (one graph, one orientation
    // convention) and its LTS ladder, so it needs the concrete CPU marcher.
    // The GPU/Kokkos backend has no subsurface hooks — say so plainly rather
    // than running the surface with a silently inert aquifer.
    // [2D_OPTIONS] GROUNDWATER is the process enable over the top of that:
    // AUTO (the default, and what every deck written before the key means)
    // runs iff rows were authored; NO keeps the rows — they still save — and
    // runs without the subsurface, exactly as INFILTRATION NO does.
    if (options_.groundwater == 0 && !aquifer_cfg_.empty())
        ctx.warnings.push_back("[2D_OPTIONS] GROUNDWATER NO — the [2D_AQUIFER*] rows are kept "
                               "but no subsurface runs this simulation.");
    if (gw_wanted && !aquifer_cfg_.empty()) {
        auto* marcher = dynamic_cast<ExplicitInertialSolver*>(solver_.get());
        if (marcher == nullptr)
            throw std::runtime_error("[2D_AQUIFER] the two-zone groundwater kernel runs on the CPU "
                                     "explicit marcher only; this run selected the '" +
                                     backend_name_ + "' backend.");
        // G-X2: node [COORDINATES] are project map units (feet on a US
        // project); the mesh is SI here, so the locator takes the same
        // factor the vertices were scaled by.
        const auto aq_errs =
            resolveSubsurface(ctx, mesh_, aquifer_cfg_, aquifer_node_names_, mesh_to_si);
        if (!aq_errs.empty())
            throw std::runtime_error(aq_errs.front());
        // Mask sealed LID connections in the solver copy. Keep authored rows
        // and their opt-out/provenance flags intact for reversion and export.
        auto runtime_aquifer = aquifer_cfg_;
        for (auto& b : runtime_aquifer.node_beds)
            if (lidnode::bottomMode(ctx, b.node) == LidNodeBottom::Sealed)
                b.exchange = false;
        const std::string aq_err = subsurface_.initialize(
            mesh_, marcher->inertialEdges(), options_, gwUnitFactors(ctx),
            static_cast<int>(ctx.nodes.invert_elev.size()), runtime_aquifer, ctx.warnings);
        if (!aq_err.empty())
            throw std::runtime_error(aq_err);
        marcher->setSubsurface(&subsurface_, ctx.options.totalDurationMs() / 1000.);
        // G-X1 (2026-09-19): the aquifer's node beds sample the 1D heads
        // through `state_.nodes_1d`, which only the orifice coupling used to
        // publish — a bed under a node with no [2D_VERTEX_NODE_MAP] entry
        // never exchanged at all. The volumes still travel through
        // `nodes.coupling_volume`, which assembleLateralInflows drains for
        // every node, so nothing else is needed for an un-coupled node.
        if (subsurface_.active() && !subsurface_.nodeBeds().empty())
            state_.nodes_1d = &ctx.nodes;
        // G-X2 one-owner rule: a storage node with a bed exchanges through
        // the conductance channel, so its own Green-Ampt exfiltration is
        // switched off (ExfilSolver reads the flag); running both would
        // lose the same water twice. Named once so the modeller sees it.
        if (subsurface_.active()) {
            ctx.nodes.aquifer2d_bed.assign(ctx.nodes.invert_elev.size(), 0);
            std::string superseded;
            for (const auto& b : subsurface_.nodeBeds()) {
                if (b.cell < 0 || b.node < 0 ||
                    static_cast<std::size_t>(b.node) >= ctx.nodes.aquifer2d_bed.size())
                    continue;
                if (!b.exchange)
                    continue;
                if (lidnode::richardsMode(ctx, b.node) &&
                    lidnode::bottomMode(ctx, b.node) != LidNodeBottom::MeshAquifer)
                    throw std::runtime_error(
                        "Richards 1D LID '" + ctx.node_names.name_of(b.node) +
                        "' requires explicit MESH_AQUIFER bottom ownership for an active aquifer bed.");
                ctx.nodes.aquifer2d_bed[static_cast<std::size_t>(b.node)] = 1;
                const int sr = ctx.node_subtypes.storage_row(b.node);
                if (sr >= 0 &&
                    static_cast<std::size_t>(sr) < ctx.node_subtypes.storages.exfil_ksat.size() &&
                    ctx.node_subtypes.storages.exfil_ksat[static_cast<std::size_t>(sr)] > 0.0) {
                    if (!superseded.empty())
                        superseded += ", ";
                    superseded += ctx.node_names.name_of(b.node);
                }
            }
            if (!superseded.empty())
                ctx.warnings.push_back("2D aquifer: storage node(s) " + superseded +
                                       " have a bed on the mesh; their [STORAGE] exfiltration is "
                                       "replaced by the node <-> aquifer exchange (one owner).");
        }
        // T7.1 (2026-09-20): the aquifer's own transported tuple. Rows come
        // from TransportPolicy — the same authority the surface used above,
        // so a species is the same row index in both domains and the seam
        // between them is one concentration, not a mapping. Sized after the
        // kernel initialized, because its enables ask whether the kernel is
        // live at all.
        if (subsurface_.active()) {
            const transport::ClassEnables gen = transport::groundwaterEnables(ctx);
            const transport::RowLayout GL = transport::canonicalRows(ctx, gen);
            RowLayoutLite rows;
            rows.n_species = GL.ns;
            rows.n_pollut = GL.n_pollut;
            rows.n_msx = GL.n_msx;
            rows.age_row = GL.age_row;
            rows.temp_row = GL.temp_row;
            rows.names = GL.names;
            // T7.2: the `[POLLUTANTS]` decay column, row-aligned with the
            // layout above — a `[GW_SORPTION]` row with no DECAY of its own
            // falls back to it, so a species decays at the same rate in the
            // aquifer as it does in the pipes unless the modeller says
            // otherwise.
            std::vector<double> pollut_decay(static_cast<std::size_t>(std::max(0, GL.ns)), 0.0);
            for (int p = 0;
                 p < GL.n_pollut && static_cast<std::size_t>(p) < ctx.pollutants.k_decay.size();
                 ++p)
                pollut_decay[static_cast<std::size_t>(p)] =
                    ctx.pollutants.k_decay[static_cast<std::size_t>(p)];
            for (const auto& row : gw_.initial_quality)
                if (row.zone == GwZone::LAYER && gw_.options.unsat_transport != "LAYERED" &&
                    !(gw_.options.thermal_model == "POROUS_EQUILIBRIUM" && GL.temp_row >= 0 &&
                      row.species == "__TEMPERATURE__"))
                    throw std::runtime_error(
                        "[GW_INITIAL_QUALITY] LAYER is unsupported by bulk groundwater transport; use SAT or UNSAT explicitly.");
            subsurface_.initTransport(rows, &gw_, pollut_decay, ctx.warnings);
            subsurface_.setBoundaries(resolveGwBoundaries(
                ctx, mesh_, aquifer_cfg_, gw_, subsurface_.state(), subsurface_.transport(),
                subsurface_.coverage(), options_.water_heat_capacity));
            if (auto error = subsurface_.initHeat(ctx, gw_); !error.empty())
                throw std::runtime_error("[2D ground heat] " + error);
            if (auto error = subsurface_.initReactions(ctx); !error.empty())
                throw std::runtime_error(error);
            marcher->refreshSubsurfaceRows();
            {
                auto sources =
                    resolveGwSources(ctx, mesh_, gw_, subsurface_.state(), subsurface_.transport());
                for (const auto& src : sources)
                    for (const auto& cell : src.cells)
                        if (!subsurface_.covers(cell.first))
                            throw std::runtime_error(
                                "[GW_SOURCES] '" + src.name + "' lies on mesh cell " +
                                std::to_string(cell.first) + ", which has no [2D_AQUIFER] row.");
                subsurface_.setSources(std::move(sources));
            }
            std::vector<int> porous, mobile;
            for (int n = 0; n < ctx.n_nodes(); ++n)
                if (lidnode::bottomMode(ctx, n) == LidNodeBottom::MeshAquifer) {
                    if (ctx.n_pollutants() > 0 || ctx.options.water_age || ctx.reactions.configured)
                        throw std::runtime_error(
                            "Mesh LID bottom exchange currently requires water-only routing.");
                    if (ctx.options.heat_transport &&
                        (!lidnode::richardsMode(ctx, n) || !subsurface_.heat().active()))
                        throw std::runtime_error(
                            "Mesh LID bottom heat requires the supported Richards layer and porous-ground thermal owners.");
                    int bed = -1;
                    for (std::size_t b = 0; b < subsurface_.nodeBeds().size(); ++b) {
                        const auto& row = subsurface_.nodeBeds()[b];
                        if (row.node == n && row.exchange && row.cell >= 0) {
                            if (bed >= 0)
                                throw std::runtime_error(
                                    "Mesh LID requires one resolved enabled bottom connection.");
                            bed = int(b);
                        }
                    }
                    if (bed < 0)
                        throw std::runtime_error("Mesh LID '" + ctx.node_names.name_of(n) +
                                                 "' has no enabled receiving aquifer bed.");
                    if (lidnode::richardsMode(ctx, n))
                        porous.push_back(bed);
                    else
                        mobile.push_back(bed);
                }
            if (auto e = subsurface_.configureLidReceipts(porous, mobile); !e.empty())
                throw std::runtime_error(e);
        }

        // G-X3 (2026-09-19): conduit seepage → the cells the conduit crosses.
        // Resolved once; booked every routing step (advancePostRouting).
        aquifer_link_shares_.clear();
        aquifer_link_ids_.clear();
        const auto link_mode = subsurface_.options().link_seepage;
        if (subsurface_.active() && link_mode != GwLinkMode::NONE) {
            int n_conduits = 0;
            aquifer_link_shares_ = resolveLinkSeepage(ctx, mesh_, aquifer_cfg_, aquifer_link_names_,
                                                      mesh_to_si, n_conduits);
            // A reach over a cell with no aquifer seeps nowhere: like a reach
            // outside the mesh, that share stays a system loss.
            aquifer_link_shares_.erase(std::remove_if(aquifer_link_shares_.begin(),
                                                      aquifer_link_shares_.end(),
                                                      [this](const GwLinkShare& sh) {
                                                          return !subsurface_.covers(sh.cell);
                                                      }),
                                       aquifer_link_shares_.end());
            for (const auto& sh : aquifer_link_shares_)
                if (aquifer_link_ids_.empty() || aquifer_link_ids_.back() != sh.link)
                    aquifer_link_ids_.push_back(sh.link);
            if (n_conduits > 0)
                ctx.warnings.push_back(
                    link_mode == GwLinkMode::TWO_WAY
                        // G-X4: new physics, named as such.
                        ? "2D aquifer: " + std::to_string(n_conduits) +
                              " conduit(s) exchange with the aquifer along their length "
                              "through the signed conductance law; a reach under the water "
                              "table GAINS (LINK_SEEPAGE TWO_WAY; AUTO keeps the exchange "
                              "one-way, NONE keeps seepage a system loss)."
                        : "2D aquifer: " + std::to_string(n_conduits) +
                              " conduit(s) with a [LOSSES] seepage rate cross the mesh; their "
                              "seepage is delivered into the aquifer cells they cross, by length "
                              "(LINK_SEEPAGE AUTO; LINK_SEEPAGE NONE keeps it a system loss).");
            // G-X4: seed the frozen coupling so the very first routing step
            // — which runs before any publish — already sees the law.
            if (link_mode == GwLinkMode::TWO_WAY)
                publishLinkCoupling(ctx);
        }
    }

    // The ROM observes whichever backend was just constructed — it reads mesh
    // and state, so both marcher backends are supported with no backend code.
    initROM(ctx);
#endif

    // §5.5 track I — resolve the [2D_INFILTRATION*] rows against the mesh
    // (D-I3: per-cell override > tag > '*' > none) now that tri_tag and the
    // triangle count are final, and the solver has reconstructed the initial
    // depths the kernels read. Validation failures (unsupported destination,
    // out-of-range cell, bad parameters) are reported like the mesh ones.
    // Cheap no-op with no sections present: resolve() drops straight back to
    // the unconfigured fast path.
    {
        // E2 — the [2D_OPTIONS] infiltration keys act on the rows here, once,
        // before resolution: INFIL_DESTINATION fills every row that did not
        // spell its own DEST; INFIL_DEFAULT_METHOD NONE drops the '*' row for
        // the run, a method must agree with the '*' row (its parameters live
        // there). INFIL_STEP was folded into infil_.options() at open.
        if (!options_.infil_destination.empty() && options_.infil_destination != "LOST") {
            Infil2DDest dest = Infil2DDest::LOST;
            if (parseInfil2DDest(options_.infil_destination, dest)) {
                for (auto& d : infil_.defaults())
                    if (!d.row.dest_explicit)
                        d.row.dest = dest;
                for (auto& o : infil_.overrides())
                    if (!o.row.dest_explicit)
                        o.row.dest = dest;
            }
        }
        if (!options_.infil_default_method.empty()) {
            auto& defs = infil_.defaults();
            auto star = std::find_if(defs.begin(), defs.end(),
                                     [](const Infil2DDefault& d) { return d.tag == "*"; });
            if (options_.infil_default_method == "NONE") {
                if (star != defs.end()) {
                    ctx.warnings.push_back(
                        "[2D_OPTIONS] INFIL_DEFAULT_METHOD NONE — the '*' row of "
                        "[2D_INFILTRATION_DEFAULTS] is not applied this run "
                        "(tag and per-cell rows still are).");
                    defs.erase(star);
                }
            } else if (star == defs.end()) {
                ctx.warnings.push_back(
                    "[2D_OPTIONS] INFIL_DEFAULT_METHOD " + options_.infil_default_method +
                    " names no '*' row in [2D_INFILTRATION_DEFAULTS] — the method "
                    "needs that row's parameters; nothing infiltrates by default.");
            } else if (options_.infil_default_method !=
                       std::string(infil2DMethodToken(star->row))) {
                throw std::runtime_error(
                    "[2D_OPTIONS] INFIL_DEFAULT_METHOD " + options_.infil_default_method +
                    " conflicts with the '*' row of [2D_INFILTRATION_DEFAULTS] (" +
                    infil2DMethodToken(star->row) +
                    ") — edit the row, whose "
                    "parameters belong to its method.");
            }
        }
        // R2: coverage selects the aquifer owner, independently of destinations.
        // Told before resolve() because that is where the destinations are
        // validated.
        infil_.setAquifer2DAvailable(subsurface_.active());
        {
            // Only cells a [2D_AQUIFER] row covers have an aquifer to own them.
            std::vector<uint8_t> owners(mesh_.n_triangles(),
                                        subsurface_.active() && options_.infiltration != 0 ? 1 : 0);
            const auto& covered = subsurface_.coverage();
            if (covered.size() == owners.size())
                for (std::size_t i = 0; i < owners.size(); ++i)
                    owners[i] &= covered[i];
            infil_.setAquiferOwners(std::move(owners));
        }
        if (options_.infil_destination == "AQUIFER_2D")
            throw std::runtime_error(
                "[2D_OPTIONS] INFIL_DESTINATION AQUIFER_2D is obsolete; remove this option. Aquifer-owned cells compute their receiving capacity.");
        std::string infil_err;
        if (!infil_.resolve(mesh_, ctx.options, infil_err))
            throw std::runtime_error(infil_err);
        for (const auto& message : infil_.ownershipMessages())
            ctx.warnings.push_back(message);
        // U3 (track I-b): resolve cell → containing subcatchment for every
        // cell whose row routes to SUBCATCH_AQUIFER. Cell-generic: the
        // centroid is MeshData's true-area centroid, valid for triangles and
        // quads alike. Point-in-polygon (ray crossing) against the authored
        // [Polygons]; the FIRST containing subcatchment wins and an overlap
        // is reported once so a user does not silently lose recharge.
        cell_subcatch_.clear();
        subcatch_recharge_.clear();
        {
            bool any_aq = false;
            for (const auto& r : infil_.resolvedRows())
                if (r.has_method && r.dest == Infil2DDest::SUBCATCH_AQUIFER) {
                    any_aq = true;
                    break;
                }
            if (any_aq) {
                const int nsub = ctx.n_subcatches();
                if (nsub <= 0)
                    throw std::runtime_error(
                        "[2D_OPTIONS] INFIL_DESTINATION SUBCATCH_AQUIFER needs "
                        "subcatchments with aquifers to receive the recharge; "
                        "this model has none.");
                // PROG §B.4 one-owner check: a subcatchment already owned by
                // the integrated 2D groundwater component cannot also receive
                // legacy recharge from the surface.
                for (const auto& spec : ctx.process_component_specs)
                    if (spec.id == "org.hydrocouple.openswmm.integrated2d")
                        throw std::runtime_error(
                            "[2D_OPTIONS] INFIL_DESTINATION SUBCATCH_AQUIFER "
                            "conflicts with the registered "
                            "org.hydrocouple.openswmm.integrated2d component: a "
                            "subcatchment's aquifer has one owner. Use "
                            "AQUIFER_2D with that component, or remove it.");

                // G1, the same rule for the in-tree kernel. A [2D_AQUIFER]
                // owns every infiltrating cell's water, so a cell routed to
                // SUBCATCH_AQUIFER would be delivered TWICE — once into the
                // subcatchment's legacy aquifer here, and once into the
                // two-zone column by the marcher. Refused rather than
                // silently arbitrated: which aquifer the recharge belongs to
                // is the author's call, not ours.
                if (subsurface_.active())
                    throw std::runtime_error(
                        "[2D_OPTIONS] INFIL_DESTINATION SUBCATCH_AQUIFER "
                        "conflicts with the [2D_AQUIFER] section: infiltration "
                        "has one owner, and a [2D_AQUIFER] already receives it. "
                        "Remove the explicit surface row or remove the [2D_AQUIFER].");

                const auto& px = ctx.spatial.subcatch_polygon_x;
                const auto& py = ctx.spatial.subcatch_polygon_y;
                auto contains = [&](std::size_t sub, double x, double y) {
                    if (sub >= px.size() || px[sub].size() < 3)
                        return false;
                    const auto& xs = px[sub];
                    const auto& ys = py[sub];
                    return polygon::contains(xs, ys, x, y);
                };
                // The mesh is SI metres here; the polygons are in the project's
                // authored map units, which for a US-units project are feet
                // (the same scaling initialize() applied to vx/vy).
                const double inv =
                    (options_.mesh_to_si_factor > 0.0) ? 1.0 / options_.mesh_to_si_factor : 1.0;
                cell_subcatch_.assign(static_cast<std::size_t>(mesh_.n_triangles()), -1);
                subcatch_recharge_.assign(static_cast<std::size_t>(nsub), 0.0);
                int unowned = 0, overlapped = 0;
                for (int c = 0; c < mesh_.n_triangles(); ++c) {
                    const auto uc = static_cast<std::size_t>(c);
                    const auto& row = infil_.resolvedRows()[uc];
                    if (!row.has_method || row.dest != Infil2DDest::SUBCATCH_AQUIFER)
                        continue;
                    const double x = mesh_.tri_cx[uc] * inv;
                    const double y = mesh_.tri_cy[uc] * inv;
                    int owner = -1, hits = 0;
                    for (int sidx = 0; sidx < nsub; ++sidx)
                        if (contains(static_cast<std::size_t>(sidx), x, y)) {
                            if (owner < 0)
                                owner = sidx;
                            ++hits;
                        }
                    cell_subcatch_[uc] = owner;
                    if (owner < 0)
                        ++unowned;
                    else if (hits > 1)
                        ++overlapped;
                }
                if (unowned > 0)
                    ctx.warnings.push_back("[2D_OPTIONS] INFIL_DESTINATION SUBCATCH_AQUIFER: " +
                                           std::to_string(unowned) +
                                           " cell(s) lie outside every subcatchment polygon — "
                                           "their infiltration is LOST, as before.");
                if (overlapped > 0)
                    ctx.warnings.push_back("[2D_OPTIONS] INFIL_DESTINATION SUBCATCH_AQUIFER: " +
                                           std::to_string(overlapped) +
                                           " cell(s) fall inside more than one subcatchment "
                                           "polygon — the first by index receives the recharge.");
            }
        }

        // INFILTRATION NO keeps the rows (they still save) but runs dry;
        // YES with nothing resolved is a deck that expects infiltration and
        // gets none — say so.
        if (options_.infiltration == 0 && infil_.active()) {
            ctx.warnings.push_back("[2D_OPTIONS] INFILTRATION NO — the [2D_INFILTRATION*] rows are "
                                   "kept but no cell infiltrates this run.");
            infil_.deactivate();
        } else if (options_.infiltration == 1 && !infil_.active()) {
            ctx.warnings.push_back(
                "[2D_OPTIONS] INFILTRATION YES but no [2D_INFILTRATION_DEFAULTS] "
                "/ [2D_INFILTRATION] row resolved to a method — no cell "
                "infiltrates this run.");
        }
        // Aquifer-owned cells need no infiltration row (they compute their own
        // receiving capacity), but INFILTRATION NO takes their ownership away
        // with everything else, and until 2026-11-29 an aquifer deck that said
        // NO lost its recharge in silence.
        if (subsurface_.active() && options_.infiltration == 0) {
            const auto& covered = subsurface_.coverage();
            const long n_covered = std::count(covered.begin(), covered.end(), uint8_t{1});
            ctx.warnings.push_back(
                "[2D_OPTIONS] INFILTRATION NO with a [2D_AQUIFER] covering " +
                std::to_string(n_covered) +
                " cell(s): no surface water enters the aquifer this run — rain and ponding "
                "stay on the mesh and the aquifer receives no recharge.");
        }
    }

    // S1/S2 — [2D_INITIAL_QUALITY]: seed species MASS = conc x cell volume,
    // now that the solver has reconstructed the initial volumes. Resolution
    // order is `* < TAG < CELL` (the D-I3 order the infiltration rows use),
    // applied by ORDER — later writes win — rather than by comparison, the
    // same argument the PE resolver made. Every failure is fatal: an unknown
    // species or tag, or a cell off the mesh, is a row that would silently
    // seed nothing (lessons 10/20).
    if (!pending_iq_rows_.empty()) {
        auto& tr = state_.transport;
        if (!tr.active())
            throw std::runtime_error("[2D_INITIAL_QUALITY] rows are present but the model carries "
                                     "no transported species ([POLLUTANTS] empty or IGNORE_QUALITY "
                                     "set), so they could seed nothing.");
        const int nt = mesh_.n_triangles();
        auto species_index = [&](const std::string& name) {
            return tr.rowIndex(name); // S4: any carried row; -1 if absent
        };
        auto seed = [&](int sp, int c, double conc) {
            if (!std::isfinite(conc) || (conc < 0 && !tr.signedRow(sp)))
                throw std::runtime_error(
                    "[2D_INITIAL_QUALITY] negative values require the active temperature row; all values must be finite.");
            // S4b: `__WATER_AGE__` is authored in hours (the 1D convention,
            // InitialQualitySeeds::initialAgeSecondsFor) and stored in seconds.
            if (sp == tr.age_row)
                conc *= 3600.0;
            tr.cell_mass[tr.idx(sp, c)] = conc * state_.volume[c];
        };
        for (int pass = 0; pass < 3; ++pass) { // 0:'*', 1:TAG, 2:CELL
            for (const auto& r : pending_iq_rows_) {
                const int kind = r.all ? 0 : (r.tri < 0 ? 1 : 2);
                if (kind != pass)
                    continue;
                const int sp = species_index(r.species);
                if (sp < 0 || sp >= tr.n_species)
                    throw std::runtime_error("[2D_INITIAL_QUALITY] unknown species '" + r.species +
                                             "' — declare it in [POLLUTANTS] / the reactions "
                                             "component, or name __WATER_AGE__ / __TEMPERATURE__ "
                                             "with that option on.");
                if (r.all) {
                    for (int c = 0; c < nt; ++c)
                        seed(sp, c, r.conc);
                } else if (r.tri < 0) {
                    bool hit = false;
                    for (int c = 0; c < nt; ++c) {
                        if (static_cast<std::size_t>(c) < mesh_.tri_tag.size() &&
                            mesh_.tri_tag[static_cast<std::size_t>(c)] == r.tag) {
                            seed(sp, c, r.conc);
                            hit = true;
                        }
                    }
                    if (!hit)
                        throw std::runtime_error("[2D_INITIAL_QUALITY] TAG '" + r.tag +
                                                 "' matches no triangle, so this row would seed "
                                                 "nothing.");
                } else {
                    if (r.tri >= nt)
                        throw std::runtime_error(
                            "[2D_INITIAL_QUALITY] CELL " + std::to_string(r.tri + 1) +
                            " is beyond the mesh (" + std::to_string(nt) + " triangles).");
                    seed(sp, r.tri, r.conc);
                }
            }
        }
    }
    // S7: initial buildup on the cells ([2D_LOADINGS] or DRY_DAYS), after
    // the coverages resolved above and before the first runoff step.
    if (surface_quality_.active() && !ctx.options.ignore_quality)
        surface_quality_.initState(ctx, mesh_);
    state_.snow_context = &ctx;
    if (!ctx.options.ignore_snow_melt &&
        ctx.snowpacks.mesh_config.mode != surface::MeshSnowConfig::Mode::No &&
        (ctx.snowpacks.mesh_config.assigned() ||
         ctx.snowpacks.mesh_config.mode == surface::MeshSnowConfig::Mode::Yes)) {
        std::vector<surface::MeshSnowGeometry> geometry(mesh_.n_cells());
        constexpr double degrees = 180. / constants::PI_EXACT;
        for (int i = 0; i < mesh_.n_cells(); ++i) {
            auto& g = geometry[i];
            g.area = mesh_.tri_area[i];
            if (i < int(mesh_.tri_tag.size()))
                g.tag = mesh_.tri_tag[i];
            double nx = 0, ny = 0, nz = 0;
            const int nv = mesh_.cell_vertex_count(i);
            for (int k = 0; k < nv; ++k) {
                const int a = mesh_.cell_v[MeshData::slot(i, k)],
                          b = mesh_.cell_v[MeshData::slot(i, (k + 1) % nv)];
                nx += (mesh_.vy[a] - mesh_.vy[b]) * (mesh_.vz[a] + mesh_.vz[b]);
                ny += (mesh_.vz[a] - mesh_.vz[b]) * (mesh_.vx[a] + mesh_.vx[b]);
                nz += (mesh_.vx[a] - mesh_.vx[b]) * (mesh_.vy[a] + mesh_.vy[b]);
            }
            if (nz < 0) {
                nx = -nx;
                ny = -ny;
                nz = -nz;
            }
            g.slope = std::atan2(std::hypot(nx, ny), nz) * degrees;
            g.aspect = std::hypot(nx, ny) > 1e-15
                           ? std::fmod(std::atan2(nx, ny) * degrees + 360., 360.)
                           : 0;
        }
        if (auto error = state_.snow.initialize(ctx, geometry); !error.empty())
            throw std::runtime_error(error);
        state_.snow_catch.assign(mesh_.n_cells(), 1);
    }
    if (auto error = initializeMeshHeat(ctx, mesh_, state_, options_, &subsurface_.heat(),
                                        &subsurface_.coverage());
        !error.empty())
        throw std::runtime_error("[2D heat] " + error);
    // [2D_INITIAL_BED_QUALITY] seeds the finite LOCAL_STORAGE porewater
    // reservoir. Resolve after heat initialization because the local bed's
    // pore volume is owned by that state; surface initial quality above keeps
    // its existing water-volume semantics.
    if (!pending_ibq_rows_.empty()) {
        auto& heat = state_.heat;
        auto& tr = state_.transport;
        if (!heat.enabled || !heat.bed || heat.ground_column || heat.bed_pore_volume.empty() ||
            heat.bed_species <= 0)
            throw std::runtime_error(
                "[2D_INITIAL_BED_QUALITY] requires HEAT_MODEL COUPLED and "
                "BED_HEAT_MODEL LOCAL_STORAGE with finite bed porewater; "
                "GROUND_COLUMN bed species are authored through [GW_INITIAL_QUALITY].");
        if (!tr.active())
            throw std::runtime_error(
                "[2D_INITIAL_BED_QUALITY] rows are present but the model carries "
                "no transported species ([POLLUTANTS] empty or IGNORE_QUALITY set).");
        const int nc = mesh_.n_cells();
        const auto ns = static_cast<std::size_t>(heat.bed_species);
        if (heat.bed_pore_volume.size() != static_cast<std::size_t>(nc) ||
            heat.bed_carried_mass.size() != ns * static_cast<std::size_t>(nc) ||
            heat.bed_initial_mass.size() != heat.bed_carried_mass.size())
            throw std::runtime_error(
                "[2D_INITIAL_BED_QUALITY] local bed porewater state has an invalid shape.");
        for (int pass = 0; pass < 3; ++pass) {
            for (const auto& row : pending_ibq_rows_) {
                const int kind = row.all ? 0 : (row.tri < 0 ? 1 : 2);
                if (kind != pass)
                    continue;
                const int sp = tr.rowIndex(row.species);
                if (sp < 0 || sp >= heat.bed_species || sp == heat.bed_temp_row)
                    throw std::runtime_error(
                        "[2D_INITIAL_BED_QUALITY] unknown or unsupported bed species '" +
                        row.species +
                        "'; use a carried pollutant or __WATER_AGE__, "
                        "not __TEMPERATURE__.");
                double concentration = row.conc;
                if (sp == heat.bed_age_row)
                    concentration *= 3600.0; // deck age is hours
                auto seed = [&](int cell) {
                    const auto k = static_cast<std::size_t>(sp) * nc + cell;
                    heat.bed_carried_mass[k] = concentration * heat.bed_pore_volume[cell];
                };
                if (row.all) {
                    for (int cell = 0; cell < nc; ++cell)
                        seed(cell);
                } else if (row.tri < 0) {
                    bool hit = false;
                    for (int cell = 0; cell < nc; ++cell) {
                        if (static_cast<std::size_t>(cell) < mesh_.tri_tag.size() &&
                            mesh_.tri_tag[static_cast<std::size_t>(cell)] == row.tag) {
                            seed(cell);
                            hit = true;
                        }
                    }
                    if (!hit)
                        throw std::runtime_error(
                            "[2D_INITIAL_BED_QUALITY] TAG '" + row.tag +
                            "' matches no mesh cell, so this row would seed nothing.");
                } else {
                    if (row.tri >= nc)
                        throw std::runtime_error(
                            "[2D_INITIAL_BED_QUALITY] CELL " + std::to_string(row.tri + 1) +
                            " is beyond the mesh (" + std::to_string(nc) + " cells).");
                    seed(row.tri);
                }
            }
        }
        heat.bed_initial_mass = heat.bed_carried_mass;
    }
    if (auto error =
            configureGroundLidOwners(ctx, mesh_, subsurface_.heat(), subsurface_.nodeBeds());
        !error.empty())
        throw std::runtime_error("[2D LID heat] " + error);
    configureSnowGroundContacts();
    if ((state_.heat.ground_column || subsurface_.transport().n_layers > 0 ||
         !ctx.reactions.subsurface_laws.empty()) &&
        subsurface_.heat().active())
        if (auto error = subsurface_.initPorewater(); !error.empty())
            throw std::runtime_error("[2D porewater] " + error);
    if (state_.heat.ground_column && !subsurface_.transport().generated_age.empty() &&
        (state_.transport.n_species != subsurface_.transport().n_species ||
         state_.transport.row_names != subsurface_.transport().row_names))
        throw std::runtime_error(
            "[2D porewater] Surface and groundwater quality row layouts must match for shared bed contacts.");
    if (subsurface_.heat().active() && gw_.options.conduction &&
        gw_.options.surface_thermal_bc == "SURFACE_WATER")
        for (const auto& cell : subsurface_.heat().cells)
            if (!cell.column.energy.empty() && !cell.surface_owned)
                throw std::runtime_error(
                    "[2D ground heat] SURFACE_WATER requires active HEAT_MODEL COUPLED and BED_HEAT_MODEL GROUND_COLUMN.");
    if (subsurface_.active()) {
        bool closed_form = false;
        const auto& water = subsurface_.state();
        for (int i = 0; i < water.n_cells; ++i)
            closed_form |=
                subsurface_.covers(i) && water.closure[i] == int8_t(GwClosure::CLOSED_FORM);
        GwRechargeBackend backend;
        if (closed_form)
            backend = makeGwRechargeBackend(options_, water.n_cells);
        else
            backend.diagnostic = "No CLOSED_FORM cells; groundwater operators use CPU";
        subsurface_.setRechargeBackend(std::move(backend));
        const auto& recharge = subsurface_.rechargeBackend();
        // The label's first clause names the operator; the rest says what stays on the CPU.
        const std::string label = recharge.capabilities.label;
        const std::string recharge_used =
            recharge.evaluate ? label.substr(0, label.find(';')) : std::string("CPU");
        for (const auto& note : recharge.rejected)
            ctx.warnings.push_back("Groundwater recharge: " + note + "; " + recharge_used +
                                   " used");
        if (subsurface_.rechargeBackend().evaluate)
            ctx.warnings.push_back(
                "Groundwater raw recharge: Kokkos OpenMP host operator available; water, receipts, transport, reactions and heat remain CPU-owned.");
    }
    if (subsurface_.active() && options_.rk2Stages()) {
        auto* cpu = dynamic_cast<ExplicitInertialSolver*>(solver_.get());
        // Outfall points are applied by the router between advances; junction points fire in
        // both of the marcher's stages and are averaged with the rest of the step.
        // Conduit seepage is a receipt both stages apply; its layered-contact form is not staged.
        if (options_.momentum != Momentum2D::FULL_SWE || !cpu ||
            (!aquifer_link_shares_.empty() && subsurface_.transport().n_layers > 0) ||
            !subcatch_recharge_.empty() || !aquiferConfig().surface_owners.empty())
            throw std::runtime_error(
                "Coupled groundwater RK2 requires the standalone FULL_SWE transport/age profile; network and catchment owners remain unqualified.");
        if (auto error = cpu->configureRk2BoundarySignals(ctx, bc_stage_ts_scale_, bc_flow_scale_);
            !error.empty())
            throw std::runtime_error(error);
        if (auto error = cpu->configureRk2Reactions(ctx); !error.empty())
            throw std::runtime_error(error);
        if (auto error = cpu->rk2CheckpointProfile(/*for_advance=*/true); !error.empty())
            throw std::runtime_error(error);
        ctx.warnings.push_back(
            "Coupled groundwater SSP-RK2: CLOSED_FORM/ENSLAVED/SIGMA transport/age CPU profile with symmetric groundwater/surface reactions, global stepping and knot-aligned wells and aquifer HEAD/FLOW edges. Singular wetting-front startup is bounded without a second-order claim.");
    }
    infil_elapsed_ = 0.0;
    frost_slabs_.clear();
    frost_slab_of_.clear();
    state_.frost_enthalpy.clear();
    state_.frost_open.clear();
    subsurface_.setFrozenGroundFactor(nullptr);
    if (infil_.active()) {
        // Publish an initial held rate so the very first substep infiltrates
        // instead of running a whole INFIL_STEP dry. The kernels are advanced
        // by one cadence step here, matching how the runoff module evaluates
        // at the start of a wet step.
        initializeFrozenGround(ctx);
        subsurface_.setFrozenGroundFactor(state_.frost_open.empty() ? nullptr : &state_.frost_open);
        infil_.setAppliedMemory(options_.infil_memory != 0);
        infil_.updateRates(mesh_, state_, infil_.stepSeconds(),
                           surface::infiltrationFactors(ctx, 0.0), options_.num_threads,
                           state_.frost_open.empty() ? nullptr : &state_.frost_open);
        if (subsurface_.active())
            subsurface_.publishInfiltration(state_, infil_.stepSeconds(), 0.0);
        infil_cum_applied_.assign(static_cast<std::size_t>(mesh_.n_triangles()), 0.0);
        const std::size_t n_memory = infil_.appliedMemory() ? infil_cum_applied_.size() : 0;
        infil_offered_since_.assign(n_memory, 0.0);
        infil_applied_since_.assign(n_memory, 0.0);
        infil_span_since_ = 0.0;
    } else {
        // Left EMPTY (not zero-filled) so consumers can distinguish "no model"
        // exactly as they do for Infil2D::cumulative().
        infil_cum_applied_.clear();
    }
    if (amr_dynamic_ && (state_.snow.active() || !state_.frost_enthalpy.empty()))
        throw std::runtime_error("[2D_OPTIONS] AMR DYNAMIC does not run with mesh snow or frozen "
                                 "ground in this release.");
    // A5' D4: the infiltration state stays on the authored cells; the run starts on them.
    if (amr_dynamic_ && infil_.active())
        amr_infil_rate_ = state_.infil_rate;
    rain_cum_.assign(static_cast<std::size_t>(mesh_.n_triangles()), 0.0);
    // C1: always sized (unlike infil_cum_applied_, which is empty when no
    // model resolved). Coupling has no "not configured" state — a mesh with
    // no coupling points simply reports zeros, which is the true answer.
    coupling_cum_applied_.assign(static_cast<std::size_t>(mesh_.n_triangles()), 0.0);

    subsurface_.prepareClock();
    active_ = true;
    sim_time_ = 0.0;
    gage_rate_.clear();
    gage_cum_.clear();
    gage_window_depth_.clear();
    gage_window_rate_.clear();
    rain_gage_last_.clear();
    gage_since_ = 0.0;
    gage_report_depth_.clear();
    report_rain_cum_.clear();
    report_rain_ms_ = -1.0;
    pending_dt_ = 0.0;
    report_old_depth_.assign(static_cast<std::size_t>(mesh_.n_triangles()), 0.0);
    report_old_head_.assign(static_cast<std::size_t>(mesh_.n_triangles()), 0.0);
    report_window_old_ms_ = 0.0;
    report_window_new_ms_ = 0.0;
    report_old_valid_ = false;

    resetWindowAccumulators();

    // Seed the global 2D mass balance. init_storage is the surface volume at
    // the dry initial condition (0 unless a nonzero initial depth is set).
    ctx.mass_balance_2d.active = true;
    ctx.mass_balance_2d.init_storage = totalVolume();
    ctx.mass_balance_2d.final_storage = ctx.mass_balance_2d.init_storage;
    prev_boundary_cum_ = 0.0;
    prev_boundary_in_ = prev_boundary_out_ = 0.0;

    // Seed the render-only vertex free surface so the first snapshot (before
    // any sync batch fires — e.g. a hotstart-restored wet state) already
    // carries a physically consistent field instead of the resize() zeros.
    if (options_.momentum == Momentum2D::FULL_SWE) {
        solver_->publishMomentumVelocity();
    } else {
        computeFaceVelocity(mesh_, state_, options_);
    }
    reconstructVertexRenderDepths(mesh_, state_, options_.dry_depth, options_.num_threads,
                                  render_eta_);
    render_dirty_ = false;
}

/**
 * @brief Bind active mesh snow to its finite physical ground heat owner and install UEB contact
 * mask.
 * @note Inactive snow returns. For each snow-owned UEB cell, enables contact only with
 * configured conducting nonempty physical column; publishes borrowed snow pointers on ground
 * owners. Requires initialized matching mesh/heat/snow shapes and exclusive lifecycle access.
 * Allocation or mask refusal may throw after pointer changes; no hydraulic/thermal advance or
 * weather calendar mutation.
 */
void SurfaceRouter2D::configureSnowGroundContacts() {
    if (!state_.snow.active())
        return;
    const std::size_t n = mesh_.n_cells();
    std::vector<unsigned char> mask(n, 0);
    auto& mesh_heat = state_.heat;
    auto& aquifer = subsurface_.heat();
    if (mesh_heat.ground_column) {
        mesh_heat.standalone_ground.snow_owner = &state_.snow;
        if (mesh_heat.aquifer_ground)
            mesh_heat.aquifer_ground->snow_owner = &state_.snow;
    }
    if (aquifer.active())
        aquifer.snow_owner = &state_.snow;
    for (std::size_t i = 0; i < n; ++i) {
        if (!state_.snow.owns(int(i)) || state_.snow.kind(int(i)) != surface::SnowKind::Ueb)
            continue;
        GroundHeatState* owner = nullptr;
        if (mesh_heat.ground_column)
            owner = &mesh_heat.groundOwner(int(i));
        else if (aquifer.active())
            owner = &aquifer;
        if (owner && owner->config && owner->config->options.conduction &&
            i < owner->cells.size() && !owner->cells[i].column.energy.empty())
            mask[i] = 1;
    }
    if (auto error = state_.snow.setGroundContactMask(mask); !error.empty())
        throw std::runtime_error("[2D ground heat] " + error);
}

/**
 * @brief Resolve requested finite conduit/physical-ground contacts after native 1D heat
 * initialization.
 * @param[in,out] ctx Matching prepared heat/node/link context; retained thermal views must stay
 * alive.
 * @note No requested mesh contact returns. Requires active mesh, compatible porous aquifer
 * heat/native owners and CPU solver. Converts authored map coordinates to m, initializes the
 * shared finite contact owner and binds it into CPU marcher. Refusal throws std::runtime_error;
 * initialization/allocation can leave partially prepared contact state. No water/thermal
 * advance; exclusive lifecycle access.
 */
void SurfaceRouter2D::initializeChannelGround(SimulationContext& ctx) {
    bool requested = false;
    if (ctx.options.heat_transport && ctx.heat_config.sediment_exchange)
        for (int link = 0; link < ctx.n_links(); ++link)
            if (transport::heat::sedimentFor(ctx, HeatElement::link(link)).mesh_ground)
                requested = true;
    if (!requested)
        return;
    if (!active_)
        throw std::runtime_error(
            "MESH_CONTACTS channel heat requires an enabled 2D mesh and porous thermal aquifer.");
    const double coordinate_scale =
        ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)) == 0 ? .3048 : 1.;
    if (auto error = channel_ground_.initialize(ctx, mesh_, subsurface_.heat(),
                                                subsurface_.transport(), state_, coordinate_scale);
        !error.empty())
        throw std::runtime_error(error);
    if (channel_ground_.active()) {
        auto* cpu = dynamic_cast<ExplicitInertialSolver*>(solver_.get());
        if (!cpu)
            throw std::runtime_error(
                "MESH_CONTACTS channel heat requires the CPU mesh transport solver.");
        cpu->setChannelGround(channel_ground_);
    }
}

/**
 * @brief Invoke the pre-outfall and post-routing surface hooks consecutively.
 * @param[in,out] ctx Matching prepared engine context with accepted hydraulic state for
 * post-routing.
 * @param[in] dt Positive finite routing duration s expected by prepared exchange owners.
 * @param[in] t Elapsed routing interval start s, matching completed/pending source clock.
 * @note Inactive router returns. This convenience wrapper does not run the 1D hydraulic solve;
 * SWMMEngine interleaves that solve between the separate hooks. Hook validation/exceptions and
 * partial-state effects apply; caller must enforce the intended hydraulic chronology and
 * exclusive context/router access. Does not itself advance the engine calendar.
 */
void SurfaceRouter2D::step(SimulationContext& ctx, double dt, double t) {
    if (!active_)
        return;

    // Pre-routing: sealed lids, then outfall boundaries from 2D state
    updateSealedLids(ctx, dt);
    updateOutfallsPreRouting(ctx, dt);

    // Note: 1D routing happens between pre and post hooks in SWMMEngine

    // Post-routing: coupling exchange and 2D advance
    advancePostRouting(ctx, dt, t);
}

/**
 * @brief Freeze outfall tailwater and donor reservations before the matching 1D routing solve.
 * @param[in,out] ctx Matching live node/hydraulic state, with native outfall depth setup
 * completed.
 * @param[in] dt Routing interval duration s; default zero supplies no positive donor interval
 * and cannot qualify a live joint-outfall tracked interval.
 * @note Inactive router returns. Joint outfalls require a ready source boundary, unused
 * reservation, matching context/time and tracked hydraulic interval. Updates native tailwater,
 * captures prepared outfall budgets, and relaxes tracking ponds without changing their held pond
 * volume. Throws on joint chronology or delegated validation; partial preparation is possible.
 * Exclusive owners required.
 */
void SurfaceRouter2D::updateOutfallsPreRouting(SimulationContext& ctx, double dt) {
    if (!active_)
        return;
    if (joint_hydraulic_ && !outfall_exchange_.points_.empty() &&
        (!source_boundary_ready_ || outfall_exchange_.prepared_ || !std::isfinite(dt) || dt <= 0 ||
         joint_hydraulic_->checkpoint_context_ != &ctx || !joint_hydraulic_->checkpoint_prepared_ ||
         joint_hydraulic_->checkpoint_time_ != ctx.current_time ||
         joint_hydraulic_->checkpoint_step_end_ != ctx.current_time + dt))
        throw std::invalid_argument(
            "Joint outfall preparation requires its tracked hydraulic interval and an unused reservation.");
    ensureHostCells(ISurfaceSolver::kHostVolume | ISurfaceSolver::kHostHead |
                    ISurfaceSolver::kHostDepth);
    {
        perf::ProcessTimer t_pre(perf::ProcessPhase::outfall_pre);
        updateOutfallBoundaries(coupling_points_, mesh_, state_, ctx, options_, dt);
        outfall_exchange_.recordTailwater(ctx, dt);
        outfall_exchange_.prepare(mesh_, state_, options_, ctx, dt);
    }
    // Pre-routing too (before the hydraulic state rolls): the routing step
    // about to run starts from the relaxed pond.
    updateTrackingPonds(ctx, dt);
}

// Sealed lids (a coupled node with SurDepth > 0). Sealed, the node is a sealed junction: it
// surcharges up to rim + SurDepth without ponding or exchanging with the mesh. Once its head
// reaches that level the lid blows out: the pressure head is released to the rim (a sealed
// node holds no water above its rim, so the rim is the depth its volume stands for once it
// may pond), and from this step on the node ponds on its footprint and exchanges at the rim.
// The lid stays open for the node's blowout duration (0 = for good), counted in the routing
// steps it spends open, and is capped exactly when that runs out: from that step on the node
// neither ponds nor exchanges again, and its depth stays as the pressure head it now stands
// for. The pond above its rim leaves the node at once: coupled_lid_release gets the volume
// above the rim base the router books (DW: rpt_full_volume, else full_volume), which the
// engine takes off the node (SWMMEngine::releaseCappedPonds) and the 2D surface puts on the
// node's coupling cells after the step (applyLidReleases). Exchange already queued for the
// node still arrives, and a head that reaches rim + SurDepth blows the lid again on a later
// step (a new blowout). Reads only the context, so a split network process, whose router
// holds no mesh, advances the lids the same way.
bool SurfaceRouter2D::updateSealedLids(SimulationContext& ctx, double dt) {
    if (ctx.coupled_lid_nodes.empty() || !(dt > 0.0))
        return false;
    bool changed = false;
    auto& nodes = ctx.nodes;
    const bool dw = ctx.options.routing_model == RoutingModel::DYNWAVE;
    for (const int n : ctx.coupled_lid_nodes) {
        const auto i = static_cast<std::size_t>(n);
        std::uint8_t& lid = ctx.coupled_lid_sealed[i];
        double& remaining = ctx.coupled_blowout_remaining[i];
        ctx.coupled_lid_release[i] = 0.0;
        if (lid == SimulationContext::kLidSealed) {
            if (nodes.depth[i] < nodes.full_depth[i] + nodes.sur_depth[i] - 1e-8)
                continue;
            nodes.depth[i] = nodes.full_depth[i];
            nodes.head[i] = nodes.invert_elev[i] + nodes.full_depth[i];
            lid = SimulationContext::kLidOpen;
            remaining = ctx.coupled_blowout_duration[i] > 0.0
                            ? ctx.coupled_blowout_duration[i]
                            : std::numeric_limits<double>::infinity();
            ++ctx.coupled_blowout_count[i];
            if (ctx.coupled_first_blowout[i] == 0.0)
                ctx.coupled_first_blowout[i] = ctx.current_date;
            changed = true;
        } else if (!(remaining > 0.0)) {
            lid = SimulationContext::kLidSealed;
            remaining = -1.0;
            const double base = dw ? nodes.rpt_full_volume[i] : nodes.full_volume[i];
            ctx.coupled_lid_release[i] = std::max(0.0, nodes.volume[i] - base);
            changed = true;
            continue;
        }
        ctx.coupled_time_blown[i] += dt;
        if (std::isfinite(remaining))
            remaining = std::max(0.0, remaining - dt);
    }
    return changed;
}

// COUPLING_POND_MODE TRACKING: each coupled pond area relaxes toward the
// currently wet footprint around the node (floored at its chamber area),
//   A_eq ← A_eq + (Δt/τ)(A_target − A_eq),  τ = COUPLING_POND_RELAX or 5 Δt,
// and a ponded node's depth is re-derived so it still holds the same pond
// volume — the area change moves the head, never the water.
/**
 * @brief Relax tracking-mode coupled pond area toward wet footprint while preserving above-rim
 * volume.
 * @param[in,out] ctx Matching node depths/heads and per-node pond areas/bands in native ft
 * units.
 * @param[in] dt Positive routing duration s; nonpositive duration or no tracking CSR returns.
 * @note Uses tau=positive configured relaxation or 5*dt, alpha=min(1,dt/tau), chamber-area floor
 * and cells at/above dry depth. Converts wet m2 shares to ft2, updates depth/head for existing
 * above-rim water, then installs area. No water exchange/clock change or general finite/shape
 * validation occurs. Requires prepared indices/arrays and exclusive hydraulic/mesh state.
 */
void SurfaceRouter2D::updateTrackingPonds(SimulationContext& ctx, double dt) {
    if (pond_track_ptr_.empty() || !(dt > 0.0))
        return;
    ensureHostCells(ISurfaceSolver::kHostHead | ISurfaceSolver::kHostDepth);
    const double tau = options_.coupling_pond_relax > 0.0 ? options_.coupling_pond_relax : 5.0 * dt;
    const double alpha = std::min(1.0, dt / tau);
    const double m2_to_ft2 = options_.len_2d_to_1d * options_.len_2d_to_1d;
    const auto n = pond_track_ptr_.size() - 1;
    for (std::size_t i = 0; i < n; ++i) {
        if (pond_track_ptr_[i] == pond_track_ptr_[i + 1])
            continue;
        double wet = 0.0;
        for (int k = pond_track_ptr_[i]; k < pond_track_ptr_[i + 1]; ++k)
            if (state_.depth[pond_track_cell_[static_cast<std::size_t>(k)]] >= options_.dry_depth)
                wet += pond_track_share_[static_cast<std::size_t>(k)];
        const double target = std::max(pond_chamber_ft2_[i], wet * m2_to_ft2);
        const double a_old = ctx.coupled_pond_area[i];
        const double a_new = a_old + alpha * (target - a_old);
        if (a_new == a_old)
            continue;
        const double band = ctx.coupled_pond_band[i];
        const double x = ctx.nodes.depth[i] - ctx.nodes.full_depth[i];
        if (x > 0.0) {
            const double v = pond::volume(x, a_old, band);
            ctx.nodes.depth[i] = ctx.nodes.full_depth[i] + pond::depthForVolume(v, a_new, band);
            ctx.nodes.head[i] = ctx.nodes.invert_elev[i] + ctx.nodes.depth[i];
        }
        ctx.coupled_pond_area[i] = a_new;
    }
}

// The pond each coupled node's depth holds above its rim, for the advance about
// to run: the most a 1D → 2D spill may take from it (DW only). The pond shape
// is the one DW's depth update uses (DWSolver::initNodeStates): the
// configured pond of a junction, the ponded-area step of a storage node or of
// a junction without one.
/**
 * @brief Publish per-node spillable pond volume for the advance about to run.
 * @param[in] ctx Prepared native node depths, ponded areas and per-node pond areas/bands.
 * @note No-op unless the surface state borrows this router's spill-volume vector (dynamic wave
 * with coupling points). Rewrites the entries of coupled nodes in native ft³ from the current
 * depth above the rim. No water or clock change.
 */
void SurfaceRouter2D::publishSpillVolumes(const SimulationContext& ctx) {
    if (state_.node_spill_volume != &node_spill_volume_)
        return;
    for (const auto& cp : node_coupling_points_) {
        const auto i = static_cast<std::size_t>(cp.node_idx);
        if (i < ctx.coupled_lid_sealed.size() && ctx.coupled_lid_sealed[i]) {
            node_spill_volume_[i] = 0.0; // a sealed lid passes nothing
            continue;
        }
        const double x = ctx.nodes.depth[i] - ctx.nodes.full_depth[i];
        const bool storage =
            ctx.nodes.type[i] == NodeType::STORAGE || ctx.nodes.storage_area[i] > 0.0;
        node_spill_volume_[i] =
            (!storage && i < ctx.coupled_pond_area.size())
                ? pond::volume(x, ctx.coupled_pond_area[i], ctx.coupled_pond_band[i])
                : (x > 0.0 ? x * ctx.nodes.ponded_area[i] : 0.0);
    }
}

// A capped lid's pond (coupled_lid_release, 1D ft3, already taken off the node before the
// routing step) lands on the node's coupling cells, spread by cell area and carrying the
// node's concentrations: a 1D -> 2D coupling transfer, booked as one in the 2D ledger. The
// cells are pinned (initialize), so the edit goes up with the outfall transfers.
/**
 * @brief Put the ponds of the lids capped this routing step on their nodes' coupling cells.
 * @param[in,out] ctx Live context; each applied coupled_lid_release entry is zeroed, and the
 * 2D ledger books the volume as 1D -> 2D coupling inflow and as storage.
 * @return True when a cell changed (the caller uploads the pinned cells).
 * @note Requires the host cells current (ensureHostCells) and node_row_conc_ published for
 * this step when species are transported.
 */
bool SurfaceRouter2D::applyLidReleases(SimulationContext& ctx) {
    bool changed = false;
    auto& tr = state_.transport;
    const auto ns = static_cast<std::size_t>(tr.n_species);
    const bool species =
        ns > 0 && node_row_conc_.size() == ns * static_cast<std::size_t>(ctx.n_nodes());
    for (std::size_t k = 0; k < lid_release_node_.size(); ++k) {
        const auto un = static_cast<std::size_t>(lid_release_node_[k]);
        if (un >= ctx.coupled_lid_release.size() || !(ctx.coupled_lid_release[un] > 0.0))
            continue;
        const double volume = ctx.coupled_lid_release[un] * options_.vol_1d_to_2d;
        ctx.coupled_lid_release[un] = 0.0;
        const int begin = lid_release_ptr_[k], end = lid_release_ptr_[k + 1];
        double area = 0.0;
        for (int j = begin; j < end; ++j)
            area += mesh_.tri_area[lid_release_cell_[static_cast<std::size_t>(j)]];
        double left = volume;
        for (int j = begin; j < end; ++j) {
            const int c = lid_release_cell_[static_cast<std::size_t>(j)];
            const auto uc = static_cast<std::size_t>(c);
            const double dv = j + 1 == end ? left : volume * (mesh_.tri_area[c] / area);
            left -= dv;
            for (std::size_t sp = 0; species && sp < ns; ++sp) {
                const double dm = dv * node_row_conc_[un * ns + sp];
                tr.cell_mass[tr.idx(static_cast<int>(sp), c)] += dm;
                tr.gained_coupling[sp] += dm;
            }
            state_.volume[uc] += dv;
            state_.coupling_applied[uc] += dv;
            if (common_stage_)
                coupling_cum_applied_[uc] += dv;
            if (!tr.cell_runoff_vol.empty())
                tr.cell_runoff_vol[uc] -= dv;
            inertial::cellEtaDepth(mesh_, options_, c, state_.volume[uc], state_.head[uc],
                                   state_.depth[uc]);
        }
        ctx.mass_balance_2d.coupling_1d_to_2d_in += volume;
        ctx.mass_balance_2d.final_storage += volume;
        changed = true;
    }
    return changed;
}

// COUPLING_EQUALIZE: each coupled node's 1D surface area for the advance about
// to run (the pond area at its current depth, floored at MIN_SURFAREA; the
// conduit ends DW adds on top only make the true area larger, so the cap
// errs tight), and the window over which the 1D heads are held.
/**
 * @brief Publish per-node pond surface area and held coupling window for equalization caps.
 * @param[in] ctx Prepared native node depth/pond/storage configuration and display-unit system.
 * @param[in] window Positive held exchange window s supplied by owning routing advance.
 * @note Clears borrowed state area pointer first. With equalizing points, rebuilds per-node m2
 * areas from current ft2 pond areas floored at native minimum surface area, then borrows that
 * member vector on surface state. No water/clock advance. Allocation may throw after pointer
 * clear; prepared point indices/layouts and exclusive state required. Later vector rebuild/move
 * invalidates views.
 */
void SurfaceRouter2D::publishEqualizeAreas(const SimulationContext& ctx, double window) {
    state_.node_pond_area_m2 = nullptr;
    state_.coupling_window_s = window;
    if (std::none_of(node_coupling_points_.begin(), node_coupling_points_.end(),
                     [](const CouplingPoint& cp) { return cp.equalize; }))
        return;
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double ucf_len = ucf::Ucf[ucf::LENGTH][us];
    const double min_sa = ctx.options.min_surf_area > 0.0
                              ? ctx.options.min_surf_area / (ucf_len * ucf_len)
                              : constants::MIN_SURFAREA;
    const double ft2_to_m2 = options_.len_1d_to_2d * options_.len_1d_to_2d;
    node_pond_area_m2_.assign(static_cast<std::size_t>(ctx.n_nodes()), 0.0);
    for (const auto& cp : node_coupling_points_) {
        const auto i = static_cast<std::size_t>(cp.node_idx);
        const double x = ctx.nodes.depth[i] - ctx.nodes.full_depth[i];
        const double pond_ft2 =
            (i < ctx.coupled_pond_area.size())
                ? pond::area(x, ctx.coupled_pond_area[i], ctx.coupled_pond_band[i])
                : (x > 0.0 ? ctx.nodes.ponded_area[i] : 0.0);
        node_pond_area_m2_[i] = std::max(min_sa, pond_ft2) * ft2_to_m2;
    }
    state_.node_pond_area_m2 = &node_pond_area_m2_;
}

/**
 * @brief Test whether the next batch reaches the bounded diagnostic sampling cadence.
 * @param[in] ctx Unused matching context, retained for the router interface.
 * @param[in] dt Positive finite next batch duration s.
 * @return co_refresh_elapsed_+dt >= max(dt,30 s). Read-only, no reset or finite-value repair.
 * @note Reports peak/continuity/velocity sampling due; it does not advance or refresh any field.
 */
bool SurfaceRouter2D::refreshDue(const SimulationContext& ctx, double dt) const {
    // Sampling cadence for the per-cell continuity residual, the face
    // velocity and the cumulative envelopes update_statistics builds from
    // them. Capped at 30 s because the envelopes are PEAK trackers: sampling
    // them only at REPORT_STEP would quietly lower every reported maximum.
    (void)ctx;
    const double refresh_dt = std::max(dt, 30.0);
    return co_refresh_elapsed_ + dt >= refresh_dt;
}

/**
 * @brief Rebuild derived vertex heads, optional output gradients and render free-surface depths.
 * @note Requires prepared consistent mesh/state/options and exclusive access. Resets render
 * elapsed and dirty markers, then updates attached CPU source-history boundary matching
 * metadata. Does not advance canonical water/momentum/native inventories or engine calendar.
 * Allocation/delegated reconstruction may throw after some derived fields changed; retained
 * render views may be invalidated.
 */
void SurfaceRouter2D::refreshRenderFields() {
    ensureHostSurface(ISurfaceSolver::kHostSurface);
    // Output may be requested more often than the 30 s statistics cadence.
    // FULL_SWE owns cell momentum; reconstructing its velocity from Riemann
    // mass fluxes would turn wetting-front transfers into spurious cell speeds.
    if (!(options_.momentum == Momentum2D::FULL_SWE && solver_->publishMomentumVelocity()))
        computeFaceVelocity(mesh_, state_, options_);
    reconstructVertexHeads(mesh_, state_, options_.num_threads);
    refreshOutputGradients(mesh_, state_, options_);
    reconstructVertexRenderDepths(mesh_, state_, options_.dry_depth, options_.num_threads,
                                  render_eta_);
    co_render_elapsed_ = 0.0;
    render_dirty_ = false;
    published_stale_ = true;
    if (common_stage_)
        static_cast<ExplicitInertialSolver*>(solver_.get())->refreshSourceResultBoundary();
}

/**
 * @brief Execute one pending surface batch and consume its water/native exchange receipts once.
 * @param[in,out] ctx Matching live engine context, prepared native node/GW/heat/quality and
 * report state.
 * @param[in] dt Positive finite accepted batch span s; nonpositive duration returns.
 * @param[in] t Elapsed routing sample/start time s used for held infiltration factors and
 * boundary lookups; numerical interval itself is [sim_time_,sim_time_+dt].
 * @note Requires active initialized solver, prepared source ownership, stable borrowed views and
 * exclusive router/context. Captures report/continuity beginnings when due; integrates piecewise
 * constant gage history into exact batch means, applies held/one-shot forcings, snow and
 * infiltration cadence, boundary lookup, thermal preparation and equalization area, then
 * advances solver to target. Drains plugin gross boundary packets into engine receipts,
 * refreshes ground/heat views and checks thermal failures before incrementing completed surface
 * time. Applies native aging/reaction once.
 * @details Converts accepted node water/native inventories from m3 to ft3 convention, pairs
 * opposite gross spill/drain native transfers, books surface ledgers before adding groundwater
 * node delivery, then hands delivery to queues, consumes accepted infiltration/coupling/rain
 * receipts and clears one-shot forcings. Updates continuity/statistic and render fields at
 * separate bounded cadences. Common-source boundary/history match is requalified last. No engine
 * calendar increment or 1D solve. This large operation can throw after partial physical, clock,
 * queue or report changes; it has no router-wide rollback/replay contract. Call exactly once per
 * pending interval and serialize access.
 */
std::string SurfaceRouter2D::livePassiveProfile() const {
    // Second order (FULL_SWE only) journals one half leg per RK2 stage; only the exact-slice
    // changing-volume owner records those. HANCOCK is single-stage and journals as order 1 does.
    const bool second_order = options_.rk2Stages() && options_.momentum == Momentum2D::FULL_SWE;
    if (!active_ || !dynamic_cast<ExplicitInertialSolver*>(solver_.get()) ||
        (options_.rk2Stages() && !second_order))
        return "Live passive exchange requires the CPU marcher at first order, or FULL_SWE at second order.";
    if (second_order && live_passive_exchange_ &&
        !(live_passive_exchange_->receipts().changingVolume() &&
          live_passive_exchange_->receipts().exactSlices()))
        return "Second-order live passive exchange requires the exact-slice changing-volume law.";
    // (The standalone second-order checkpoint owner belongs to the aquifer profile, which
    // subsurface_.active() already excludes; surface-only second order has no such owner.)
    if (common_stage_ || subsurface_.active() || runtimeActive() || surface_quality_.active() ||
        state_.transport.n_species != 1 || state_.transport.n_pollut != 1 ||
        node_coupling_points_.empty() ||
        std::any_of(coupling_points_.begin(), coupling_points_.end(),
                    [](const auto& p) { return p.is_outfall; }) ||
        std::any_of(state_.coupling_native.begin(), state_.coupling_native.end(),
                    [](double v) { return v != 0; }))
        return "Live passive exchange excludes other source, outfall, groundwater and checkpoint owners.";
    return {};
}

void SurfaceRouter2D::initializeFrozenGround(const SimulationContext& ctx) {
    frost_slabs_.clear();
    frost_slab_of_.clear();
    state_.frost_enthalpy.clear();
    state_.frost_open.clear();
    const auto& rows = ctx.frozen_ground.mesh_rows;
    if (rows.empty())
        return;
    const auto n = static_cast<std::size_t>(mesh_.n_triangles());
    std::vector<int> slab_of(n, -1);
    // The `*` row first, then tag rows, so a tag wins wherever both apply (the precedence of
    // [2D_INFILTRATION_DEFAULTS]).
    const std::size_t n_tagged = std::min(n, mesh_.tri_tag.size());
    for (const bool tagged : {false, true})
        for (std::size_t k = 0; k < rows.size(); ++k) {
            const auto& [name, row] = rows[k];
            if ((name != "*") != tagged)
                continue;
            if (const std::string problem = frost::validate(row); !problem.empty())
                throw std::runtime_error("[2D_FROZEN_GROUND] " + name + ": " + problem + ".");
            if (!tagged) {
                std::fill(slab_of.begin(), slab_of.end(), static_cast<int>(k));
                continue;
            }
            bool found = false;
            for (std::size_t i = 0; i < n_tagged; ++i)
                if (mesh_.tri_tag[i] == name) {
                    slab_of[i] = static_cast<int>(k);
                    found = true;
                }
            if (!found)
                throw std::runtime_error(
                    "[2D_FROZEN_GROUND] names a tag no mesh cell carries: " + name + ".");
        }
    frost_slabs_.reserve(rows.size());
    for (const auto& row : rows)
        frost_slabs_.push_back(row.second);
    frost_slab_of_ = std::move(slab_of);
    state_.frost_enthalpy.assign(n, 0.0);
    state_.frost_open.assign(n, 1.0);
    for (std::size_t i = 0; i < n; ++i)
        if (const frost::Slab* s = frozenGroundSlab(i)) {
            state_.frost_enthalpy[i] = frost::enthalpyAt(*s, s->init_temp);
            state_.frost_open[i] = frost::infiltrationFactor(*s, state_.frost_enthalpy[i]);
        }
}

void SurfaceRouter2D::advanceFrozenGround(const SimulationContext& ctx, double dt) {
    if (dt <= 0.0)
        return;
    const auto& snow = state_.snow.outputs();
    const std::size_t n = std::min(state_.frost_enthalpy.size(), state_.infil_rate.size());
    for (std::size_t i = 0; i < n; ++i) {
        const frost::Slab* const slab = frozenGroundSlab(i);
        if (!slab)
            continue;
        const frost::Slab& s = *slab;
        const int cell = static_cast<int>(i);
        // Each cell's own air temperature, as the mesh heat exchange reads it.
        const double air =
            (ctx.forcing.elementAirTempF(HeatElement::cell2d(cell), ctx.climate_state.temperature) -
             constants::F_AT_0C) /
            constants::F_PER_C;
        // Snow on the cell insulates the covered share of the ground.
        double cover = 0.0, swe = 0.0;
        if (state_.snow.owns(cell) && i < snow.size()) {
            cover = std::clamp(snow[i].cover_frac, 0.0, 1.0);
            swe = std::max(snow[i].swe_m, 0.0);
        }
        // Water infiltrates at the held rate only while the cell has water to give.
        const bool wet = state_.depth[i] > 0.0 || state_.liquidRainfall(cell) > 0.0;
        const double rate = wet ? std::max(state_.infil_rate[i], 0.0) : 0.0;
        const frost::Contact contacts[4] = {
            {(1.0 - cover) * frost::halfSlabConductance(s), air},
            {cover * frost::snowContactConductance(s, swe), std::min(air, 0.0)},
            {frost::deepConductance(s), s.deep_temp},
            {frost::kWaterCapacity * rate, std::max(air, 0.0)}};
        state_.frost_enthalpy[i] = frost::advance(s, state_.frost_enthalpy[i], contacts, 4, dt);
        state_.frost_open[i] = frost::infiltrationFactor(s, state_.frost_enthalpy[i]);
    }
}

void SurfaceRouter2D::coAdvanceStep(SimulationContext& ctx, double dt, double t, BatchPhase phase) {
    // LAZY_SOURCE_LANDING REBUILD: a batch that publishes state (a report or final batch, or
    // an advance batch that ends on a report instant or at the end of the run) must land the
    // lazy tier at its end.
    if (options_.lazy_source_landing != 0 && solver_) {
        const double end_ms = 1000.0 * (sim_time_ + dt) + 0.5;
        if (phase != BatchPhase::ADVANCE || end_ms >= ctx.next_report_ms ||
            end_ms >= ctx.options.totalDurationMs())
            solver_->requestLazyLanding();
    }
    if (dt <= 0.0)
        return;
    if (amr_dynamic_) {
        if (!amr_publish_error_.empty())
            throw std::runtime_error("AMR DYNAMIC publication failed: " + amr_publish_error_);
        if (common_stage_ || peer_passive_exchange_ || live_passive_exchange_ ||
            state_.runtime_forcings.active())
            throw std::runtime_error("AMR DYNAMIC does not run with a common source stage, a "
                                     "passive exchange or runtime forcings.");
    }
    if (peer_passive_exchange_) {
        if (peer_passive_exchange_->failed())
            throw std::runtime_error(peer_passive_exchange_->error());
        if (auto error = changingVolumeProfile(ctx, state_, /*integrated=*/false); !error.empty()) {
            peer_passive_exchange_->fail(
                "Material surface profile changed before producer effects.");
            throw std::invalid_argument(error);
        }
    }
    if (live_passive_exchange_) {
        if (live_passive_exchange_->failed())
            throw std::runtime_error(live_passive_exchange_->error());
        if (auto error = livePassiveProfile(); !error.empty()) {
            live_passive_exchange_->fail("Live passive exchange profile changed.");
            throw std::runtime_error(error);
        }
    }
    const double batch_start_ms = report_window_new_ms_;
    if (common_stage_)
        source_boundary_ready_ = false;
    perf::ScopedTimer tm_window(perf::sec_2d_window);
    // Report-time blend: when this batch reaches/crosses the next report
    // instant, capture the batch-start depth/head as the blend's old side
    // (~two full-mesh copies once per REPORT step, not per routing step).
    // The ms window mirrors ctx.elapsed_ms's `+= 1000*dt` recurrence —
    // under default per-routing-step coupling the sequences are identical.
    {
        const double window_end_ms = report_window_new_ms_ + 1000.0 * dt;
        if (window_end_ms >= ctx.next_report_ms) {
            ensureHostSurface(ISurfaceSolver::kHostHead | ISurfaceSolver::kHostDepth);
            // Under AMR DYNAMIC the snapshot is per authored cell, so its old side is the
            // publication of the batch start (a copy of state_ while nothing is coarsened).
            if (amr_dynamic_) {
                published_stale_ = true;
                publishIfStale();
            }
            const SurfaceStateData& old_side = amr_dynamic_ ? published_ : state_;
            std::copy(old_side.depth.begin(), old_side.depth.end(), report_old_depth_.begin());
            std::copy(old_side.head.begin(), old_side.head.end(), report_old_head_.begin());
            report_window_old_ms_ = report_window_new_ms_;
            report_old_valid_ = true;
        }
        report_window_new_ms_ = window_end_ms;
    }
    // Snapshot for computeCellContinuity, taken only on the batch whose
    // output refresh will consume it. The diagnostic is
    // (volume - old_volume)/dt against the END-OF-BATCH flux and source
    // rates, so its snapshot must be one batch old — not one refresh window
    // old — and every other batch's two full-mesh memcpys were pure cost.
    const bool refresh_due = refreshDue(ctx, dt);
    if (refresh_due) {
        // Plan S5: the span start is saved on the device when the backend holds the arrays and no
        // runtime forcing overlay is active (the overlay resolves its rates on the host only).
        const bool device_save =
            solver_ && !state_.runtime_forcings.active() && solver_->saveStateOnDevice();
        if (!device_save) {
            ensureHostSurface(ISurfaceSolver::kHostVolume | ISurfaceSolver::kHostDepth);
            state_.save_state();
            ledgersChangedOnHost(ISurfaceSolver::kHostSpanStart);
        }
    }

    if (!state_.coupling_native.empty())
        state_.coupling_flux = state_.coupling_native;
    else if (subcatch_cells_.active())
        subcatch_cells_.clearRates(state_.coupling_flux); // last batch's roof rates; base is 0
    if (!state_.coupling_native.empty() || subcatch_cells_.active())
        ++state_.coupling_epoch;

    // Outfalls were transferred conservatively after EACH 1D routing step.
    // Do not inject their volume again as a held source here. A changed
    // surface must also be published to plugin-owned state.
    if (outfall_state_changed_) {
        // CPU closures were updated only on the affected cells; those cells
        // are permanently pinned, so every backend's active set remains valid.
        // A plugin backend only needs the edited volumes uploaded; since plan S4 that happens as
        // the edit is made (advancePostRouting), so only a flag restored from a checkpoint uploads
        // here.
        if (!pinned_edits_uploaded_)
            solver_->syncPinnedVolumes(sim_time_);
        outfall_state_changed_ = false;
        pinned_edits_uploaded_ = false;
    }
    publishNodeRows(ctx);
    if (subsurface_.active())
        subsurface_.publishNodeConcentrations(ctx);

    // Rainfall / forcings on a coarse cadence: gage values change at the gage
    // timestep (minutes), and the per-cell interpolation apply is O(nt) — per
    // ~1 s routing step it was a measured overhead driver. Boundary values
    // resolve every step (cheap, perimeter-sized). forcing_dirty bypasses the
    // cadence: the forcing API just changed a prescription (or a one-shot
    // expired in clear_reset_forcings), so apply immediately — that keeps the
    // documented per-step RESET semantics under the batched co-advance.
    // Rain is applied as the 1D applies it: each gage's piecewise-constant
    // runoff-step rate (bookGageRates) integrated over this window, so a
    // window that straddles a record boundary gets the exact mean rather than
    // the end-of-window rate. A window with no rate change takes the rate
    // itself, not a rounded integral, so the field is only rebuilt when a
    // rate actually changes. A changed rate bypasses the cadence: holding
    // the old field for up to 30 s shifted and dropped whole 1-min records
    // (−12 % on a 1-min on/off storm at a 7 s routing step).
    co_forcing_elapsed_ += dt;
    const std::size_t n_gages = static_cast<std::size_t>(std::max(ctx.n_gages(), 0));
    const double report_s = ctx.next_report_ms / 1000.0;
    const bool rain_report_due =
        report_window_new_ms_ >= ctx.next_report_ms && report_s >= sim_time_ - 1e-8;
    std::vector<double> report_gage_depth;
    if (rain_report_due)
        report_gage_depth.assign(n_gages, 0.0);
    if (gage_rate_.size() == n_gages && n_gages > 0) {
        const double t0 = sim_time_, t1 = sim_time_ + dt;
        gage_window_rate_.resize(n_gages);
        for (std::size_t g = 0; g < n_gages; ++g) {
            const double d1 = gage_cum_[g] + gage_rate_[g] * std::max(0.0, t1 - gage_since_);
            gage_window_rate_[g] =
                (gage_since_ <= t0) ? gage_rate_[g] : (d1 - gage_window_depth_[g]) / dt;
            if (rain_report_due) {
                // Unlike a linear blend of the whole 2D window, this keeps
                // a short pulse entirely on its correct side of the report.
                const double d_report =
                    gage_since_ <= report_s
                        ? gage_cum_[g] + gage_rate_[g] * (report_s - gage_since_)
                        : gage_report_depth_[g];
                report_gage_depth[g] = d_report - gage_window_depth_[g];
            }
            gage_window_depth_[g] = d1;
        }
    }
    const std::vector<double>& rates =
        gage_window_rate_.size() == n_gages ? gage_window_rate_ : ctx.gages.rainfall;
    bool gage_changed = rain_gage_last_.size() != n_gages;
    for (std::size_t g = 0; !gage_changed && g < n_gages; ++g)
        gage_changed = rates[g] != rain_gage_last_[g];
    if (co_forcing_elapsed_ >= 30.0 || co_forcing_first_ || state_.forcing_dirty || gage_changed) {
        perf::ProcessTimer rain_timer(perf::ProcessPhase::surface_rain);
        // LAZY_SOURCE_LANDING REBUILD: the deferred span integrates the rates that held over
        // it, so land it before this refresh rewrites them.
        if (options_.lazy_source_landing != 0 && solver_)
            solver_->landLazySources();
        state_.forcing_dirty = false;
        state_.forcing_step_sync = false;
        updateRainfall(ctx);
        // E2 [2D_OPTIONS] EVAPORATION: YES (default) = forcing only, the
        // pre-E2 sink; CLIMATE = unforced cells take the project
        // [EVAPORATION] rate (climate_state.evap_rate is internal ft/s);
        // NO = the sink stays zero and forcing is ignored.
        const double evap_base = (options_.evaporation == 2)
                                     ? std::max(0.0, ctx.climate_state.evap_rate) * ucf::FT_TO_M
                                     : 0.0;
        std::fill(state_.evap_rate.begin(), state_.evap_rate.end(), evap_base);
        const bool evap_on = options_.evaporation != 0;
        for (std::size_t i = 0; i < state_.depth.size(); ++i) {
            if (state_.rainfall_forced[i] == 1)
                state_.rainfall[i] = state_.rainfall_force_val[i];
            else if (state_.rainfall_forced[i] == 2)
                state_.rainfall[i] += state_.rainfall_force_val[i];
            if (!evap_on)
                state_.evap_rate[i] = 0.0;
            else if (state_.evap_forced[i] == 1)
                state_.evap_rate[i] = state_.evap_force_val[i];
            else if (state_.evap_forced[i] == 2)
                state_.evap_rate[i] += state_.evap_force_val[i];
        }
        ++state_.rain_epoch;
        ++state_.evap_epoch;
        co_forcing_elapsed_ = 0.0;
        co_forcing_first_ = false;
    }

    if (state_.snow.active()) {
        // Interpolate caught precipitation with exactly the same spatial
        // weights as raw precipitation. Their ratio is the cell catch factor.
        auto caught = rates;
        for (std::size_t g = 0; g < caught.size(); ++g)
            caught[g] *= ctx.gages.snow_factor[g];
        std::vector<double> raw_cells, caught_cells;
        gageRatesToCells(ctx, rates, raw_cells);
        gageRatesToCells(ctx, caught, caught_cells);
        for (std::size_t i = 0; i < state_.snow_catch.size(); ++i)
            state_.snow_catch[i] = raw_cells[i] > 0 ? caught_cells[i] / raw_cells[i] : 1.;
        if (!common_stage_ && !(subsurface_.active() && options_.rk2Stages())) {
            auto rain = state_.rainfall;
            for (int i = 0; i < int(rain.size()); ++i)
                rain[i] = state_.runtime_forcings.rate(1, i, rain[i]);
            if (auto error =
                    state_.snow.advance(ctx, sim_time_, sim_time_ + dt, rain, state_.snow_catch);
                !error.empty())
                throw std::runtime_error(error);
        }
    }

    // Apply once per batch against the unforced base, never yesterday's
    // forced rate. Expiry and clear therefore restore the native value.
    if (state_.forcing_ever_set) {
        state_.coupling_native = state_.coupling_flux;
        for (std::size_t i = 0; i < state_.coupling_flux.size(); ++i) {
            if (state_.coupling_forced[i] == 1)
                state_.coupling_flux[i] = state_.coupling_force_val[i];
            else if (state_.coupling_forced[i] == 2)
                state_.coupling_flux[i] += state_.coupling_force_val[i];
        }
        ++state_.coupling_epoch;
    }
    // Roof subcatchments mapped to cells: the runoff gathered over the batch's routing steps
    // becomes a rate held over the batch, on top of the native or forced base, which every
    // backend integrates. The ledger books what was handed over as 1D -> 2D inflow; the
    // washoff rides the same rate and the surface books it in the species ledger.
    if (subcatch_cells_.active()) {
        ctx.mass_balance_2d.coupling_1d_to_2d_in +=
            subcatch_cells_.inject(state_.coupling_flux, mesh_, dt);
        subcatch_cells_.injectMass(state_.transport, mesh_, dt);
        ++state_.coupling_epoch;
    }

    if (rain_report_due) {
        // The spatial mapping is linear: rate×seconds maps to depth (m).
        // Capture forcings before clear_reset_forcings expires one-shot API
        // prescriptions. They apply uniformly over this executed window.
        // Under AMR DYNAMIC, per authored cell like rain_cum_ (plan §3.3); the cell forcings
        // are refused there, so their rows are skipped.
        gageRatesToCells(ctx, report_gage_depth, report_rain_cum_, /*authored_view=*/true);
        const MeshData& rain_mesh = amr_dynamic_ ? authored_mesh_ : mesh_;
        const bool cell_forcings = !amr_dynamic_;
        const double span = std::clamp(report_s - sim_time_, 0.0, dt);
        for (std::size_t i = 0; i < report_rain_cum_.size(); ++i) {
            if (cell_forcings && state_.rainfall_forced[i] == 1)
                report_rain_cum_[i] = state_.rainfall_force_val[i] * span;
            else if (cell_forcings && state_.rainfall_forced[i] == 2)
                report_rain_cum_[i] += state_.rainfall_force_val[i] * span;
            if (options_.rk2Stages() && subsurface_.active() &&
                !state_.runtime_forcings.rows.empty())
                if (const auto* forcing = state_.runtime_forcings.get(1, int(i)))
                    report_rain_cum_[i] = forcing->mode == 2
                                              ? report_rain_cum_[i] + forcing->rate * span
                                              : forcing->rate * span;
            const double area =
                common_stage_ ? common_stage_->meshWeatherArea(int(i)) : rain_mesh.tri_area[i];
            if (common_stage_)
                report_rain_cum_[i] = std::max(0.0, report_rain_cum_[i]);
            report_rain_cum_[i] = rain_cum_[i] + report_rain_cum_[i] * area;
        }
        report_rain_ms_ = ctx.next_report_ms;
    }

    // §5.5.2 (D-I1) — infiltration is a HELD rate on its own INFIL_STEP
    // cadence: recompute here (co-advance/routing cadence, after the rainfall
    // the kernels read has been refreshed) and hold it constant in between.
    // NEVER per marcher substep — that would be a different model and would
    // drag infiltration into the LTS tiering. updateRates advances the kernel
    // state of every model-carrying cell, active or not, so an inactive cell
    // does not present full initial capacity when rain finally arrives.
    // Entirely skipped (no loop, no allocation) when nothing resolved.
    if (infil_.active()) {
        infil_elapsed_ += dt;
        if (infil_elapsed_ >= infil_.stepSeconds()) {
            perf::ProcessTimer infil_timer(perf::ProcessPhase::surface_infil);
            if (options_.lazy_source_landing != 0 && solver_)
                solver_->landLazySources(); // the held infiltration rate is about to change
            // INFIL_MEMORY APPLIED: commit the histories to what the surface took over the
            // span accounted so far, then let the refresh start the next offer.
            if (infil_.appliedMemory() && !infil_applied_since_.empty()) {
                ensureHostLedgers(ISurfaceSolver::kLedgerMemory);
                infil_.commitApplied(infil_applied_since_, infil_offered_since_, infil_span_since_,
                                     surface::infiltrationFactors(ctx, t), options_.num_threads);
                std::fill(infil_offered_since_.begin(), infil_offered_since_.end(), 0.0);
                std::fill(infil_applied_since_.begin(), infil_applied_since_.end(), 0.0);
                infil_span_since_ = 0.0;
                ledgersChangedOnHost(ISurfaceSolver::kLedgerMemory);
            }
            ensureHostSurface(
                ISurfaceSolver::kHostDepth); // the capacity ramps on every cell's depth
            if (amr_dynamic_) {
                // A5' D4: the rates come from the authored cells, on a fresh publication of
                // their depths and rainfall; the run cells take the area-weighted sum.
                published_stale_ = true;
                publishIfStale();
                if (!amr_publish_error_.empty())
                    throw std::runtime_error("AMR DYNAMIC publication failed: " +
                                             amr_publish_error_);
                infil_.updateRates(authored_mesh_, published_, infil_elapsed_,
                                   surface::infiltrationFactors(ctx, t), options_.num_threads);
                amr_infil_rate_ = published_.infil_rate;
                amrInfilRatesToRun();
            } else {
                infil_.updateRates(mesh_, state_, infil_elapsed_,
                                   surface::infiltrationFactors(ctx, t), options_.num_threads,
                                   state_.frost_open.empty() ? nullptr : &state_.frost_open);
            }
            if (subsurface_.active())
                subsurface_.publishInfiltration(state_, infil_.stepSeconds(),
                                                common_stage_ ? sim_time_ : t);
            // The slabs then take this interval's heat from the rates just published (model
            // cells and aquifer-owned cells alike); the factor they publish limits the next
            // refresh.
            if (!state_.frost_open.empty())
                advanceFrozenGround(ctx, infil_elapsed_);
            infil_elapsed_ = 0.0;
        }
    }

    resolveBoundaryValues(ctx, t);

    // OPENSWMM_2D_HEAD_RAMP=1 (experimental, decoupling-viability study):
    // extrapolate each coupled node's 1D head linearly across the batch from
    // its batch-over-batch trend, instead of holding the batch-start head.
    // Serial marcher only (dynamic_cast); plugin backends run held heads.
    static const bool head_ramp = [] {
        const char* e = std::getenv("OPENSWMM_2D_HEAD_RAMP");
        return e && e[0] == '1';
    }();
    if (head_ramp) {
        if (auto* m = dynamic_cast<ExplicitInertialSolver*>(solver_.get())) {
            const std::size_t np = node_coupling_points_.size();
            if (ramp_prev_head_.size() != np) {
                ramp_prev_head_.assign(np, 0.0);
                ramp_prev_span_ = 0.0;
                for (std::size_t k = 0; k < np; ++k)
                    ramp_prev_head_[k] =
                        ctx.nodes
                            .head[static_cast<std::size_t>(node_coupling_points_[k].node_idx)] *
                        options_.len_1d_to_2d;
            }
            std::vector<double> slopes(np, 0.0);
            for (std::size_t k = 0; k < np; ++k) {
                const double h_now =
                    ctx.nodes.head[static_cast<std::size_t>(node_coupling_points_[k].node_idx)] *
                    options_.len_1d_to_2d;
                if (ramp_prev_span_ > 0.0)
                    slopes[k] = (h_now - ramp_prev_head_[k]) / ramp_prev_span_;
                ramp_prev_head_[k] = h_now;
            }
            ramp_prev_span_ = dt;
            m->setExchangeHeadSlopes(std::move(slopes));
        } else {
            static const bool told = [] {
                std::fprintf(stderr, "[openswmm 2D] OPENSWMM_2D_HEAD_RAMP is implemented by the "
                                     "CPU marcher only; this backend holds batch-start heads.\n");
                return true;
            }();
            (void)told;
        }
    }

    prepareMeshHeat(ctx, state_, dt);
    if (subsurface_.heat().active())
        subsurface_.heat().prepare();
    publishSpillVolumes(ctx);
    publishEqualizeAreas(ctx, dt);
    {
        // Offer the solver the Lie-split stage that follows this advance
        // (aging, first-order decay, reactions). A solver that holds the rows
        // on a device may run it there; applyAgingAndReactions() runs it on
        // the host otherwise.
        auto& tr = state_.transport;
        auto& stage = tr.stage;
        stage.done = false;
        stage.requested = tr.active() && dt > 0.0 &&
                          !(subsurface_.active() && options_.momentum == Momentum2D::FULL_SWE &&
                            options_.rk2Stages());
        if (stage.requested) {
            stage.dt = dt;
            stage.volume_to_1d = options_.flow_2d_to_1d;
            stage.dry_depth = options_.dry_depth;
            const auto np = static_cast<std::size_t>(tr.n_pollut);
            stage.decay_factor.assign(np, 1.0);
            stage.decays.assign(np, 0);
            for (std::size_t p = 0; p < np; ++p) {
                const double k = ctx.pollutants.k_decay[p];
                if (k != 0.0) {
                    stage.decays[p] = 1;
                    stage.decay_factor[p] = ::openswmm::twoD::libm::exp(-k * dt);
                }
            }
            stage.reactions =
                tr.n_msx > 0 && transport::ardReactionsActive(ctx) ? &ctx.reactions : nullptr;
        }
    }
    {
        perf::ScopedTimer tm_adv(perf::sec_2d_advance);
        if (live_passive_exchange_) {
            using Phase = quality::PassiveStorageExchange::Phase;
            if (live_passive_exchange_->receipts().changingVolume())
                if (auto error = changingVolumeProfile(ctx, state_); !error.empty()) {
                    live_passive_exchange_->fail(
                        "Changing-volume physical profile changed before producer effects.");
                    throw std::runtime_error(error);
                }
            const auto publication = phase == BatchPhase::ADVANCE  ? Phase::ADVANCE
                                     : phase == BatchPhase::REPORT ? Phase::REPORT
                                                                   : Phase::FINAL;
            live_passive_exchange_->beginWindow(ctx, state_, batch_start_ms, report_window_new_ms_,
                                                publication);
            struct Borrow {
                SurfaceStateData& state;
                quality::LivePassiveStorageExchange& owner;
                bool complete = false;
                ~Borrow() {
                    state.live_passive_exchange = nullptr;
                    if (!complete)
                        owner.fail("Live passive exchange advance failed; journal retained.");
                }
            } borrow{state_, *live_passive_exchange_};
            state_.live_passive_exchange = live_passive_exchange_;
            solver_->advance(sim_time_, sim_time_ + dt);
            live_passive_exchange_->seal(ctx, solver_->last_coupling_exchange());
            borrow.complete = true;
        } else if (peer_passive_exchange_) {
            using Phase = quality::PassiveStorageExchange::Phase;
            if (!peer_window_)
                throw std::invalid_argument("Material surface has no funding channel");
            const auto publication = phase == BatchPhase::ADVANCE  ? Phase::ADVANCE
                                     : phase == BatchPhase::REPORT ? Phase::REPORT
                                                                   : Phase::FINAL;
            peer_passive_exchange_->begin(
                peer_window_->ready(publication, batch_start_ms, report_window_new_ms_));
            struct BorrowPeer {
                SurfaceStateData& state;
                quality::PeerPassiveStorageProducer& producer;
                bool complete = false;
                ~BorrowPeer() {
                    state.live_passive_exchange = nullptr;
                    if (!complete)
                        producer.fail("Material surface advance failed; journal retained.");
                }
            } borrow{state_, *peer_passive_exchange_};
            state_.live_passive_exchange = peer_passive_exchange_;
            solver_->advance(sim_time_, sim_time_ + dt);
            peer_window_->returned(peer_passive_exchange_->seal(solver_->last_coupling_exchange()));
            borrow.complete = true;
        } else {
            solver_->advance(sim_time_, sim_time_ + dt); // always reaches target
        }
    }
    // Plugin solvers publish gross accepted boundary volumes without touching
    // the engine-owned receipt map across the shared-library boundary. Drain
    // once, before reporting/checkpoint/API consumers can observe this step.
    if (!state_.boundary_in_applied.empty()) {
        for (std::size_t k = 0; k < state_.boundary_receipt_slots.size(); ++k) {
            const int slot = state_.boundary_receipt_slots[k];
            boundary_.ensureReceipt(slot, state_.transport.n_species);
            auto& receipt = boundary_.receipts.at(slot);
            const double incoming = state_.boundary_in_applied[k];
            const double outgoing = state_.boundary_out_applied[k];
            receipt.water_in += incoming;
            receipt.water_out += outgoing;
            receipt.applied += incoming - outgoing;
            receipt.requested += state_.boundary_requested[k];
            receipt.last_flow = state_.boundary_last_flow[k];
            receipt.last_dt = state_.boundary_last_dt[k];
            // Species the boundary water carried, as the CPU marcher books them.
            const auto ns = static_cast<std::size_t>(state_.transport.n_species);
            if (state_.boundary_applied_mass.size() == state_.boundary_receipt_slots.size() * ns)
                for (std::size_t r = 0; r < ns; ++r) {
                    double& requested = state_.boundary_requested_mass[k * ns + r];
                    double& applied = state_.boundary_applied_mass[k * ns + r];
                    receipt.requested_mass[r] += requested;
                    receipt.applied_mass[r] += applied;
                    if (static_cast<int>(r) == state_.transport.temp_row) {
                        receipt.heat_requested += requested * options_.water_heat_capacity;
                        receipt.heat_applied += applied * options_.water_heat_capacity;
                    }
                    requested = applied = 0.0;
                }
            state_.boundary_requested[k] = 0.0;
            state_.boundary_in_applied[k] = 0.0;
            state_.boundary_out_applied[k] = 0.0;
        }
    }
    if (auto error = subsurface_.refreshPorewaterContactLedger(); !error.empty())
        throw std::runtime_error("[2D porewater] " + error);
    advanceRemainingGroundColumns(mesh_, options_, state_, dt);
    if (state_.heat.ground_column && subsurface_.heat().active())
        for (std::size_t i = 0; i < state_.heat.aquifer_owned.size(); ++i)
            if (state_.heat.aquifer_owned[i])
                subsurface_.heat().refreshView(int(i), subsurface_.transport());
    if (state_.heat.enabled && std::any_of(state_.heat.failures.begin(), state_.heat.failures.end(),
                                           [](int failed) { return failed != 0; }))
        throw std::runtime_error(
            "[2D heat] Nonfinite thermal update; refine the thermal step or check forcing/material values.");
    for (std::size_t i = 0; i < subsurface_.heat().cells.size(); ++i) {
        const auto& cell = subsurface_.heat().cells[i];
        if (cell.failed)
            throw std::runtime_error("[2D ground heat] Cell " + std::to_string(i + 1) + ": " +
                                     cell.error);
    }
    sim_time_ += dt;
    applyAgingAndReactions(ctx, dt); // S4: Lie-split after the advance

    // Junction ledger: the marcher integrated ∫Q_k dt (m³, + = 2D→1D drain)
    // per live point at substep cadence. Book the batch volume (1D ft³)
    // through the delivery QUEUE so assembleLateralInflows drains it at a
    // uniform rate over the batch span instead of a single-step pulse —
    // cleared then accumulated so points sharing a node sum correctly.
    const std::vector<double>& exch = solver_->last_coupling_exchange();
    if (common_stage_) {
        for (std::size_t k = 0; k < exch.size(); ++k)
            coupling_cum_applied_[static_cast<std::size_t>(node_coupling_points_[k].cell_idx)] -=
                exch[k];
    }
    if (!exch.empty()) {
        for (const auto& cp : node_coupling_points_)
            ctx.nodes.coupling_volume[static_cast<std::size_t>(cp.node_idx)] = 0.0;
        const std::size_t n = std::min(exch.size(), node_coupling_points_.size());
        for (std::size_t k = 0; k < n; ++k) {
            const auto ni = static_cast<std::size_t>(node_coupling_points_[k].node_idx);
            ctx.nodes.coupling_volume[ni] += exch[k] * options_.flow_2d_to_1d;
        }
        // #357: the spill the law asked for beyond the per-step pond budget (eq. 9-30b), per
        // node, into the run's statistics for the Coupled Node Spill Cap Summary. No water
        // moved, so it is no continuity term.
        const std::vector<double>& asked = solver_->last_spill_asked();
        const std::vector<double>& withheld = solver_->last_spill_withheld();
        const std::size_t nn =
            std::min({asked.size(), withheld.size(), ctx.coupled_spill_withheld.size()});
        for (std::size_t ni = 0; ni < nn; ++ni) {
            ctx.coupled_spill_asked[ni] += asked[ni];
            if (!(withheld[ni] > 0.0))
                continue;
            ctx.coupled_spill_withheld[ni] += withheld[ni];
            ++ctx.coupled_spill_capped_steps[ni];
            if (ctx.coupled_spill_first_capped[ni] == 0.0)
                ctx.coupled_spill_first_capped[ni] = ctx.current_date;
        }
        // S3 (D-2DT4, 2D→1D half): the drain's species mass, booked per point
        // by the marcher at the CELL's concentration (conc·m³), goes straight
        // to the node's mass QUEUE in 1D mass units (conc·ft³) — the same
        // m³→ft³ factor the volume takes, so mass/volume stays the cell's
        // concentration exactly. assembleLateralInflows drains both queues by
        // one rule. exch_mass is drain-only (≥ 0); the spill side is booked on
        // the 2D cell from nodes.conc and needs no queue (see the marcher).
        {
            const auto& tr = state_.transport;
            const auto ns = static_cast<std::size_t>(tr.n_species);
            // Under the legacy-style 1D mix the node receives the GROSS drain mass with the
            // gross drain water that carried it, and the gross spill leaves as its own volume
            // (NodeData::coupling_drain_queue). The FV transport mixes its own water graph and
            // keeps the paired net delivery below; the passive exchanges queue nothing here.
            const bool gross = !live_passive_exchange_ && !peer_passive_exchange_ && ns > 0 &&
                               ctx.options.routing_model != RoutingModel::FV;
            ctx.nodes.coupling_gross = gross;
            if (!live_passive_exchange_ && !peer_passive_exchange_ && ns > 0 &&
                !tr.exch_mass.empty()) {
                for (std::size_t k = 0; k < n; ++k) {
                    const auto ni = static_cast<std::size_t>(node_coupling_points_[k].node_idx);
                    // Each row's queue checks its own bounds below; the pollutant queue is
                    // strided by pollutants, not by rows.
                    if (ni >= static_cast<std::size_t>(ctx.n_nodes()) ||
                        (k + 1) * ns > tr.exch_mass.size())
                        continue;
                    if (gross && ni < ctx.nodes.coupling_drain_queue.size()) {
                        const double spill = k < tr.exch_spill.size() ? tr.exch_spill[k] : 0.0;
                        // Gross water whose difference is the point's net exchange.
                        const double drain = std::max(0.0, exch[k] + spill);
                        ctx.nodes.coupling_drain_queue[ni] += drain * options_.flow_2d_to_1d;
                        ctx.nodes.coupling_spill_queue[ni] +=
                            (drain - exch[k]) * options_.flow_2d_to_1d;
                        // The spill this point queued and the species the marcher credited it
                        // with, for the correction after the 1D removes it (applySpillQuality).
                        if (spill_correction_) {
                            if (spill_owed_.size() != node_coupling_points_.size()) {
                                spill_owed_.assign(node_coupling_points_.size(), 0.0);
                                spill_credited_.assign(node_coupling_points_.size() * ns, 0.0);
                            }
                            spill_owed_[k] += (drain - exch[k]) * options_.flow_2d_to_1d;
                            if ((ni + 1) * ns <= node_row_conc_.size())
                                for (std::size_t sp = 0; sp < ns; ++sp)
                                    spill_credited_[k * ns + sp] +=
                                        spill * node_row_conc_[ni * ns + sp];
                        }
                    }
                    // The exchange flip-flops across the rim within one
                    // window, and the VOLUME side nets (exch_ = ∫Q dt,
                    // signed) while exch_mass holds the drain GROSS. Handing
                    // the node gross mass with net water made a junction fed
                    // at c0 read ABOVE c0 (the check measured 4.31). The
                    // spill pairs against this window's own drain first —
                    // min(spill, drain) of it, at the node's published
                    // concentration, comes back out of the queued mass — and
                    // only the net-negative remainder is the part §2.1's
                    // implicit-CSTR argument covers (the node's volume drop
                    // removes it at the mixed concentration).
                    const double S = (k < tr.exch_spill.size()) ? tr.exch_spill[k] : 0.0;
                    const double D = exch[k] + S; // gross drain volume
                    const double paired = std::min(S, (D > 0.0 ? D : 0.0));
                    // S4: rows route by kind — pollutant rows to the
                    // np-strided species queue, the age and temperature rows
                    // to their scalar queues, and (review D1, 2026-10-15)
                    // reaction-species rows to the species mass queue that
                    // feeds msx_ext_mass_in. They used to go nowhere and the
                    // mass stayed in lost_coupling. The pairing reads the
                    // published node ROW value, so the temperature row pairs
                    // against the node temperature.
                    const auto nmsx = static_cast<std::size_t>(tr.n_msx);
                    const auto nsp_all = static_cast<std::size_t>(ctx.reactions.n_species());
                    auto& mq = ctx.reactions.msx_coupling_queue;
                    if (nmsx > 0 && mq.size() != static_cast<std::size_t>(ctx.n_nodes()) * nsp_all)
                        mq.assign(static_cast<std::size_t>(ctx.n_nodes()) * nsp_all, 0.0);
                    for (std::size_t sp = 0; sp < ns; ++sp) {
                        double inc = tr.exch_mass[k * ns + sp];
                        // Under the FV record the node pairs all its coupling water at once
                        // (recordFvOutflow).
                        if (!gross && !fv_outflow_correction_ && paired > 0.0 &&
                            (ni + 1) * ns <= node_row_conc_.size())
                            inc -= paired * node_row_conc_[ni * ns + sp];
                        double* row = couplingQueueRow(ctx, ni, sp);
                        if (!row)
                            continue;
                        *row += inc * options_.flow_2d_to_1d;
                        // Mass cannot be owed: a spill richer than the drain
                        // (node above the cell) can push the pairing past
                        // the queued mass by round-off; the floor keeps the
                        // queue a mass. Not for the SIGNED temperature row.
                        if (*row < 0.0 && !tr.signedRow(static_cast<int>(sp)))
                            *row = 0.0;
                    }
                }
            }
        }
    }

    // Boundary ledger: the marcher published the WINDOW-MEAN applied flux in
    // the boundary slots, so −flux·dt recovers the exact ∫F_applied dt.
    ensureHostCells(ISurfaceSolver::kHostEdgeFlux); // the boundary slots only
    for (const int idx : bc_nonwall_slots_)
        boundary_.edge_bc_cum_flux[idx] += -state_.edge_flux[idx] * dt;

    // Ledgers every batch (accumulateMassBalance reads coupling_volume as
    // "this batch's exchange", so it MUST run before the queue move below) …
    accumulateMassBalance(ctx, dt);
    if (common_stage_)
        common_stage_->synchronizeSurfaceLedgers(ctx);

    // G1: the aquifer's node exchange rides the same 1D delivery channel as
    // the surface's — to the node they are the same thing, water arriving
    // over the batch span — but it is booked HERE, and the position is the
    // whole point.
    //
    // Two things above would eat it otherwise, and both did:
    //
    //  1. The surface pass a few lines up CLEARS `coupling_volume` for every
    //     surface coupling point before accumulating `exch`. Booked before
    //     that, an aquifer exchange on a node that ALSO has a surface
    //     coupling point is silently zeroed — the water leaves the aquifer
    //     ledger and never reaches the pipe. (The original comment here said
    //     exactly that and the code then did it anyway.)
    //  2. `accumulateMassBalance` reads `coupling_volume` back and books it
    //     as `coupling_2d_to_1d_out` — a SURFACE term. Booked before that,
    //     aquifer→pipe water is reported as surface exchange the surface
    //     never lost, and the 2D surface continuity error grows by exactly
    //     that volume.
    //
    // After both, the node still receives everything: `coupling_volume` is
    // consumed by assembleLateralInflows at the start of the next routing
    // step, not here. The aquifer's own ledger term is `led_node` (see
    // swmm_gw2d_get_ledger), which is where this volume is accounted — it
    // must not appear in the surface ledger as well.
    if (subsurface_.active()) {
        const auto& nv = subsurface_.nodeExchangeVolumes();
        for (std::size_t ni = 0; ni < nv.size(); ++ni) {
            if (nv[ni] == 0.0)
                continue;
            if (ni < ctx.nodes.coupling_volume.size())
                ctx.nodes.coupling_volume[ni] += nv[ni] * options_.flow_2d_to_1d;
            // Bed inflow carries the aquifer mass queued below; the recharge direction is
            // booked as exfiltration there, not as a spill.
            if (ctx.nodes.coupling_gross && nv[ni] > 0.0 &&
                ni < ctx.nodes.coupling_drain_queue.size())
                ctx.nodes.coupling_drain_queue[ni] += nv[ni] * options_.flow_2d_to_1d;
        }
        // T7.4: the tuple rides the same channel as the volume. Aquifer →
        // node mass goes into the node's coupling QUEUES, which
        // assembleLateralInflows drains to the quality solver's inlets over
        // the batch span — the surface's own path, so a node cannot tell
        // (or need to tell) which 2D domain a parcel came from. The
        // reverse direction, a node recharging the aquifer, is a LOSS the
        // 1D quality continuity never had a row for; it is booked here so
        // the balance closes.
        flushAquiferNodeSpecies(ctx);
    }
    // Under FV routing the node pays its net coupling outflow through the FV transport; pair the
    // batch's water per node now, while the aquifer still holds its bed volumes.
    if (fv_outflow_correction_)
        recordFvOutflow(ctx, exch);
    if (subsurface_.active())
        subsurface_.resetNodeExchangeVolumes();
    // Uncertainty ensemble, after the deterministic batch is complete and its
    // exchange published: state_.depth is now the post-step h_det the ensemble
    // anchors on, and last_coupling_exchange() holds this batch's Q_det.
    // Read-only — see the ROM block below.
    advanceROM(ctx, dt);

    // … then hand the batch's junction volumes to the delivery QUEUE so
    // assembleLateralInflows drains them at a uniform rate over the batch
    // span instead of a single-step pulse.
    if (!exch.empty()) {
        bool queued = false;
        for (const auto& cp : node_coupling_points_) {
            const auto ni = static_cast<std::size_t>(cp.node_idx);
            if (ctx.nodes.coupling_volume[ni] != 0.0) {
                ctx.nodes.coupling_queue[ni] += ctx.nodes.coupling_volume[ni];
                ctx.nodes.coupling_volume[ni] = 0.0;
                queued = true;
            }
        }
        if (queued)
            ctx.coupling_delivery_remaining = std::max(ctx.coupling_delivery_remaining, dt);
    }
    if (live_passive_exchange_)
        live_passive_exchange_->observeWaterBooking(ctx);
    state_.clear_reset_forcings();
    resetWindowAccumulators();

    // … but the full-mesh OUTPUT refresh (vertex heads, gradients, velocity,
    // render depths, statistics, per-cell continuity) only on a report-scale
    // cadence: six 228k-cell passes per ~1 s routing step were measured at
    // ~90 ms/step — 20× the marcher's own advance cost. Outputs are consumed
    // at REPORT_STEP granularity; exchange/outfall heads use solver-fresh
    // state.head directly, not these derived fields.
    co_refresh_elapsed_ += dt;
    if (refresh_due) {
        // Plan S5: on the device when the backend holds the arrays and no runtime forcing overlay
        // is active; otherwise the host path, which first pulls whatever the device holds and
        // then hands its results back, so either side can take the next refresh.
        const bool device_stats = solver_ && !state_.runtime_forcings.active() &&
                                  solver_->refreshStatisticsOnDevice(dt, co_refresh_elapsed_);
        if (!device_stats) {
            ensureHostSurface(ISurfaceSolver::kHostSurface);
            // dt, not the refresh span: old_volume was snapshotted at the top of
            // THIS batch, and the flux/source rates the residual is measured
            // against are this batch's end-of-step values.
            computeCellContinuity(mesh_, state_, options_, dt);
            if (!(options_.momentum == Momentum2D::FULL_SWE && solver_->publishMomentumVelocity()))
                computeFaceVelocity(mesh_, state_, options_);
            // The cumulative envelopes DO integrate over the refresh span: this
            // sample stands for the whole window in stat_cum_volume.
            if (amr_dynamic_) {
                // The statistics live on the authored mesh (plan §3.3): publish, then
                // integrate there. The run state's own envelopes are never read.
                published_stale_ = true;
                publishIfStale();
                if (!amr_publish_error_.empty())
                    throw std::runtime_error("AMR DYNAMIC publication failed: " +
                                             amr_publish_error_);
                published_.update_statistics(authored_mesh_.tri_area, co_refresh_elapsed_,
                                             options_.num_threads);
            } else {
                state_.update_statistics(mesh_.tri_area, co_refresh_elapsed_, options_.num_threads);
            }
            ledgersChangedOnHost(ISurfaceSolver::kHostStats | ISurfaceSolver::kHostVelocity);
        }
        co_refresh_elapsed_ = 0.0;

        // Reassemble the ROM's reduced operator on this same output-refresh
        // cadence, right after computeFaceVelocity gives it a fresh flow
        // direction — this is the "basis-update cadence" the operator is
        // meant to move on, not per routing step.
        refreshROMOperator();
    }

    // Render fields on the REPORT_STEP grid. They feed the output snapshot and
    // the bulk API getters and nothing else — no solver term, no coupling head
    // reads them — so running them on the 30 s statistics cadence did six
    // full-mesh passes for every one a consumer could see. A reader arriving
    // off-grid gets them refreshed on demand (refreshRenderFieldsIfStale).
    render_dirty_ = true;
    co_render_elapsed_ += dt;
    const double render_dt =
        std::max(dt, ctx.options.report_step > 0.0 ? ctx.options.report_step : 30.0);
    if (co_render_elapsed_ >= render_dt)
        refreshRenderFields();
    if (common_stage_) {
        static_cast<ExplicitInertialSolver*>(solver_.get())->refreshSourceResultBoundary();
        source_boundary_ready_ = true;
    }
    // AMR DYNAMIC (plan §4.4): adapt at the end of the batch, after every receipt of this
    // batch has been booked and before the next batch starts. The final batch does not adapt.
    if (amr_dynamic_) {
        published_stale_ = true;
        amrAdaptIfDue(ctx, dt, phase == BatchPhase::FINAL);
    }
}

/**
 * @brief Append positive live non-outfall coupling head derivatives in native hydraulic units.
 * @param[in] ctx Matching live native node heads/depths and prepared coupling model.
 * @param[in,out] out Existing vector retained; appends (zero-based node index,G) per positive
 * point, where G is ft3/s per ft of native 1D head. Entries for shared nodes are not aggregated
 * here.
 * @note Inactive router returns. Evaluates current SI law then multiplies flow and length
 * conversion; no state/canonical water/calendar mutation. Allocation may leave an appended
 * prefix. Requires stable mesh/native views; caller sums point derivatives in its hydraulic
 * assembly.
 */
void SurfaceRouter2D::computeCouplingConductances(const SimulationContext& ctx,
                                                  std::vector<std::pair<int, double>>& out) const {
    if (!active_)
        return;
    ensureHostCells(ISurfaceSolver::kHostHead | ISurfaceSolver::kHostDepth);
    // G in SI is m³/s per metre of (2D-frame) 1D head; the 1D consumes ft³/s
    // per ft of its own head: flow_2d_to_1d converts the flow, len_1d_to_2d
    // converts per-metre → per-foot.
    const double to_1d = options_.flow_2d_to_1d * options_.len_1d_to_2d;
    for (const auto& cp : node_coupling_points_) {
        const double g = computeNodeCouplingDQdh1d(cp, mesh_, state_, ctx.nodes, options_);
        if (g > 0.0)
            out.emplace_back(cp.node_idx, g * to_1d);
    }
}

void SurfaceRouter2D::romStoreOutfalls(std::vector<int>& nodes,
                                       std::vector<std::vector<int>>& seeds) const {
    nodes.clear();
    seeds.clear();
    if (!active_)
        return;
    for (const auto& cp : coupling_points_) {
        if (!cp.is_outfall)
            continue;
        std::size_t k = 0;
        while (k < nodes.size() && nodes[k] != cp.node_idx)
            ++k;
        if (k == nodes.size()) {
            nodes.push_back(cp.node_idx);
            seeds.emplace_back();
        }
        auto& cells = seeds[k];
        if (cp.vertex_idx >= 0) {
            for (int s = mesh_.vert_stencil_ptr[cp.vertex_idx]; s < mesh_.vert_stencil_ptr[cp.vertex_idx + 1]; ++s)
                cells.push_back(mesh_.vert_stencil_idx[s]);
        } else {
            cells.push_back(cp.cell_idx);
        }
        for (int s = cp.head_begin; s < cp.head_end; ++s)
            if (s >= 0 && s < static_cast<int>(coupling_head_cells_.size()))
                cells.push_back(coupling_head_cells_[static_cast<std::size_t>(s)]);
    }
}

void SurfaceRouter2D::romStoreManholes(const SimulationContext& ctx, std::vector<int>& nodes,
                                       std::vector<std::vector<int>>& stencils,
                                       std::vector<double>& G_ft2s) const {
    nodes.clear();
    stencils.clear();
    G_ft2s.clear();
    if (!active_)
        return;
    const double to_1d = options_.flow_2d_to_1d * options_.len_1d_to_2d;
    for (const auto& cp : node_coupling_points_) {
        const double g = computeNodeCouplingDQdh1d(cp, mesh_, state_, ctx.nodes, options_) * to_1d;
        std::vector<int> cells{cp.cell_idx};
        for (int s = cp.head_begin; s < cp.head_end; ++s)
            if (s >= 0 && s < static_cast<int>(coupling_head_cells_.size()))
                cells.push_back(coupling_head_cells_[static_cast<std::size_t>(s)]);
        // The live list carries no vertex index: take it from the full list.
        for (const auto& full : coupling_points_) {
            if (full.is_outfall || full.node_idx != cp.node_idx || full.vertex_idx < 0)
                continue;
            for (int s = mesh_.vert_stencil_ptr[full.vertex_idx]; s < mesh_.vert_stencil_ptr[full.vertex_idx + 1]; ++s)
                cells.push_back(mesh_.vert_stencil_idx[s]);
        }
        std::size_t k = 0;
        while (k < nodes.size() && nodes[k] != cp.node_idx)
            ++k;
        if (k == nodes.size()) {
            nodes.push_back(cp.node_idx);
            stencils.push_back(std::move(cells));
            G_ft2s.push_back(g);
        } else {
            stencils[k].insert(stencils[k].end(), cells.begin(), cells.end());
            G_ft2s[k] += g;
        }
    }
}

double SurfaceRouter2D::romCellDvolDeta(int c) const {
    const double area = mesh_.tri_area[static_cast<std::size_t>(c)];
    if (options_.cell_closure != CellClosure2D::VFR)
        return state_.depth[static_cast<std::size_t>(c)] > 0.0 ? area : 0.0;
    const double eta = state_.head[static_cast<std::size_t>(c)];
    const double h = 1.0e-3;
    const double dd = meanDepthFromHead(mesh_, options_, c, eta + h) - meanDepthFromHead(mesh_, options_, c, eta - h);
    return area * dd / (2.0 * h);
}

// G-X4 (2026-09-20): freeze the aquifer's side of the conduit exchange for
// the routing step about to run. The two loss laws then need nothing but the
// conduit row: a table elevation relative to the conduit's own mid invert, a
// conductivity, a path length and a gain budget. Everything unit- and
// datum-dependent is settled here, once per step per conduit, instead of in
// the Picard loop.
namespace {
/// G-X4: the share of a cell's drainable water a conduit may take in one
/// routing step — the node exchange's `kFaceShare` (G-X1), for the same
/// reason: a sink allowed the whole cell in one step oscillates.
constexpr double kLinkFaceShare = 0.5;
} // namespace

// ---------------------------------------------------------------------------
// T7.4 — the 1D ⇄ aquifer quality seam
// ---------------------------------------------------------------------------

/**
 * @brief Read a conduit's native concentration for one canonical aquifer transport row.
 * @param[in] ctx Matching native conduit pollutant/MSX concentration, age s and temperature degC
 * views.
 * @param[in] link Valid nonnegative zero-based link index in the resolved prepared model.
 * @param[in] s Valid nonnegative row below tr.n_species.
 * @param[in] tr Stable groundwater canonical row names/kinds matching native species identities.
 * @return Available pollutant/MSX concentration, age s or temperature degC; zero when
 * corresponding published native vector entry/kind is absent. No conversion, allocation or
 * mutation occurs.
 * @note Requires valid row/name indices; this helper does not fully bounds-check model metadata.
 */
double SurfaceRouter2D::linkRowConc(const SimulationContext& ctx, int link, int s,
                                    const SubsurfaceTransportState& tr) const {
    const auto ul = static_cast<std::size_t>(link);
    if (s == tr.age_row) {
        return (ul < ctx.water_age_state.link_age.size()) ? ctx.water_age_state.link_age[ul] : 0.0;
    }
    if (s == tr.temp_row) {
        return (ul < ctx.heat_state.link_temp.size()) ? ctx.heat_state.link_temp[ul] : 0.0;
    }
    // Review F21 (2026-10-15): reaction-species rows read the conduit's
    // published species concentration; they used to read nothing, so a
    // leaking pipe delivered water without its species.
    if (s >= tr.n_pollut && s < tr.n_pollut + tr.n_msx) {
        const auto ns = static_cast<std::size_t>(ctx.reactions.n_species());
        const auto k =
            ul * ns + static_cast<std::size_t>(ctx.reactions.find_species(tr.row_names[s]));
        return (k < ctx.reactions.msx_link_conc.size()) ? ctx.reactions.msx_link_conc[k] : 0.0;
    }
    if (s < tr.n_pollut) {
        const int np = ctx.n_pollutants();
        const auto k = ul * static_cast<std::size_t>(np) + static_cast<std::size_t>(s);
        if (np > 0 && k < ctx.links.conc.size())
            return ctx.links.conc[k];
    }
    return 0.0;
}

/**
 * @brief Deliver pending aquifer-to-node native inventories and book reverse pollutant/MSX
 * seepage loss.
 * @param[in,out] ctx Matching node native queues/concentrations, reaction mapping and quality
 * ledgers.
 * @note Active native aquifer with nonempty node_out_mass required; otherwise returns. Converts
 * concentration*m3 to concentration*ft3 (age/temperature likewise), appends by kind to node
 * queues, and books node-to-ground recharge native loss using accepted node water receipts.
 * Clears the full node_out_mass vector after delivery; does not clear node water, which the
 * caller drains separately. Missing destination extents are skipped, not grown except MSX queue.
 * Requires matching positive species/node strides and stable prepared IDs; allocation may throw
 * after partial delivery. Exactly once consumption and exclusive context/GW access required; no
 * hydraulic or calendar advance.
 */
void SurfaceRouter2D::flushAquiferNodeSpecies(SimulationContext& ctx) {
    auto& gtr = subsurface_.transport();
    if (!gtr.active() || gtr.node_out_mass.empty())
        return;
    const auto& nv = subsurface_.nodeExchangeVolumes();
    const int np = ctx.n_pollutants();
    const auto nn = gtr.node_out_mass.size() / static_cast<std::size_t>(gtr.n_species);

    for (std::size_t ni = 0; ni < nn; ++ni) {
        for (int sp = 0; sp < gtr.n_species; ++sp) {
            const double m2d = gtr.node_out_mass[static_cast<std::size_t>(sp) * nn + ni];
            if (m2d == 0.0)
                continue;
            // Same unit factor the volume takes, so mass/volume stays the
            // cell's concentration through the conversion.
            const double m = m2d * options_.flow_2d_to_1d;
            if (sp < gtr.n_pollut && np > 0) {
                const auto k = ni * static_cast<std::size_t>(np) + static_cast<std::size_t>(sp);
                // T7.4b (2026-09-21): the QUEUE is the only booking. Adding
                // `qual_routing_gw_in` here as well counted one transfer in
                // two inflow rows: the queue is drained into
                // `coupling_qual_inflow`, which `addCouplingLoads` already
                // books as `qual_routing_ex_in`. Measured on a deck whose
                // whole quality budget is aquifer → J1 → outfall, the
                // duplicate was a 49.7 % continuity error; removing it takes
                // that deck to ≈ −0.5 %.
                //
                // The attribution cost is real and recorded: aquifer→node
                // mass now reports under the 2D coupling inflow row rather
                // than "Groundwater Inflow". Giving it its own row means
                // tagging the queued mass by origin — the queue is shared
                // with the 2D surface's drain — which is a NodeData and
                // QualityRouting change, not a router one.
                if (k < ctx.nodes.coupling_qual_queue.size())
                    ctx.nodes.coupling_qual_queue[k] += m;
            } else if (sp == gtr.age_row) {
                if (ni < ctx.nodes.coupling_age_vol_queue.size())
                    ctx.nodes.coupling_age_vol_queue[ni] += m;
            } else if (sp == gtr.temp_row) {
                if (ni < ctx.nodes.coupling_temp_vol_queue.size())
                    ctx.nodes.coupling_temp_vol_queue[ni] += m;
            } else if (sp >= gtr.n_pollut && sp < gtr.n_pollut + gtr.n_msx) {
                // Review F21 (2026-10-15): the species mass queue, drained
                // into msx_ext_mass_in with the bed's water. It used to stay
                // booked out of the aquifer and reach nothing.
                const auto nsp_all = static_cast<std::size_t>(ctx.reactions.n_species());
                auto& mq = ctx.reactions.msx_coupling_queue;
                if (mq.size() != static_cast<std::size_t>(ctx.n_nodes()) * nsp_all)
                    mq.assign(static_cast<std::size_t>(ctx.n_nodes()) * nsp_all, 0.0);
                const std::size_t k =
                    ni * nsp_all +
                    static_cast<std::size_t>(ctx.reactions.find_species(gtr.row_names[sp]));
                if (k < mq.size())
                    mq[k] += m;
            }
        }
    }

    // The other direction: a node that RECHARGED the aquifer gave up mass
    // the 1D quality balance had no row for. The water left through
    // `coupling_volume` and the node's concentration is unchanged, so the
    // mass left implicitly with the volume — book it as the exfiltration
    // loss it is, or the 1D continuity error grows by exactly this.
    //
    // Not under FV: there the recharge leaves the node as part of its
    // negative coupling inflow, which the 1D quality transport already books
    // as the node's outflow (exported in the conservative water graph, or the
    // spill term of the mixing fallback), so booking it here counted the same
    // mass twice (-0.003 % on the recharging-node seam deck, = seep / inflow).
    const bool book_recharge = ctx.options.routing_model != RoutingModel::FV;
    if (book_recharge && np > 0 && gtr.n_pollut > 0) {
        for (std::size_t ni = 0; ni < nv.size() && ni < nn; ++ni) {
            if (nv[ni] >= 0.0)
                continue; // + is out of the aquifer
            const double v_1d = -nv[ni] * options_.flow_2d_to_1d;
            for (int sp = 0; sp < gtr.n_pollut; ++sp) {
                const auto k = ni * static_cast<std::size_t>(np) + static_cast<std::size_t>(sp);
                if (k >= ctx.nodes.conc.size())
                    continue;
                const double m = v_1d * ctx.nodes.conc[k];
                if (m != 0.0 &&
                    static_cast<std::size_t>(sp) < ctx.mass_balance.qual_routing_seep.size())
                    ctx.mass_balance.qual_routing_seep[static_cast<std::size_t>(sp)] += m;
            }
        }
    }
    // …and the reaction species the same recharge carried, on the species
    // routing ledger (review B14/F21).
    {
        auto& rx = ctx.reactions;
        auto& led = rx.msx_ledger;
        const auto ns = static_cast<std::size_t>(rx.n_species());
        if (book_recharge && led.armed && gtr.n_msx > 0 && led.seepage.size() == ns) {
            for (std::size_t ni = 0; ni < nv.size() && ni < nn; ++ni) {
                if (nv[ni] >= 0.0)
                    continue;
                const double v_1d = -nv[ni] * options_.flow_2d_to_1d;
                for (std::size_t m = 0; m < ns; ++m) {
                    if (gtr.rowIndex(rx.species_name[m]) < 0)
                        continue;
                    const std::size_t k = ni * ns + m;
                    if (k < rx.msx_node_conc.size())
                        led.seepage[m] += v_1d * rx.msx_node_conc[k];
                }
            }
        }
    }

    std::fill(gtr.node_out_mass.begin(), gtr.node_out_mass.end(), 0.0);
}

/**
 * @brief Freeze aquifer head, conductivity/path and finite gain budgets for the next conduit
 * solve.
 * @param[in,out] ctx Matching conduit subtype hydraulic coupling arrays, native node
 * inverts/offsets, seepage coefficients and routing-step configuration.
 * @note Inactive/no share/no coupling storage returns. Length-weights SI aquifer table head,
 * converts to native ft relative to conduit mid-invert, chooses authored/legacy conductivity and
 * path, and limits per-barrel native ft3/s gain by half-cell drainable water, pending
 * withdrawals, reservations, shared consumers and optional LID donor budgets. Does not itself
 * withdraw water/native mass or advance a clock. Throws on delegated budget refusal after
 * possible earlier conduit updates; requires prepared share indices/positive scales and
 * exclusive routing/GW model.
 */
void SurfaceRouter2D::publishLinkCoupling(SimulationContext& ctx) {
    if (aquifer_link_shares_.empty() || !subsurface_.active())
        return;
    auto& CD = ctx.link_subtypes.conduits;
    if (CD.gw_coupled.empty())
        return;
    const auto& gw = subsurface_.state();
    // [LOSSES] seepage is authored in in/hr (US) or mm/hr (SI) and carried
    // internally in ft/s — `internal = project / Ucf[RAINFALL]`
    // (UnitConversion.hpp); `[2D_AQUIFER_LINKS] KC` is authored in the same
    // column's units, so it takes the same factor. NOTE the whole 1D side is
    // internally US (ft, ft/s, ft³/s) whatever FLOW_UNITS says, which is why
    // `len_1d_to_2d` and `vol_1d_to_2d` appear on every quantity crossing
    // into the metric 2D module.
    const int usz = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double k_ucf = ucf::Ucf[ucf::RAINFALL][usz];
    const double l12 = options_.len_1d_to_2d; // project length → m
    if (!(l12 > 0.0))
        return;

    for (const int j : aquifer_link_ids_) {
        const auto uj = static_cast<std::size_t>(j);
        const int cr = ctx.link_subtypes.conduit_row(j);
        if (cr < 0)
            continue;
        const auto ucr = static_cast<std::size_t>(cr);

        // The conduit's mid invert, the datum the signed law measures from
        // (project length): the mean of its two offset ends, exactly the
        // elevation `h_link = z_inv + depth` is built on.
        const auto n1 = static_cast<std::size_t>(ctx.links.node1[uj]);
        const auto n2 = static_cast<std::size_t>(ctx.links.node2[uj]);
        if (n1 >= ctx.nodes.invert_elev.size() || n2 >= ctx.nodes.invert_elev.size())
            continue;
        const double z_inv = 0.5 * ((ctx.nodes.invert_elev[n1] + ctx.links.offset1[uj]) +
                                    (ctx.nodes.invert_elev[n2] + ctx.links.offset2[uj]));

        // Length-weighted table elevation over the cells it crosses, and the
        // gain budget: the share of each cell's drainable water this step
        // that the conduit may take, converted to the smallest whole-conduit
        // rate no cell can over-draw. `kLinkFaceShare` is the node
        // exchange's `kFaceShare` — half a cell's water in one step, the
        // same anti-oscillation rule (G-X1).
        double h_gw_m = 0.0, w_sum = 0.0, gain_max_2d = 1.0e30;
        for (const auto& sh : aquifer_link_shares_) {
            if (sh.link != j)
                continue;
            const auto c = static_cast<std::size_t>(sh.cell);
            h_gw_m += sh.weight * (gw.z_bed[c] + gw.hg[c]);
            w_sum += sh.weight;
            const double Sy = subsurface_.specificYieldOf(int(c));
            const double avail = gw.hg[c] * Sy * gw.area[c]; // m³
            // What is LEFT of this cell's share: `lacc` holds every volume
            // booked since its last firing (negative while the conduit
            // draws), and the cell may fire many routing steps from now.
            // Sizing each step against the frozen `hg` alone let a conduit
            // take half the cell EVERY step and drive it past empty (the
            // aquifer then had no channel to refund through, and created
            // the water instead) — the node exchange's per-batch budget,
            // here expressed with the accumulator itself (G-X1 rule 2).
            int consumers = 0;
            for (const auto& share : aquifer_link_shares_)
                if (share.cell == int(c))
                    ++consumers;
            double left = std::min(kLinkFaceShare * avail + std::min(0., gw.lacc[c]),
                                   subsurface_.unreservedDrainableWater(int(c))) /
                          std::max(1, consumers);
            if (subsurface_.lidReceiptsEnabled()) {
                SubsurfaceSolver::NodeWaterBudget budget;
                if (auto e = subsurface_.nodeWaterBudget(
                        int(c), std::max(ctx.options.routing_step, 1.e-6), budget);
                    !e.empty())
                    throw std::runtime_error(e);
                left = std::min(left, budget.donor / std::max(1, consumers));
            }
            if (sh.weight > 0.0)
                gain_max_2d = std::min(gain_max_2d, std::max(left, 0.0) / sh.weight);
        }
        if (w_sum <= 0.0)
            continue;
        h_gw_m /= w_sum; // the covered length's mean

        const double dt_step = std::max(ctx.options.routing_step, 1.0e-6);
        const auto* row = [&]() -> const GwLinkRow* {
            for (const auto& r : aquifer_cfg_.link_rows)
                if (r.link == j)
                    return &r;
            return nullptr;
        }();

        CD.gw_coupled[ucr] = 1;
        CD.gw_head_rel[ucr] = h_gw_m / l12 - z_inv;
        CD.gw_kc[ucr] = (row != nullptr && row->Kc > 0.0) ? row->Kc / k_ucf : CD.seep_rate[ucr];
        // The characteristic path: the authored bed thickness, or the
        // conduit's own full depth — which is what makes a FULL pipe over a
        // table at its invert seep exactly the legacy rate.
        double d_c = (row != nullptr && row->dC > 0.0) ? row->dC : ctx.links.xsect_y_full[uj];
        if (!(d_c > 0.0))
            d_c = 1.0;
        CD.gw_dc[ucr] = d_c;
        // …per barrel, in the 1D's own volume units.
        const int barrels = std::max(CD.barrels[ucr], 1);
        CD.gw_gain_max[ucr] = gain_max_2d / (dt_step * options_.vol_1d_to_2d * barrels);
    }
}


#ifdef OPENSWMM_HAS_2D
// ============================================================================
// Surface uncertainty ROM
// ============================================================================
//
// Read-only observer. Everything below reads mesh_ and state_ and writes only
// ROM-owned buffers; with enable_rom off nothing is allocated and none of it
// runs. That is the invariant the ROM-on-vs-off bit-identity test guards, and
// it is what lets the ROM ride along without perturbing the float32 parity
// ladder the deterministic engine is held to.

const CouplingUncertaintyOutput& SurfaceRouter2D::couplingUncertainty() const noexcept {
    static const CouplingUncertaintyOutput kEmpty;
    return rom_ ? rom_->coupling_unc_output : kEmpty;
}


double SurfaceRouter2D::computeKEff() const {
    // Explicit override wins: the tests and the MC-calibration harness pin
    // K_eff so the deviation operator is held fixed across runs.
    if (options_.rom_k_eff > 0.0) return options_.rom_k_eff;

    // Mean wet depth. All-dry ⇒ 0, which leaves the ensemble on forcing alone.
    double h_sum = 0.0;
    int    n_wet = 0;
    for (const double h : state_.depth)
        if (h > options_.dry_depth) { h_sum += h; ++n_wet; }
    if (n_wet == 0) return 0.0;
    const double h_mean = h_sum / static_cast<double>(n_wet);
    if (h_mean < 1.0e-9) return 0.0;

    // Mean Manning's n over the mesh.
    double n_mean = 0.035;
    if (!mesh_.mannings_n.empty()) {
        double n_sum = 0.0;
        for (const double n : mesh_.mannings_n) n_sum += n;
        n_mean = n_sum / static_cast<double>(mesh_.mannings_n.size());
    }
    n_mean = std::max(n_mean, 1.0e-4);

    // Mean bed slope over interior faces (|Δz| / centroid distance).
    const int nt = mesh_.n_triangles();
    double s_sum = 0.0;
    int    n_faces = 0;
    for (int i = 0; i < nt; ++i) {
        for (int e = 0; e < mesh_.cell_vertex_count(static_cast<int>(i)); ++e) {
            const int j = mesh_.cell_neighbour(static_cast<int>(i), e);
            if (j <= i) continue;   // boundary, or this face already counted
            const double dx = mesh_.tri_cx[static_cast<std::size_t>(j)]
                            - mesh_.tri_cx[static_cast<std::size_t>(i)];
            const double dy = mesh_.tri_cy[static_cast<std::size_t>(j)]
                            - mesh_.tri_cy[static_cast<std::size_t>(i)];
            const double dz = mesh_.tri_cz[static_cast<std::size_t>(j)]
                            - mesh_.tri_cz[static_cast<std::size_t>(i)];
            const double d  = std::sqrt(dx * dx + dy * dy);
            if (d < 1.0e-14) continue;
            s_sum += std::abs(dz) / d;
            ++n_faces;
        }
    }
    // Floor keeps a perfectly flat domain out of the 1/sqrt(0) singularity.
    constexpr double kSlopeFloor = 1.0e-6;
    const double s_mean = n_faces > 0
        ? std::max(s_sum / static_cast<double>(n_faces), kSlopeFloor)
        : kSlopeFloor;

    return std::pow(h_mean, 5.0 / 3.0) / (2.0 * n_mean * std::sqrt(s_mean));
}


void SurfaceRouter2D::computeGroundWeights() {
    const auto nt = static_cast<std::size_t>(mesh_.n_triangles());
    rom_ground_w_.assign(nt, 0.0);
    if (options_.rom_ground_scale <= 0.0) return;

    // boundary_ is sized and drained (drainPendingRows) before initROM runs.
    if (boundary_.edge_bc_type.size() < static_cast<std::size_t>(mesh_.n_edge_slots())) return;

    for (std::size_t i = 0; i < nt; ++i) {
        for (int e = 0; e < mesh_.cell_vertex_count(static_cast<int>(i)); ++e) {
            if (mesh_.cell_neighbour(static_cast<int>(i), e) >= 0) continue;  // interior face
            const auto idx = static_cast<std::size_t>(openswmm::twoD::MeshData::slot(static_cast<int>(i), e));
            // WALL faces are zero-flux: deviations don't flush there, so they
            // are not grounded. Everything else (NORMAL_FLOW, SPECIFIED_*,
            // RATING_CURVE) is an open face water can actually leave through.
            if (static_cast<BoundaryType>(boundary_.edge_bc_type[idx]) ==
                BoundaryType::WALL)
                continue;
            const double dx = mesh_.edge_mx(idx) - mesh_.tri_cx[i];
            const double dy = mesh_.edge_my(idx) - mesh_.tri_cy[i];
            const double d  = 2.0 * std::sqrt(dx * dx + dy * dy);
            if (d < 1.0e-12) continue;
            rom_ground_w_[i] +=
                options_.rom_ground_scale * mesh_.edge_length[idx] / d;
        }
    }
}


void SurfaceRouter2D::initROM(SimulationContext& ctx) {
    rom_.reset();
    rom_basis_.reset();
    rom_seeded_ = false;
    rom_ground_w_.clear();
    if (!options_.enable_rom) return;
    if (options_.momentum != Momentum2D::LOCAL_INERTIAL)
        ctx.warnings.push_back(
            "WARNING: the 2D uncertainty bands are validated for MOMENTUM_EQUATION "
            "LOCAL_INERTIAL only; under other momentum closures (upstream's default is "
            "FULL_SWE) they are a ranking, not calibrated intervals "
            "(docs/uncertainty/LOCAL_INERTIAL_DEVIATION_OPERATOR.md).");

    // The eigenbasis comes from mesh geometry alone, so it is built once here
    // and never re-solved — only its depth weighting is refitted at seed time
    // (legacy path) or the separate reduced operator is reassembled (default
    // path; the basis itself still never changes).
    const bool use_reduced = !options_.rom_legacy_operator;
    if (use_reduced) computeGroundWeights();
    const double* ground_w_ptr = use_reduced ? rom_ground_w_.data() : nullptr;

    // H16 relative form needs the constant mode, which only a GROUNDED basis
    // carries (see below); the A-orthonormal basis (PORT_HAMILTONIAN.md S-2)
    // is the unconditional path (phase-2 cleanup: H-4).
    bool grounded = false;
    for (const double w : rom_ground_w_) if (w > 0.0) { grounded = true; break; }
    const bool relative_form = options_.rom_relative_deviation && use_reduced && grounded;

    auto basis = std::make_unique<MeshEigenBasis>();
    const int k_req = std::max(1, options_.rom_modes);
    if (!basis->build(mesh_, k_req, ground_w_ptr,
                      relative_form ? mesh_.tri_area.data() : nullptr)) {
        // Too few cells for an eigenbasis (< 4 triangles) or a failed solve.
        // The ROM simply stays off; the deterministic run is unaffected.
        return;
    }

    auto rom = std::make_unique<SpectralROM>();
    rom->basis               = basis.get();
    rom->n_ensemble          = std::max(1, options_.rom_members);
    rom->manning_elasticity  = options_.rom_manning_elasticity;   // H13 (2D)
    // H16, default since 2026-10-11: relative reconstruction needs the
    // constant mode, which only a GROUNDED basis carries. A closed domain
    // (all WALL) or the legacy operator has no grounding: there the
    // relative source would project to ~0 and silently show no Manning
    // spread, so the absolute form is used instead.
    rom->relative_deviation  = relative_form;
    rom->relative_depth_floor = options_.dry_depth > 0.0 ? options_.dry_depth : 1.0e-3;
    rom->mannings_pert       = options_.rom_mannings_pert;
    rom->rainfall_pert       = options_.rom_rainfall_pert;
    rom->cd_pert             = options_.rom_cd_pert;
    rom->exceed_depth        = options_.rom_exceed_depth;
    rom->mode_drop_threshold = options_.rom_mode_drop_threshold;
    rom->initialize();
    if (!rom->is_ready()) return;

    rom_basis_ = std::move(basis);
    rom_       = std::move(rom);
}


void SurfaceRouter2D::seedROM() {
    if (!rom_ || !rom_basis_) return;

    const int nt = mesh_.n_triangles();

    if (options_.rom_legacy_operator) {
        // Refit the eigenmodes to the current depth distribution: edge
        // conductances D_t = (h_t / h̄)^(5/3), normalised by the mean so a
        // uniform depth field reproduces the geometric basis exactly and the
        // global K_eff keeps multiplying the eigenvalues on the same scale.
        // buildDepthWeighted rolls back to the existing basis if the solve
        // fails, so this cannot degrade it.
        //
        // Only on the legacy path: the reduced operator applies its own depth
        // weighting at assembly time (DeviationOperator2D's h_cell), and the
        // W3 calibration was measured against the plain grounded geometric
        // basis — rebuilding it here would silently leave the calibrated
        // configuration.
        double h_sum = 0.0;
        for (int t = 0; t < nt; ++t)
            h_sum += std::max(state_.depth[static_cast<std::size_t>(t)], 0.0);
        const double h_mean = h_sum / static_cast<double>(nt);

        if (h_mean > 1.0e-9) {
            std::vector<double> d_cell(static_cast<std::size_t>(nt), 1.0);
            const double inv_h53 = 1.0 / std::pow(h_mean, 5.0 / 3.0);
            for (int t = 0; t < nt; ++t) {
                const double h_t =
                    std::max(state_.depth[static_cast<std::size_t>(t)], 0.0);
                d_cell[static_cast<std::size_t>(t)] =
                    std::pow(h_t, 5.0 / 3.0) * inv_h53;
            }
            rom_basis_->buildDepthWeighted(mesh_, rom_basis_->num_modes,
                                           d_cell.data());
        }
    }

    rom_->seed(state_.depth.data());
    rom_seeded_ = true;

    // Spatially-correlated parameter fields. corr_len == 0 clears them, which
    // selects the cheaper scalar path (one multiplier per member) in advance()
    // and applyCouplingFlux().
    if (options_.rom_mannings_corr_len > 0.0) {
        CorrelatedFieldGenerator::generate(
            mesh_.tri_cx.data(), mesh_.tri_cy.data(), nt,
            rom_->mannings_mult, options_.rom_mannings_pert,
            options_.rom_mannings_corr_len,
            /*seed=*/UINT64_C(0xdeadbeef01), rom_->spatial_mannings);
    } else {
        rom_->spatial_mannings.clear();
    }

    if (options_.rom_rainfall_corr_len > 0.0) {
        CorrelatedFieldGenerator::generate(
            mesh_.tri_cx.data(), mesh_.tri_cy.data(), nt,
            rom_->rainfall_mult, options_.rom_rainfall_pert,
            options_.rom_rainfall_corr_len,
            /*seed=*/UINT64_C(0xcafebabe02), rom_->spatial_rainfall);
    } else {
        rom_->spatial_rainfall.clear();
    }

    constexpr double kWetThreshold = 1.0e-4;
    rom_wet_count_at_seed_ = 0;
    for (const double h : state_.depth)
        if (h > kWetThreshold) ++rom_wet_count_at_seed_;

    // Assemble immediately rather than waiting for the next output-refresh
    // cadence: the very first advance should already integrate the real
    // operator, not one report interval of the diagonal fallback. Face
    // velocity has typically not been computed yet at this point (it is only
    // refreshed on the report cadence) — DeviationOperator2D::assemble
    // degrades gracefully to the isotropic mean conductance when the supplied
    // velocity is all zero, so this is a safe, self-correcting default.
    if (!options_.rom_legacy_operator) refreshROMOperator();
}


void SurfaceRouter2D::maybeReseedROM(double t) {
    if (!rom_ || !rom_seeded_) return;
    // Settings audit (2026-10-12): only the legacy depth-weighted path
    // rebuilds its basis on reseed. On the shipped path the basis is fixed
    // geometry, so a reseed would only zero every member's deviation and
    // erase the band when the wetted area grows.
    if (!options_.rom_legacy_operator) return;
    if (options_.rom_wet_reseed_fraction <= 0.0) return;
    if (t - rom_last_seed_t_ < options_.rom_wet_reseed_min_interval) return;

    constexpr double kWetThreshold = 1.0e-4;
    int wet_now = 0;
    for (const double h : state_.depth)
        if (h > kWetThreshold) ++wet_now;

    const int threshold = static_cast<int>(
        options_.rom_wet_reseed_fraction *
        static_cast<double>(mesh_.n_triangles()));
    if (std::abs(wet_now - rom_wet_count_at_seed_) > threshold) {
        seedROM();
        rom_last_seed_t_ = t;
    }
}


void SurfaceRouter2D::applyROMCoupling(SimulationContext& ctx, double dt) {
    if (!rom_ || !rom_seeded_ || dt <= 0.0) return;
    if (node_coupling_points_.empty()) return;

    // The live point list: the ROM skips outfalls anyway.
    // 1D node heads in the 2D metre frame. Used as the shared 1D head wherever
    // the 1D ROM has no per-member reconstruction for the node.
    const auto nn = static_cast<std::size_t>(ctx.nodes.count());
    rom_node_head_buf_.assign(nn, 0.0);
    for (std::size_t i = 0; i < nn; ++i)
        rom_node_head_buf_[i] = ctx.nodes.head[i] * options_.len_1d_to_2d;

    rom_->applyCouplingFlux(node_coupling_points_, rom_node_head_buf_.data(),
                            mesh_, dt, rom1d_, options_.len_1d_to_2d);
}


void SurfaceRouter2D::refreshROMOperator() {
    if (!rom_ || !rom_basis_ || options_.rom_legacy_operator) return;

    rom_operator_.alpha_par  = options_.rom_alpha_par;
    rom_operator_.alpha_perp = options_.rom_alpha_perp;
    rom_operator_.c_factor   = options_.rom_c_factor;

    // D_scale: the same Manning diffusion-wave value computeKEff() already
    // derives for the legacy path (h̄^{5/3}/(2n̄√S), or the pinned
    // options_.rom_k_eff override) — a physical diffusivity, meaningful
    // regardless of which operator consumes it.
    const double D_scale = computeKEff() * options_.rom_diffusivity_scale;   // H13 (2D)

    // state_.face_vx/vy are refreshed on the output-refresh cadence
    // (report-scale), not per step — so the flow direction used here is at
    // most one refresh interval stale. That is the point: the operator is
    // reassembled "when the flow field has moved materially," not per step,
    // and this reuses the router's own existing refresh cadence instead of
    // running a second gradient estimator.
    // Two-channel relative mode (see SpectralROM::relative_deviation): the
    // additive channel (rain, soft rain, coupling) propagates with the PLAIN
    // operator; the Manning channel with the depth-weighted Galerkin one.
    rom_operator_.similarity_floor = rom_->relative_depth_floor;
    if (rom_->relative_deviation) {
        // Energy-stable form for the additive channel: skew-form advection is
        // now unconditional, applied whenever c_factor != 0 and flow is present.
        rom_operator_.similarity_h = nullptr;
        const bool ok_add = rom_operator_.assemble(mesh_, *rom_basis_, D_scale, state_.depth.data(),
                                                   state_.face_vx.data(), state_.face_vy.data(),
                                                   rom_ground_w_.data());
        if (!ok_add) return;
        rom_->setAdditiveOperator(rom_operator_.M);
    } else {
        rom_->setAdditiveOperator({});
    }
    rom_operator_.similarity_h = rom_->relative_deviation ? state_.depth.data() : nullptr;
    const bool ok = rom_operator_.assemble(
        mesh_, *rom_basis_, D_scale, state_.depth.data(),
        state_.face_vx.data(), state_.face_vy.data(), rom_ground_w_.data());
    if (!ok) return;  // leave whatever operator was previously installed

    rom_->setReducedOperator(rom_operator_.M);
    // Relative mode's forcing projections need the same Gram matrix.
    rom_->setRelativeGram(rom_operator_.similarity_h ? rom_operator_.Ginv : std::vector<double>{},
                          rom_operator_.similarity_h ? rom_operator_.GramWeight : std::vector<double>{});

    // PR H15: with a spatially correlated Manning field (MANNINGS_CORR_LEN),
    // one shared operator cannot carry the per-member roughness. Assemble one
    // operator per member with the cell-wise 1/W_n factor so the field rides
    // the same reduced path as everything else (previously it silently fell
    // back to the diagonal λ·K_eff path -- W4 measured that at 0.649 member
    // coverage for a 20 m correlation length).
    const auto& W = rom_->spatial_mannings;
    if (!W.is_spatial()) {
        rom_operator_members_.clear();
        return;
    }
    const int M  = rom_->n_ensemble;
    const int nt = mesh_.n_triangles();
    const auto kk = static_cast<std::size_t>(rom_operator_.k) *
                    static_cast<std::size_t>(rom_operator_.k);
    rom_operator_members_.assign(static_cast<std::size_t>(M) * kk, 0.0);
    rom_cond_mult_.assign(static_cast<std::size_t>(nt), 1.0);
    for (int i = 0; i < M; ++i) {
        for (int t = 0; t < nt; ++t) {
            const double w = W.at(i, t);
            rom_cond_mult_[static_cast<std::size_t>(t)] = (w > 1.0e-12) ? 1.0 / w : 1.0;
        }
        const bool ok_i = rom_operator_.assemble(
            mesh_, *rom_basis_, D_scale, state_.depth.data(),
            state_.face_vx.data(), state_.face_vy.data(), rom_ground_w_.data(),
            rom_cond_mult_.data());
        if (!ok_i) { rom_operator_members_.clear(); return; }
        std::copy(rom_operator_.M.begin(), rom_operator_.M.end(),
                  rom_operator_members_.begin() + static_cast<std::ptrdiff_t>(i) *
                      static_cast<std::ptrdiff_t>(kk));
    }
    // Restore the nominal operator in rom_operator_.M (the last assembly was
    // member M-1's) and install the per-member set.
    (void)rom_operator_.assemble(
        mesh_, *rom_basis_, D_scale, state_.depth.data(),
        state_.face_vx.data(), state_.face_vy.data(), rom_ground_w_.data());
    rom_->setReducedOperatorPerMember(rom_operator_members_);
}


void SurfaceRouter2D::advanceROM(SimulationContext& ctx, double dt) {
    if (!rom_ || dt <= 0.0) return;

    // Seed on the first advance rather than at initialize(): the ensemble
    // anchors on h_det, and h_det is by definition post-step state.
    if (!rom_seeded_) {
        seedROM();
        rom_last_seed_t_ = sim_time_;
    }

    const double k_eff = computeKEff();

    // A depth-weighted basis already carries the depth dependence in its mode
    // shapes, so the per-cell Rayleigh weighting would double-count it.
    const double* h_cell = rom_basis_->depth_weighted
                               ? nullptr
                               : state_.depth.data();

    rom_->advance(dt, k_eff, state_.rainfall.data(), h_cell,
                  state_.depth.data());

    applyROMCoupling(ctx, dt);
    maybeReseedROM(sim_time_);
}

void SurfaceRouter2D::refreshROMQuantiles() {
    // Called by the engine at each report boundary, against the depth the
    // report writes. An own elapsed-time cadence drifted off the report frames
    // (up to a full report step stale; on Bellinge's rising limb the median
    // then lagged the written depth by ~2 m).
    if (!rom_ || !rom_seeded_) return;
    rom_->computeQuantiles(state_.depth.data(), options_.rom_parametric_tails);
}
#endif // OPENSWMM_HAS_2D


/**
 * @brief Resolve the surface batch duration from process override or coupling policy.
 * @param[in] ctx Matching routing_step s; caller supplies a valid positive routing interval.
 * @param[in] options Prepared coupling_sync s; positive values opt into batching.
 * @return Positive process-cached OPENSWMM_2D_SYNC_SPAN floored at routing step when set,
 * otherwise positive configured span clamped to [routing_step,60 s], or the routing step by
 * default.
 * @note Environment is sampled once per process/function initialization, not per router. Caller
 * must supply routing_step<=60 s for the std::clamp bounds when configured batching is used.
 * Read-only; no finite-value validation, physics or clock update.
 */
double SurfaceRouter2D::couplingSyncSpan(const SimulationContext& ctx,
                                         const SolverOptions2D& options) {
    // OPENSWMM_2D_SYNC_SPAN (seconds): experimental override of the sync-batch
    // span for the decoupling-viability study — bypasses the [2D_OPTIONS]
    // COUPLING_SYNC policy and the 60 s ceiling. Unset/0 = normal policy.
    static const double env_span = [] {
        const char* e = std::getenv("OPENSWMM_2D_SYNC_SPAN");
        return e ? std::atof(e) : 0.0;
    }();
    // Default: couple every routing step. Exchange volumes booked in a batch
    // reach the 1D spread over the FOLLOWING span, so the exchange feedback
    // is delayed by one batch — on fill-and-spill coupling (weir/culvert
    // ponds) any multi-step span turns that delay into a standing overshoot-
    // and-correct oscillation (sawtooth pond depths, incoherent velocities;
    // road_culvert rang at TV/range ≈ 11 with the previous
    // MAX_TIMESTEP-derived 10 s span, ≈ 3 when coupled per routing step).
    // COUPLING_SYNC > 0 opts back into batching for large meshes where the
    // per-step advance overhead dominates.
    return env_span > 0.0 ? std::max(env_span, ctx.options.routing_step)
                          : (options.coupling_sync > 0.0
                                 ? std::clamp(options.coupling_sync, ctx.options.routing_step, 60.0)
                                 : ctx.options.routing_step);
}

/**
 * @brief Prepare finite Richards LID/mesh acceptance for the next hydraulic interval.
 * @param[in,out] ctx Matching prepared native LID/hydraulic context, borrowed for the operation.
 * @param[in] dt Positive finite interval duration s required by the admission owner.
 * @param[in] evaporation Held native evaporation input passed to prepareMeshRichardsStep.
 * @note Delegates admission/reservation work against subsurface and surface owners, then
 * republishes conduit gain budgets when LID receipts and link shares exist. Can throw after
 * partial delegated preparation; no independent rollback. Requires exclusive matching lifecycle
 * and one interval owner.
 */
void SurfaceRouter2D::prepareLidStep(SimulationContext& ctx, double dt, double evaporation) {
    lidnode::prepareMeshRichardsStep(ctx, subsurface_, state_, dt, evaporation);
    if (subsurface_.lidReceiptsEnabled() && !aquifer_link_shares_.empty())
        publishLinkCoupling(ctx);
}

/**
 * @brief Consume accepted hydraulic exchange and schedule or execute the pending 2D batch.
 * @param[in,out] ctx Matching accepted native hydraulic/quality state after its routing solve.
 * @param[in] routing_dt Positive finite accepted routing duration s, called dt in the
 * declaration.
 * @param[in] t Elapsed accepted interval start s, matching sim_time_+pending_dt_ for common
 * sources.
 * @note Inactive router returns. Common/joint profiles require ready boundary/context/clock and
 * matching pre-routing outfall reservation. Completes LID thermal interval, updates bed
 * clogging, publishes node native values and applies only accepted reserved outfall transfers.
 * Books conduit seepage/native mass into aquifer or gained quality into native end-node
 * receivers, then freezes next two-way budgets. Accumulates pending time and co-advances when
 * sync threshold (or LID heat) requires; source boundary becomes ready after completion. No 1D
 * solve/engine clock increment. Invalid chronology throws std::invalid_argument;
 * physics/owner/allocation can throw after partial receipts, queues and pending-time changes. Do
 * not retry as an idempotent operation; serialize owners.
 */
void SurfaceRouter2D::advancePostRouting(SimulationContext& ctx, double routing_dt, double t,
                                         bool quality_follows) {
    if (!active_)
        return;
    if (common_stage_) {
        const double start = sim_time_ + pending_dt_;
        if (!source_boundary_ready_ || &ctx != source_context_ || !std::isfinite(t) ||
            !std::isfinite(routing_dt) || routing_dt <= 0 || !std::isfinite(start + routing_dt) ||
            start + routing_dt <= start || std::abs(t - start) > 1e-12 * std::max(1.0, start))
            throw std::invalid_argument(
                "Common-source router requires the next accepted routing interval.");
        checkJointRoutingStep(ctx, routing_dt, t);
        if (joint_hydraulic_ && !outfall_exchange_.points_.empty() &&
            (!outfall_exchange_.prepared_ || outfall_exchange_.prepared_dt_ != routing_dt))
            throw std::invalid_argument(
                "Joint outfall advance requires its matching pre-routing reservation.");
        source_boundary_ready_ = false;
    }
    if (ctx.options.heat_transport && subsurface_.lidReceiptsEnabled())
        if (auto error = subsurface_.completeLidThermalInterval(ctx); !error.empty())
            throw std::runtime_error("[2D LID heat] " + error);
    for (std::size_t b = 0; b < subsurface_.nodeBeds().size(); ++b) {
        const int n = subsurface_.nodeBeds()[b].node;
        if (lidnode::bottomMode(ctx, n) == LidNodeBottom::MeshAquifer &&
            !lidnode::richardsMode(ctx, n))
            subsurface_.setLidBedClogging(
                int(b), lidnode::bottomCloggingFactor(ctx, ctx.node_subtypes.storage_row(n)));
    }
    // Under the gross spill queue the 1D removes each spill later and books it at the node's
    // mixed concentration; when its quality step follows, applySpillQuality brings the spills'
    // species to that.
    spill_correction_ = quality_follows && ctx.nodes.coupling_gross;
    // Under FV routing the FV transport removes the node's net coupling outflow at the node's
    // mixed concentration; when its quality step follows, applyFvOutflowQuality brings the
    // receivers' species to that.
    fv_outflow_correction_ = quality_follows && ctx.options.routing_model == RoutingModel::FV &&
                             state_.transport.n_species > 0 && !live_passive_exchange_ &&
                             !peer_passive_exchange_;
    fv_in_step_ = fv_outflow_correction_;
    // Consume only the accepted hydraulic exchange, against reservations
    // made before the 1D solve. This also preserves every sample in a batch.
    publishNodeRows(ctx);
    // Plan R1.1: the exchange also edits the species masses and the runoff volume of the pinned
    // cells; they come down with the water and go up in the same pinned pack.
    ensureHostCells(ISurfaceSolver::kHostVolume | ISurfaceSolver::kHostHead |
                    ISurfaceSolver::kHostDepth | ISurfaceSolver::kHostTransport);
    outfall_state_changed_ =
        outfall_exchange_.apply(mesh_, state_, options_, ctx, routing_dt, window_outfall_accum_,
                                node_row_conc_.empty() ? nullptr : &node_row_conc_,
                                common_stage_ ? &coupling_cum_applied_ : nullptr,
                                quality_follows) ||
        outfall_state_changed_;
    outfall_state_changed_ = applyLidReleases(ctx) || outfall_state_changed_;
    // Roof subcatchments mapped to cells: this routing step's runoff, held until the batch.
    if (subcatch_cells_.active())
        subcatch_cells_.accumulate(ctx, routing_dt, options_.vol_1d_to_2d, options_.num_threads);
    // Plan S4: the device takes the outfall edits now, not at the next window's start. Between the
    // edit and its upload the host arrays are the truth at the pinned cells, and a whole-array pull
    // in that gap (the report snapshot, the 30 s refresh) would write the device's pre-edit values
    // over them, so the upload would then carry the old volumes and lose the transfer. The flag
    // itself stays until the window start: the checkpoint reads it against the accumulators.
    if (outfall_state_changed_) {
        perf::ProcessTimer t_sync(perf::ProcessPhase::surface_pinned_sync);
        solver_->syncPinnedVolumes(sim_time_);
        pinned_edits_uploaded_ = true;
    }

    // Windowless co-advance: live in-marcher exchange, no CFL clamp on the
    // 1D, no failure/carry machinery (the marcher's CFL step is known a
    // priori — it always reaches its target). The 2D advances in SYNC BATCHES
    // of several routing steps: a ~1 s routing step is smaller than an LTS
    // macro cycle, so per-step advances would degenerate every call to the
    // global-dt tail plus an O(nt) settle — measured as the dominant cost.
    // Exchange volumes booked per batch are delivered to the 1D through the
    // queue spread (uniform rate over the batch span).
    pending_dt_ += routing_dt;
    subsurface_.setProducerEnd(sim_time_ + pending_dt_);
    last_t_ = t;
    // G-X3 (2026-09-19): this routing step's conduit seepage, exactly as
    // updateRoutingMassBalance books it into `routing_seep_loss` (the same
    // rate × barrels × dt, read after the same DW step), delivered to the
    // aquifer cells the conduit crosses by its length shares. One-way: the
    // 1D keeps booking the loss; the aquifer's `led_link` is where it lands.
    if (!aquifer_link_shares_.empty() && subsurface_.active()) {
        const auto& CD = ctx.link_subtypes.conduits;
        // G-X4: TWO_WAY makes the rate SIGNED, so a gaining reach books a
        // withdrawal (a negative volume) into the same accumulator. The
        // aquifer can afford it: `gw_gain_max`, frozen before the step, is
        // what the 1D was allowed to ask for.
        const bool two_way = subsurface_.options().link_seepage == GwLinkMode::TWO_WAY;
        // Under FV routing the quality step books a leaking conduit's seepage at the conduit's
        // mixed concentration, so the species wait for it (applyLinkSeepageQuality).
        const bool defer_species = quality_follows &&
                                   ctx.options.routing_model == RoutingModel::FV &&
                                   subsurface_.transport().active();
        for (const auto& sh : aquifer_link_shares_) {
            const int cr = ctx.link_subtypes.conduit_row(sh.link);
            if (cr < 0)
                continue;
            const auto ucr = static_cast<std::size_t>(cr);
            const double rate = CD.seep_loss_rate[ucr];
            if (rate == 0.0 || (!two_way && rate < 0.0))
                continue;
            const int barrels = std::max(CD.barrels[ucr], 1);
            const double vol_2d = rate * barrels * routing_dt * options_.vol_1d_to_2d * sh.weight;
            const bool layered_contact = rate > 0 && subsurface_.transport().n_layers > 0;
            const bool deferred = rate > 0.0 && defer_species;
            if (deferred) {
                const auto& gtr = subsurface_.transport();
                seepage_deferred_.push_back(
                    {static_cast<std::size_t>(&sh - aquifer_link_shares_.data()), vol_2d});
                for (int sp = 0; sp < gtr.n_species; ++sp)
                    seepage_conc_.push_back(linkRowConc(ctx, sh.link, sp, gtr));
            }
            if (layered_contact) {
                // A layered contact books its water and species together, so both wait.
                if (!deferred) {
                    const auto& gtr = subsurface_.transport();
                    std::vector<double> concentration(gtr.n_species);
                    for (int sp = 0; sp < gtr.n_species; ++sp)
                        concentration[sp] = linkRowConc(ctx, sh.link, sp, gtr);
                    for (const auto& contact : sh.contacts)
                        subsurface_.bookLinkContact(sh.cell, vol_2d * contact.weight / sh.weight,
                                                    concentration, contact.begin, contact.end);
                }
            } else
                subsurface_.bookLinkSeepage(sh.cell, vol_2d);
            // T7.4: …and its quality, for a LEAKING conduit. The 1D
            // quality solver already debits this mass as the conduit's
            // exfiltration loss (`qual_routing_seep`), so handing it over
            // here completes a transfer that was previously a
            // disappearance. A GAINING conduit is the other direction,
            // handled below.
            //     Review F22 (2026-10-15): in the aquifer's conc·m³, i.e.
            //     on `vol_2d`. Booking `rate·barrels·dt·weight` (ft³) made a
            //     leaking pipe deliver 35.31× its own concentration.
            if (rate > 0.0 && !layered_contact && !deferred && subsurface_.transport().active()) {
                const auto& gtr = subsurface_.transport();
                for (int sp = 0; sp < gtr.n_species; ++sp) {
                    const double c = linkRowConc(ctx, sh.link, sp, gtr);
                    if (c != 0.0)
                        subsurface_.bookLinkSeepageMass(sh.cell, sp, vol_2d * c);
                }
            }
            // Review (2026-10-15): a GAINING conduit's water now arrives with
            // the aquifer's quality. Dynamic wave hands the gained water to
            // the end nodes' inflow (halved unless one end is an outfall,
            // none to an outfall end); the same split carries the volume and
            // the cell's dissolved saturated mass into those nodes' next
            // quality step. The cell debits exactly what was delivered.
            if (rate < 0.0 && subsurface_.transport().active()) {
                const auto& gtr = subsurface_.transport();
                const auto ul = static_cast<std::size_t>(sh.link);
                const int n1 = ctx.links.node1[ul], n2 = ctx.links.node2[ul];
                const bool o1 = ctx.nodes.type[static_cast<std::size_t>(n1)] == NodeType::OUTFALL;
                const bool o2 = ctx.nodes.type[static_cast<std::size_t>(n2)] == NodeType::OUTFALL;
                const double f1 = o1 ? 0.0 : (o2 ? 1.0 : 0.5);
                const double f2 = o2 ? 0.0 : (o1 ? 1.0 : 0.5);
                const int np_1d = ctx.n_pollutants(), ns_1d = ctx.reactions.n_species();
                auto& q1d = ctx.link_gain_quality;
                q1d.ensure(ctx.n_nodes(), np_1d, ns_1d);
                q1d.any = true;
                const double vol_1d = -vol_2d * options_.flow_2d_to_1d;
                const int ends[2] = {n1, n2};
                const double fr[2] = {f1, f2};
                for (int e = 0; e < 2; ++e)
                    if (fr[e] > 0.0)
                        q1d.vol[static_cast<std::size_t>(ends[e])] += fr[e] * vol_1d;
                for (int sp = 0; sp < gtr.n_species; ++sp) {
                    const double m2d = subsurface_.bookLinkGain(sh.cell, sp, -vol_2d);
                    if (m2d == 0.0)
                        continue;
                    const double m1 = m2d * options_.flow_2d_to_1d;
                    for (int e = 0; e < 2; ++e) {
                        if (!(fr[e] > 0.0))
                            continue;
                        const auto un = static_cast<std::size_t>(ends[e]);
                        const double me = fr[e] * m1;
                        if (sp < gtr.n_pollut && sp < np_1d)
                            q1d.mass[un * static_cast<std::size_t>(np_1d) +
                                     static_cast<std::size_t>(sp)] += me;
                        else if (sp >= gtr.n_pollut && sp < gtr.n_pollut + gtr.n_msx &&
                                 ctx.reactions.find_species(gtr.row_names[sp]) < ns_1d)
                            q1d.msx[un * static_cast<std::size_t>(ns_1d) +
                                    static_cast<std::size_t>(
                                        ctx.reactions.find_species(gtr.row_names[sp]))] += me;
                        else if (sp == gtr.age_row)
                            q1d.age_vol[un] += me;
                        else if (sp == gtr.temp_row)
                            q1d.temp_vol[un] += me;
                    }
                }
            }
        }
        // …and freeze the aquifer's side for the NEXT routing step, now that
        // this step's exchange has been handed over.
        if (two_way)
            publishLinkCoupling(ctx);
    }
    const double sync = couplingSyncSpan(ctx, options_);
    const bool lid_heat_sync = ctx.options.heat_transport && subsurface_.lidReceiptsEnabled();
    // A prescription written through the forcing API during this routing
    // step ends the batch here, so it applies over exactly this step (the
    // per-step semantics the API documents) rather than from the next
    // batch, which can begin one or more routing steps later when the
    // variable routing step runs shorter than the sync span.
    if (lid_heat_sync || state_.forcing_step_sync || pending_dt_ + 0.5 * routing_dt >= sync) {
        const double span = pending_dt_;
        pending_dt_ = 0.0;
        coAdvanceStep(ctx, span, t);
    }
    if (common_stage_)
        source_boundary_ready_ = true;
}

/**
 * @param[in,out] ctx Matching live context; common-source mode requires the exact attached
 * identity and a completed ready source boundary.
 * @note Throws std::invalid_argument on common-source readiness mismatch. Inactive/no pending
 * batch returns. Clears pending duration before coAdvanceStep; delegated failure can leave
 * partial state and is not automatically replayable. Exclusive router/context access required.
 */
void SurfaceRouter2D::flushPendingBatch(SimulationContext& ctx) {
    if (!active_)
        return;
    if (common_stage_ && (!source_boundary_ready_ || &ctx != source_context_))
        throw std::invalid_argument("Common-source router has no completed boundary to flush.");
    if (pending_dt_ > 0.0) {
        if (live_passive_exchange_ && live_passive_exchange_->receipts().changingVolume() &&
            !live_passive_exchange_->preflightHistory(ctx, false))
            throw std::invalid_argument(live_passive_exchange_->historyPreflightError());
        const double span = pending_dt_;
        pending_dt_ = 0.0;
        coAdvanceStep(ctx, span, last_t_, BatchPhase::REPORT);
    }
}

/**
 * @brief Test qualification ownership for managed runtime water checkpointing.
 * @return True for attached standalone RK2 owner or common source with runtime water enabled.
 * Read-only, allocation-free; does not validate a complete boundary or save/restore anything.
 */
bool SurfaceRouter2D::runtimeWaterCheckpointing() const noexcept {
    return standaloneRk2Checkpointing() || (common_stage_ && common_stage_->runtimeWaterEnabled());
}
/**
 * @brief Test whether the attached common source owns runtime boundary checkpointing.
 * @return True only with common source and its runtime-boundary enable. No state validation,
 * mutation or allocation occurs; standalone RK2 uses its separate qualification route.
 */
bool SurfaceRouter2D::runtimeBoundaryCheckpointing() const noexcept {
    return common_stage_ && common_stage_->runtimeBoundariesEnabled();
}
/**
 * @brief Ask an attached common-source owner to admit proposed copied runtime water
 * prescriptions.
 * @param[in] surface Proposed immutable surface runtime rows and receipts.
 * @param[in] groundwater Proposed groundwater runtime rows and receipts.
 * @param[in] forcing Proposed held forcing rows and accepted rain receipts.
 * @param[in] time Finite elapsed proposed boundary s, matching the source owner's required
 * phase.
 * @param[in] boundary Optional borrowed proposed boundary owner; required by active boundary
 * profile.
 * @return Delegated diagnostic or empty on qualification. With no common stage returns empty
 * without validating any proposed record, including the standalone RK2 route.
 * @note Read-only proposal check; allocations/delegated validation may throw. Matching prepared
 * row/cell identities and exclusive stable source views are required; no adoption/advance
 * occurs.
 */
std::string SurfaceRouter2D::validateRuntimeWater(const RuntimeSources& surface,
                                                  const RuntimeSources& groundwater,
                                                  const RuntimeForcings& forcing, double time,
                                                  const BoundaryData* boundary) const {
    return common_stage_
               ? common_stage_->validateRuntimeWater(surface, groundwater, forcing, time, boundary)
               : std::string{};
}

/**
 * @param[in] report_ms Requested elapsed report time in ms, normally finite.
 * @return Clamped interpolation fraction [0,1] or 1 for no valid old side/nonpositive window
 * span. NaN is not independently rejected and can propagate. Read-only, allocation-free; no
 * flush or refresh.
 */
double SurfaceRouter2D::reportWeight(double report_ms) const noexcept {
    if (!report_old_valid_)
        return 1.0;
    const double span = report_window_new_ms_ - report_window_old_ms_;
    if (span <= 0.0)
        return 1.0;
    double f = (report_ms - report_window_old_ms_) / span;
    if (f < 0.0)
        f = 0.0;
    if (f > 1.0)
        f = 1.0;
    return f;
}

/**
 * @param[in,out] ctx Matching active context used to close old pending time before caller edits
 * forcing.
 * @note Inactive router returns. This method only flushes existing time; it does not
 * record/reset any forcing or independently force the next batch. flushPendingBatch
 * exceptions/partial-state contract apply. Exclusive lifecycle/forcing edit access required.
 */
void SurfaceRouter2D::prepareOneShotForcing(SimulationContext& ctx) {
    if (!active_)
        return;

    // Flush the partial sync batch so the one-shot forcing applies to future
    // time only; the next batch picks up the new prescription.
    flushPendingBatch(ctx);
}

void SurfaceRouter2D::applyOutfallQuality(const SimulationContext& ctx) {
    auto& discharges = outfall_exchange_.discharge_;
    if (!active_ || discharges.empty())
        return;
    // The batch may have advanced since the water landed: bring the pinned cells back first, as
    // syncPinnedVolumes uploads their water with the masses.
    ensureHostCells(ISurfaceSolver::kHostVolume | ISurfaceSolver::kHostHead |
                    ISurfaceSolver::kHostDepth | ISurfaceSolver::kHostTransport);
    // Read the node values directly: node_row_conc_ stays the published pre-quality sample the
    // marcher and the material checkpoint hold it to.
    auto& tr = state_.transport;
    discharge_row_.resize(static_cast<std::size_t>(tr.n_species));
    for (const auto& d : discharges) {
        nodeRowValues(ctx, d.node, discharge_row_.data());
        for (int sp = 0; sp < tr.n_species; ++sp) {
            const double dm = d.volume * discharge_row_[static_cast<std::size_t>(sp)];
            tr.cell_mass[tr.idx(sp, d.cell)] += dm;
            tr.gained_coupling[sp] += dm;
        }
    }
    discharges.clear();
    perf::ProcessTimer t_sync(perf::ProcessPhase::surface_pinned_sync);
    solver_->syncPinnedVolumes(sim_time_);
}

void SurfaceRouter2D::applySpillQuality(SimulationContext& ctx, double dt) {
    const auto& spill = ctx.nodes.coupling_spill_outflow;
    const auto& queue = ctx.nodes.coupling_spill_queue;
    const std::size_t points = node_coupling_points_.size();
    if (!active_ || !spill_correction_ || spill_owed_.size() != points || !(dt > 0.0))
        return;
    auto& tr = state_.transport;
    const auto ns = static_cast<std::size_t>(tr.n_species);
    spill_cells_.clear();
    for (std::size_t k = 0; k < points; ++k) {
        const auto ni = static_cast<std::size_t>(node_coupling_points_[k].node_idx);
        if (ni < spill.size() && spill[ni] > 0.0 && spill_owed_[k] > 0.0)
            spill_cells_.push_back(node_coupling_points_[k].cell_idx);
    }
    if (spill_cells_.empty())
        return;
    ensureHostCells(ISurfaceSolver::kHostMass);
    if (spill_unapplied_.size() != ns)
        spill_unapplied_.assign(ns, 0.0);
    discharge_row_.resize(ns);
    for (std::size_t k = 0; k < points; ++k) {
        const auto& cp = node_coupling_points_[k];
        const auto ni = static_cast<std::size_t>(cp.node_idx);
        if (!(ni < spill.size() && spill[ni] > 0.0 && spill_owed_[k] > 0.0))
            continue;
        // The queue drains in proportion, so the point's part of what the node removed is its
        // part of the queue before this step; spill queued before the record began (a hot start)
        // keeps its batch credit.
        const double removed = spill[ni] * dt;
        const double part =
            std::min(spill_owed_[k], removed * spill_owed_[k] / (queue[ni] + removed));
        const double fraction = part / spill_owed_[k];
        // The 1D books the spill it removes at the node's concentration after this quality step.
        nodeRowValues(ctx, cp.node_idx, discharge_row_.data());
        const double volume = part * options_.vol_1d_to_2d;
        for (std::size_t sp = 0; sp < ns; ++sp) {
            double& credited = spill_credited_[k * ns + sp];
            const double share = credited * fraction;
            credited -= share;
            double dm = volume * discharge_row_[sp] - share;
            if (dm == 0.0)
                continue;
            double& mass = tr.cell_mass[tr.idx(static_cast<int>(sp), cp.cell_idx)];
            if (!tr.signedRow(static_cast<int>(sp)) && mass + dm < 0.0) {
                spill_unapplied_[sp] += -(mass + dm);
                dm = -mass;
            }
            mass += dm;
            tr.gained_coupling[sp] += dm;
        }
        spill_owed_[k] -= part;
        if (!(queue[ni] > 0.0)) { // the node's queue is empty: so is the point's record
            spill_owed_[k] = 0.0;
            std::fill_n(spill_credited_.begin() + static_cast<std::ptrdiff_t>(k * ns), ns, 0.0);
        }
    }
    if (!spill_unapplied_warned_ && std::any_of(spill_unapplied_.begin(), spill_unapplied_.end(),
                                                [](double m) { return m > 0.0; })) {
        spill_unapplied_warned_ = true;
        ctx.warnings.push_back(
            "[2D quality] A junction spill's species fell below what its coupling cell was "
            "credited, and the cell held less than the difference; the remainder was not removed "
            "from the mesh.");
    }
    std::sort(spill_cells_.begin(), spill_cells_.end());
    spill_cells_.erase(std::unique(spill_cells_.begin(), spill_cells_.end()), spill_cells_.end());
    solver_->syncCellMasses(spill_cells_);
}

void SurfaceRouter2D::FvOutflowRecord::fit(std::size_t receivers, std::size_t ns) {
    if (water.size() == receivers && credit.size() == receivers * ns)
        return;
    water.assign(receivers, 0.0);
    credit.assign(receivers * ns, 0.0);
    adjust.assign(receivers * ns, 0.0);
    any = false;
}

double* SurfaceRouter2D::couplingQueueRow(SimulationContext& ctx, std::size_t node,
                                          std::size_t row) {
    const auto& tr = state_.transport;
    const auto npol = static_cast<std::size_t>(tr.n_pollut);
    if (row < npol) {
        auto& q = ctx.nodes.coupling_qual_queue;
        return (node + 1) * npol <= q.size() ? &q[node * npol + row] : nullptr;
    }
    if (static_cast<int>(row) == tr.age_row)
        return node < ctx.nodes.coupling_age_vol_queue.size()
                   ? &ctx.nodes.coupling_age_vol_queue[node]
                   : nullptr;
    if (static_cast<int>(row) == tr.temp_row)
        return node < ctx.nodes.coupling_temp_vol_queue.size()
                   ? &ctx.nodes.coupling_temp_vol_queue[node]
                   : nullptr;
    if (row < npol + static_cast<std::size_t>(tr.n_msx)) {
        auto& mq = ctx.reactions.msx_coupling_queue;
        const std::size_t k =
            node * static_cast<std::size_t>(ctx.reactions.n_species()) + (row - npol);
        return k < mq.size() ? &mq[k] : nullptr;
    }
    return nullptr;
}

void SurfaceRouter2D::recordFvOutflow(SimulationContext& ctx, const std::vector<double>& exch) {
    const auto& tr = state_.transport;
    const auto ns = static_cast<std::size_t>(tr.n_species);
    const auto nn = static_cast<std::size_t>(ctx.n_nodes());
    if (ns == 0 || node_row_conc_.size() < nn * ns)
        return;
    const std::size_t points = node_coupling_points_.size();
    const std::size_t live = std::min(exch.size(), points);
    // The beds carry species only when the aquifer transports the same rows.
    const auto& beds = subsurface_.nodeBeds();
    const bool with_beds = subsurface_.active() && subsurface_.transport().active() &&
                           subsurface_.transport().n_species == tr.n_species &&
                           subsurface_.bedRechargeVolumes().size() == beds.size();
    const std::size_t receivers = points + (with_beds ? beds.size() : 0);
    fv_pending_.fit(receivers, ns);
    fv_due_.fit(receivers, ns);
    // A batch closed inside the routing step is removed by the FV in the next step, after this
    // step's correction; one closed after it is removed in the next step too.
    FvOutflowRecord& record = fv_in_step_ ? fv_pending_ : fv_due_;
    if (fv_in_.size() != nn) {
        fv_in_.assign(nn, 0.0);
        fv_out_.assign(nn, 0.0);
        fv_keep_.assign(nn, -1.0);
    }
    fv_clip_.resize(nn * ns);

    // Each node's gross water in (drains, the aquifer's return) and out (spills, recharge).
    const auto node_of = [&](std::size_t r) -> std::size_t {
        return static_cast<std::size_t>(r < points ? node_coupling_points_[r].node_idx
                                                   : beds[r - points].node);
    };
    const auto out_of = [&](std::size_t r) -> double {
        if (r < points)
            return r < live && r < tr.exch_spill.size() ? tr.exch_spill[r] : 0.0;
        return subsurface_.bedRechargeVolumes()[r - points];
    };
    for (std::size_t k = 0; k < live; ++k) {
        const std::size_t ni = node_of(k);
        if (ni >= nn)
            continue;
        const double spill = out_of(k);
        fv_in_[ni] += std::max(0.0, exch[k] + spill);
        fv_out_[ni] += spill;
    }
    if (with_beds) {
        // The node's net bed volume plus its gross recharge is its gross return.
        const auto& nv = subsurface_.nodeExchangeVolumes();
        for (std::size_t b = 0; b < beds.size(); ++b) {
            const std::size_t ni = node_of(points + b);
            if (ni >= nn)
                continue;
            fv_in_[ni] += out_of(points + b);
            fv_out_[ni] += out_of(points + b);
        }
        for (std::size_t ni = 0; ni < nv.size() && ni < nn; ++ni)
            fv_in_[ni] += nv[ni];
    }

    const double f = options_.flow_2d_to_1d;
    for (std::size_t r = 0; r < receivers; ++r) {
        const std::size_t ni = node_of(r);
        if (ni >= nn || !(fv_out_[ni] > 0.0))
            continue;
        if (fv_keep_[ni] < 0.0) {
            // The paired outflow leaves at the published row it was credited at: it comes out
            // of the node's queued inflow mass. Only the net outflow is the FV's to remove.
            const double paired = std::min(std::max(0.0, fv_in_[ni]), fv_out_[ni]);
            fv_keep_[ni] = 1.0 - paired / fv_out_[ni];
            for (std::size_t sp = 0; sp < ns; ++sp) {
                double clip = 0.0;
                double* row = paired > 0.0 ? couplingQueueRow(ctx, ni, sp) : nullptr;
                if (row) {
                    *row -= paired * node_row_conc_[ni * ns + sp] * f;
                    // A node richer than its cells cannot owe its queue mass: the receivers
                    // give the deficit back instead.
                    if (*row < 0.0 && !tr.signedRow(static_cast<int>(sp))) {
                        clip = -*row / f;
                        *row = 0.0;
                    }
                }
                fv_clip_[ni * ns + sp] = clip;
            }
        }
        const double w = out_of(r);
        if (!(w > 0.0))
            continue;
        const double owed = w * fv_keep_[ni];
        const double share = w / fv_out_[ni];
        record.water[r] += owed;
        for (std::size_t sp = 0; sp < ns; ++sp) {
            record.credit[r * ns + sp] += owed * node_row_conc_[ni * ns + sp];
            record.adjust[r * ns + sp] -= fv_clip_[ni * ns + sp] * share;
        }
        record.any = true;
    }
    for (std::size_t r = 0; r < receivers; ++r) {
        const std::size_t ni = node_of(r);
        if (ni < nn) {
            fv_in_[ni] = fv_out_[ni] = 0.0;
            fv_keep_[ni] = -1.0;
        }
    }
    if (with_beds)
        for (std::size_t ni = 0; ni < nn; ++ni)
            fv_in_[ni] = 0.0;
}

void SurfaceRouter2D::applyFvOutflowQuality(SimulationContext& ctx, double dt) {
    fv_in_step_ = false;
    if (!active_ || !fv_outflow_correction_ || !(dt > 0.0) || !(fv_due_.any || fv_pending_.any))
        return;
    auto& tr = state_.transport;
    const auto ns = static_cast<std::size_t>(tr.n_species);
    const auto nn = static_cast<std::size_t>(ctx.n_nodes());
    const std::size_t points = node_coupling_points_.size();
    const std::size_t receivers = fv_due_.water.size();
    const auto& beds = subsurface_.nodeBeds();
    if (receivers > points + beds.size() || fv_in_.size() != nn)
        return;
    const auto node_of = [&](std::size_t r) -> std::size_t {
        return static_cast<std::size_t>(r < points ? node_coupling_points_[r].node_idx
                                                   : beds[r - points].node);
    };
    fv_unapplied_.resize(ns, 0.0);
    spill_cells_.clear();
    // A receiver takes dm: a cell on its transport row, a bed on its aquifer arrival slot. An
    // unsigned row gives no more than it holds.
    const auto apply = [&](std::size_t r, std::size_t sp, double dm) {
        if (dm == 0.0)
            return;
        if (r < points) {
            if (spill_cells_.empty())
                ensureHostCells(ISurfaceSolver::kHostMass);
            const int cell = node_coupling_points_[r].cell_idx;
            double& mass = tr.cell_mass[tr.idx(static_cast<int>(sp), cell)];
            if (!tr.signedRow(static_cast<int>(sp)) && mass + dm < 0.0) {
                fv_unapplied_[sp] += -(mass + dm);
                dm = -mass;
            }
            mass += dm;
            tr.gained_coupling[sp] += dm;
            spill_cells_.push_back(cell);
        } else {
            const double booked =
                subsurface_.bookBedMass(static_cast<int>(r - points), static_cast<int>(sp), dm);
            fv_unapplied_[sp] += std::abs(dm - booked);
        }
    };
    if (fv_due_.any) {
        // What each node owes for its earlier batches and for the batches closed in this step.
        for (std::size_t r = 0; r < receivers; ++r) {
            const std::size_t ni = node_of(r);
            if (ni < nn) {
                fv_in_[ni] += fv_due_.water[r];
                fv_out_[ni] += fv_pending_.water[r];
            }
        }
        discharge_row_.resize(ns);
        const double v = options_.vol_1d_to_2d;
        for (std::size_t r = 0; r < receivers; ++r) {
            const std::size_t ni = node_of(r);
            if (ni >= nn)
                continue;
            // The FV removed the node's net coupling outflow of this step at the node's
            // concentration after its quality step.
            const double owed = fv_in_[ni];
            const double removed = std::max(0.0, -ctx.nodes.coupling_inflow[ni]) * dt * v;
            const double g =
                fv_due_.water[r] > 0.0 && owed > 0.0 ? std::min(1.0, removed / owed) : 0.0;
            nodeRowValues(ctx, static_cast<int>(ni), discharge_row_.data());
            for (std::size_t sp = 0; sp < ns; ++sp) {
                double& credit = fv_due_.credit[r * ns + sp];
                double& adjust = fv_due_.adjust[r * ns + sp];
                apply(r, sp, adjust + g * (fv_due_.water[r] * discharge_row_[sp] - credit));
                credit -= g * credit;
                adjust = 0.0;
            }
            fv_due_.water[r] -= g * fv_due_.water[r];
            // Nothing of the earlier batches is left to remove: what was not removed keeps its
            // batch credit.
            const double left =
                std::max(0.0, -(ctx.nodes.coupling_queue[ni] + ctx.nodes.coupling_volume[ni])) * v -
                fv_out_[ni];
            if (!(left > 1e-9 * (owed + fv_out_[ni]))) {
                fv_due_.water[r] = 0.0;
                std::fill_n(fv_due_.credit.begin() + static_cast<std::ptrdiff_t>(r * ns), ns, 0.0);
            }
        }
        for (std::size_t r = 0; r < receivers; ++r) {
            const std::size_t ni = node_of(r);
            if (ni < nn)
                fv_in_[ni] = fv_out_[ni] = 0.0;
        }
    }
    // The batches closed in this step give back now what their floored queues could not take,
    // and are the FV's to remove in the next step.
    bool any = false;
    for (std::size_t r = 0; r < receivers; ++r) {
        for (std::size_t sp = 0; sp < ns; ++sp) {
            double& adjust = fv_pending_.adjust[r * ns + sp];
            apply(r, sp, adjust);
            adjust = 0.0;
            fv_due_.credit[r * ns + sp] += fv_pending_.credit[r * ns + sp];
            fv_pending_.credit[r * ns + sp] = 0.0;
        }
        fv_due_.water[r] += fv_pending_.water[r];
        fv_pending_.water[r] = 0.0;
        any = any || fv_due_.water[r] > 0.0;
    }
    fv_due_.any = any;
    fv_pending_.any = false;
    if (!fv_unapplied_warned_ &&
        std::any_of(fv_unapplied_.begin(), fv_unapplied_.end(), [](double m) { return m > 0.0; })) {
        fv_unapplied_warned_ = true;
        ctx.warnings.push_back(
            "[2D quality] A node's coupling outflow carried less species than its coupling cell or "
            "aquifer was credited, and the receiver held less than the difference; the remainder "
            "was not removed from it.");
    }
    if (!spill_cells_.empty()) {
        std::sort(spill_cells_.begin(), spill_cells_.end());
        spill_cells_.erase(std::unique(spill_cells_.begin(), spill_cells_.end()),
                           spill_cells_.end());
        solver_->syncCellMasses(spill_cells_);
    }
}

void SurfaceRouter2D::applyLinkSeepageQuality(const SimulationContext& ctx, bool fv_quality) {
    if (seepage_deferred_.empty())
        return;
    const auto& gtr = subsurface_.transport();
    const auto ns = static_cast<std::size_t>(gtr.n_species);
    std::vector<double> concentration(ns);
    for (std::size_t e = 0; e < seepage_deferred_.size(); ++e) {
        const auto& d = seepage_deferred_[e];
        const auto& sh = aquifer_link_shares_[d.share];
        // The FV transport booked the seepage at the conduit's mixed concentration; any other
        // quality step booked it at the concentration the step started from.
        for (std::size_t sp = 0; sp < ns; ++sp)
            concentration[sp] = fv_quality ? linkRowConc(ctx, sh.link, static_cast<int>(sp), gtr)
                                           : seepage_conc_[e * ns + sp];
        if (gtr.n_layers > 0) {
            for (const auto& contact : sh.contacts)
                subsurface_.bookLinkContact(sh.cell, d.volume * contact.weight / sh.weight,
                                            concentration, contact.begin, contact.end);
        } else {
            for (std::size_t sp = 0; sp < ns; ++sp)
                if (concentration[sp] != 0.0)
                    subsurface_.bookLinkSeepageMass(sh.cell, static_cast<int>(sp),
                                                    d.volume * concentration[sp]);
        }
    }
    seepage_deferred_.clear();
    seepage_conc_.clear();
}

/**
 * @brief Refresh the node-major native row cache borrowed by mesh exchange kernels.
 * @param[in] ctx Matching prepared native pollutant/MSX concentrations, age s and temperature
 * degC.
 * @note Returns for inactive transport or cache extent != n_species*n_nodes. Copies available
 * native values into [node*n_species+row], zero-filling missing source entries; no conversion,
 * physical inventory/clock mutation or destination allocation. Requires canonical row ordering
 * and exclusive cache access; does not validate concentration admissibility.
 */
void SurfaceRouter2D::publishNodeRows(const SimulationContext& ctx) {
    auto& tr = state_.transport;
    const auto ns = static_cast<std::size_t>(tr.n_species);
    if (!tr.active() || node_row_conc_.size() != ns * static_cast<std::size_t>(ctx.n_nodes()))
        return;
    perf::ProcessTimer t_rows(perf::ProcessPhase::surface_node_rows);
    if (peer_passive_exchange_)
        material_publisher_ms_ = ctx.elapsed_ms;
    for (int n = 0; n < ctx.n_nodes(); ++n)
        nodeRowValues(ctx, n, &node_row_conc_[static_cast<std::size_t>(n) * ns]);
}

void SurfaceRouter2D::nodeRowValues(const SimulationContext& ctx, int node, double* row) const {
    const auto& tr = state_.transport;
    const auto np = static_cast<std::size_t>(tr.n_pollut);
    const auto nm = static_cast<std::size_t>(tr.n_msx);
    const auto& conc = ctx.nodes.conc;             // [node * np + p]
    const auto& msx = ctx.reactions.msx_node_conc; // [node * nm_all + m] (LEGACY R4b)
    const auto nm_all = static_cast<std::size_t>(ctx.reactions.n_species());
    const auto un = static_cast<std::size_t>(node);
    for (std::size_t p = 0; p < np; ++p)
        row[p] = ((un + 1) * np <= conc.size()) ? conc[un * np + p] : 0.0;
    for (std::size_t m = 0; m < nm; ++m)
        row[np + m] = ((un + 1) * nm_all <= msx.size()) ? msx[un * nm_all + m] : 0.0;
    if (tr.age_row >= 0)
        row[static_cast<std::size_t>(tr.age_row)] =
            (un < ctx.water_age_state.node_age.size()) ? ctx.water_age_state.node_age[un] : 0.0;
    if (tr.temp_row >= 0)
        row[static_cast<std::size_t>(tr.temp_row)] =
            (un < ctx.heat_state.node_temp.size()) ? ctx.heat_state.node_temp[un] : 0.0;
}

/**
 * @brief Apply post-advance native age and reactions, or report already accepted coupled RK2
 * loss.
 * @param[in,out] ctx Matching prepared pollutant/reaction laws, scoped workspace and native
 * ledgers.
 * @param[in] dt Positive finite accepted duration s; inactive transport/nonpositive/NaN returns.
 * @note Coupled global RK2 only synchronizes unreported reaction receipts because physics was
 * split inside RK2. Other modes add dt*volume to surface age inventory and age finite local bed,
 * then run native exact pollutant decay/BULK PIPE kinetics on cells with volume>dry_depth*area.
 * Converts volume to ft3 for native balance while concentrations retain native values; age/temp
 * rows do not react. No water/engine clock change. Allocates scratch and may throw after
 * age/earlier ledger changes; requires exclusive native workspace/context and exactly-once
 * accepted-step ownership.
 */
void SurfaceRouter2D::applyAgingAndReactions(SimulationContext& ctx, double dt) {
    auto& tr = state_.transport;
    if (!tr.active() || !(dt > 0.0))
        return;
    const auto nt = static_cast<std::size_t>(tr.n_cells);

#ifdef OPENSWMM_HAS_2D
    if (subsurface_.active() && options_.momentum == Momentum2D::FULL_SWE && options_.rk2Stages()) {
        auto* cpu = dynamic_cast<ExplicitInertialSolver*>(solver_.get());
        if (!cpu)
            throw std::runtime_error("RK2 surface reaction owner is unavailable.");
        cpu->syncRk2ReactionReport(ctx);
        return;
    }
#endif

    // The solver ran the stage on its own state (see SurfaceReactionStage):
    // book what it reports and do not repeat it here.
    if (tr.stage.done) {
        auto& stage = tr.stage;
        stage.done = false;
        if (!ageLocalBedPorewater(state_.heat, dt))
            throw std::runtime_error("Local bed porewater age overflow.");
        auto& reacted = ctx.mass_balance.qual_routing_reacted;
        for (std::size_t p = 0; p < stage.decays.size() && p < reacted.size(); ++p)
            if (stage.decays[p])
                reacted[p] += stage.removed[p];
        if (stage.failed_cells > 0 && !ctx.reactions.warned_react_failure) {
            ctx.reactions.warned_react_failure = true;
            ctx.warnings.push_back(std::string("Reaction step failed at ARD cell index ") +
                                   std::to_string(stage.first_failed_cell) +
                                   " (element state left unchanged): " +
                                   transport::rxk::statusMessage(stage.first_failed_status));
        }
        if (stage.clamped_cells > 0)
            transport::noteNegativeClamp(ctx, "a transport cell");
        return;
    }
    // The host runs the stage: the aging and the reactions below read every cell's volume and
    // masses (plan R1.1a: pulled here, below the return above, so a device-run stage costs no
    // copy; plan R1.1: the masses too, and the writes below are announced).
    ensureHostSurface(ISurfaceSolver::kHostVolume | ISurfaceSolver::kHostMass);

    // A1a on the surface: d(age)/dt = 1, exactly — the age row is an
    // age-VOLUME, so += dt·V advances the mean age of every cell's water by
    // dt at constant volume. Dry cells hold ~0 volume and stay put. Lie-split
    // after the advance like the ARD engine's aging stage.
    if (tr.age_row >= 0 && !(subsurface_.active() && options_.momentum == Momentum2D::FULL_SWE &&
                             options_.rk2Stages())) {
        const auto ar = static_cast<std::size_t>(tr.age_row);
        for (std::size_t c = 0; c < nt; ++c)
            tr.cell_mass[ar * nt + c] += dt * state_.volume[c];
        ledgersChangedOnHost(ISurfaceSolver::kHostMass); // the host rewrote the age row
    }
    if (!ageLocalBedPorewater(state_.heat, dt))
        throw std::runtime_error("Local bed porewater age overflow.");

    // E4/S4 reaction stage, reusing reactArdStage on a per-cell CONCENTRATION
    // view (mass / volume) of the WET cells: pollutant kdecay (exact
    // exponential, booked to qual_routing_reacted in 1D mass units through
    // cell_a = V·f, cell_dx = 1) and MSX pipe-scope integration with the
    // cell's own temperature row. No node stores here (n_nodes = 0). Dry
    // cells are skipped: no meaningful concentration, negligible mass.
    const bool any_decay = [&] {
        for (int p = 0; p < tr.n_pollut; ++p)
            if (ctx.pollutants.k_decay[static_cast<std::size_t>(p)] != 0.0)
                return true;
        return false;
    }();
    if (!any_decay && tr.n_msx == 0)
        return;
    const auto ns = static_cast<std::size_t>(tr.n_species);
    const double dry_h = options_.dry_depth;
    react_phi_.assign(ns * nt, 0.0);
    react_a_.assign(nt, 0.0);
    react_dx_.assign(nt, 1.0);
    for (std::size_t c = 0; c < nt; ++c) {
        const double v = state_.volume[c];
        if (!(v > dry_h * mesh_.tri_area[c]))
            continue;
        react_a_[c] = v * options_.flow_2d_to_1d; // 1D volume units
        for (std::size_t s = 0; s < ns; ++s)
            react_phi_[s * nt + c] = tr.cell_mass[s * nt + c] / v;
    }
    transport::reactArdStage(ctx, dt, react_phi_.data(), react_a_.data(), react_dx_.data(),
                             static_cast<int>(nt),
                             /*node_mass*/ nullptr, /*node_vol*/ nullptr,
                             /*n_nodes*/ 0, tr.n_pollut, static_cast<int>(ns), 0.0, tr.temp_row);
    for (std::size_t c = 0; c < nt; ++c) {
        if (react_a_[c] == 0.0)
            continue; // dry: untouched
        const double v = state_.volume[c];
        const auto n_react = static_cast<std::size_t>(tr.n_pollut + tr.n_msx);
        for (std::size_t s = 0; s < n_react; ++s) // age/temp rows do not react
            tr.cell_mass[s * nt + c] = react_phi_[s * nt + c] * v;
    }
    ledgersChangedOnHost(ISurfaceSolver::kHostMass); // the host rewrote the reacting rows
}

/**
 * @brief Zero the batch outfall accumulator and reset its exchange window counters.
 * @note Does not clear canonical cumulative receipts, native queues, water or clocks. Requires
 * exclusive exchange owner; no allocation or independent chronology validation.
 */
void SurfaceRouter2D::resetWindowAccumulators() {
    std::fill(window_outfall_accum_.begin(), window_outfall_accum_.end(), 0.0);
    outfall_exchange_.resetWindow();
}

void SurfaceRouter2D::flushFinalBatch(SimulationContext& ctx) {
    // Flush the partial sync batch so the 2D clock (and the exchange booking)
    // ends at the simulation end instead of up to one batch short. The
    // marcher always integrates the whole span — no failure/backlog handling.
    if (active_ && pending_dt_ > 0.0 &&
        (!live_passive_exchange_ || !live_passive_exchange_->failed()) &&
        (!peer_passive_exchange_ || !peer_passive_exchange_->failed())) {
        if (live_passive_exchange_ && live_passive_exchange_->receipts().changingVolume() &&
            !live_passive_exchange_->preflightHistory(ctx, false))
            throw std::invalid_argument(live_passive_exchange_->historyPreflightError());
        const double span = pending_dt_;
        pending_dt_ = 0.0;
        coAdvanceStep(ctx, span, last_t_, BatchPhase::FINAL);
    }
}

namespace {
/// The counters of two marchers in sequence as one run's: sums, extremes, and a mean of the
/// active fraction weighted by the substeps each one ran; the last step is the later one's.
ISurfaceSolver::RunStats foldRunStats(const ISurfaceSolver::RunStats& a,
                                      const ISurfaceSolver::RunStats& b) {
    ISurfaceSolver::RunStats out = b;
    out.nsteps = a.nsteps + b.nsteps;
    out.nrhs = a.nrhs + b.nrhs;
    out.align_cliffs = a.align_cliffs + b.align_cliffs;
    out.n_tiers = std::max(a.n_tiers, b.n_tiers);
    for (int k = 0; k < 8; ++k)
        out.tier_cells[k] = a.tier_cells[k] + b.tier_cells[k];
    if (a.active_frac_min >= 0.0 && b.active_frac_min >= 0.0) {
        out.active_frac_min = std::min(a.active_frac_min, b.active_frac_min);
        out.active_frac_max = std::max(a.active_frac_max, b.active_frac_max);
        const double w = static_cast<double>(a.nsteps + b.nsteps);
        out.active_frac_mean = w > 0.0 ? (a.active_frac_mean * static_cast<double>(a.nsteps) +
                                          b.active_frac_mean * static_cast<double>(b.nsteps)) /
                                             w
                                       : b.active_frac_mean;
    } else if (a.active_frac_min >= 0.0) {
        out.active_frac_min = a.active_frac_min;
        out.active_frac_mean = a.active_frac_mean;
        out.active_frac_max = a.active_frac_max;
    }
    return out;
}
} // namespace

/**
 * @param[in,out] ctx Matching live context for pending physics, solver statistics and warning
 * receipts.
 * @note Flushes remaining batch first; captures solver statistics and finalizes solver
 * internals, then records dispersion limiter advisories, clears source/checkpoint attachments
 * and marks inactive. Retains router mesh/state and solver object for inspection; does not
 * destroy the solver pointer. Delegated advance/finalize or warning allocation can throw after
 * partial cleanup. Must be called serially with borrowed owners still alive, before their
 * destruction.
 */
void SurfaceRouter2D::finalize(SimulationContext& ctx) {
    flushFinalBatch(ctx);
#ifdef OPENSWMM_HAS_2D
    if (solver_) {
        // Publish cumulative solver statistics BEFORE finalize() frees the
        // memory the counters live in (the "2D Solver Statistics" report
        // block reads these).
        auto s = solver_->run_stats();
        if (amr_dynamic_) // the marchers the adapts replaced counted too
            s = foldRunStats(amr_prior_stats_, s);
        auto& mb = ctx.mass_balance_2d;
        mb.solver_nsteps = s.nsteps;
        mb.solver_nrhs = s.nrhs;
        mb.solver_last_h = s.last_h;
        mb.solver_avg_h =
            (s.nsteps > 0 && sim_time_ > 0.0) ? sim_time_ / static_cast<double>(s.nsteps) : 0.0;
        mb.solver_active_min = s.active_frac_min;
        mb.solver_active_mean = s.active_frac_mean;
        mb.solver_active_max = s.active_frac_max;
        mb.solver_n_tiers = s.n_tiers;
        for (int k = 0; k < s.n_tiers && k < 8; ++k)
            mb.solver_tier_cells[k] = s.tier_cells[k];
        if (amr_dynamic_) {
            mb.amr_adapts = amr_stats_.adapts;
            mb.amr_families_joined = amr_stats_.families_joined;
            mb.amr_families_split = amr_stats_.families_split;
            mb.amr_refused = amr_stats_.refused;
            mb.amr_cells_min = amr_stats_.cells_min;
            mb.amr_cells_max = amr_stats_.cells_max;
        }
        solver_->finalize();
    }
    if (active_ && perf::enabled() &&
        perf::process_attribution_valid.load(std::memory_order_relaxed))
        subsurface_.clockTelemetry().dump(subsurface_.coverage(),
                                          std::getenv("OPENSWMM_GW_CLOCK_CELLS") != nullptr);
#endif
    // S2 telemetry: a face whose dispersive exchange was capped is a face
    // where D·dt/d² exceeded the explicit limit — the physics stayed bounded
    // but the dispersion RATE was degraded there. Surfaced as a warning so a
    // modeller sees it without instrumenting the state.
    if (state_.transport.dispersion_limiter_binds > 0) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "WARNING: 2D dispersion exchange was limited on %ld face-firing(s) "
                      "(D·dt/dx² above the explicit limit); the dispersion rate is "
                      "under-resolved at the marcher's time step there. Reduce "
                      "DISPERSION or MAX_TIMESTEP, or refine the mesh.",
                      state_.transport.dispersion_limiter_binds);
        ctx.warnings.push_back(buf);
    }
    // #357: a coupled node whose 1D -> 2D spill the per-step pond budget cut (eq. 9-30b). A
    // pond that empties within a step is withheld correctly, so the warning takes a share: the
    // node that lost the most, when it lost at least kSpillCapWarnShare of what the law asked.
    {
        constexpr double kSpillCapWarnShare = 0.05;
        std::size_t capped = 0, worst = 0;
        double worst_share = 0.0;
        for (std::size_t i = 0; i < ctx.coupled_spill_withheld.size(); ++i) {
            const double w = ctx.coupled_spill_withheld[i];
            if (!(w > 0.0))
                continue;
            ++capped;
            const double share = w / ctx.coupled_spill_asked[i];
            if (share > worst_share) {
                worst_share = share;
                worst = i;
            }
        }
        if (capped > 0 && worst_share >= kSpillCapWarnShare) {
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                          "WARNING: the 1D -> 2D spill at %zu coupled node(s) was limited by the "
                          "per-routing-step pond budget (hydraulics reference eq. 9-30b); the "
                          "largest share at node %s: %.3f m3 withheld of %.3f m3 asked. A node "
                          "refilled within the step spills at most its pond per step, so a "
                          "smaller ROUTING_STEP raises its spill. See the Coupled Node Spill Cap "
                          "Summary.",
                          capped, ctx.node_names.name_of(static_cast<int>(worst)).c_str(),
                          ctx.coupled_spill_withheld[worst], ctx.coupled_spill_asked[worst]);
            ctx.warnings.push_back(buf);
        }
    }
    active_ = false;
    common_stage_ = nullptr;
    source_context_ = nullptr;
    joint_hydraulic_ = nullptr;
    paired_water_checkpoint_ = false;
    source_boundary_ready_ = false;
}

/**
 * @brief Read a CPU RK2 surface native reaction loss without consuming its receipt.
 * @param[in] row Zero-based canonical native row; invalid rows return zero through CPU owner.
 * @return Cumulative signed native inventory loss for supported CPU row, otherwise zero
 * (including plugin/no-2D build). No conversion, allocation, physical/clock mutation or report
 * delivery occurs.
 */
double SurfaceRouter2D::surfaceReactionLoss(int row) const noexcept {
#ifdef OPENSWMM_HAS_2D
    if (const auto* cpu = dynamic_cast<const ExplicitInertialSolver*>(solver_.get()))
        return cpu->surfaceReactionLoss(row);
#endif
    return 0;
}

void SurfaceRouter2D::surfaceRestoredFromHotstart(SimulationContext& ctx) {
    if (!active_ || !solver_)
        return;
    solver_->resyncFromVolumes(sim_time_);
    ledgersChangedOnHost(ISurfaceSolver::kLedgerAll | ISurfaceSolver::kHostTransport |
                         ISurfaceSolver::kHostEdgeFlux);
    if (amr_dynamic_) { // the restore wrote the run state (hotstartState): republish from it
        if (!amr_infil_rate_.empty())
            amr_infil_rate_ = state_.infil_rate;
        published_stale_ = true;
    }
    ctx.mass_balance_2d.init_storage = totalVolume();
    ctx.mass_balance_2d.final_storage = ctx.mass_balance_2d.init_storage;
    render_dirty_ = true;
}

/**
 * @brief Sum canonical surface water volume over all prepared mesh cells.
 * @return Surface storage m3, in ascending cell order; no depth*area reconstruction or finite
 * repair.
 * @note Requires state.volume extent>=n_cells and stable exclusive/const-consistent model. No
 * physics, allocation or clock change; active flag is not checked.
 */
double SurfaceRouter2D::totalVolume() const {
    ensureHostSurface(ISurfaceSolver::kHostVolume);
    // Volume is the integrated state — sum it directly (for a partly-wet cell
    // V ≠ h̄·A_total, so the old depth×area form would be wrong under VFR).
    double vol = 0.0;
    int nt = mesh_.n_triangles();
    for (int i = 0; i < nt; ++i) {
        vol += state_.volume[i];
    }
    return vol;
}

/**
 * @brief Read the signed reported coupling rate of one valid cell, m/s.
 * @note Held forcing and accepted native junction receipts are combined only for reporting;
 * the prescribed solver source is unchanged. Native receipts use their completed interval.
 * @note Requires matching prepared cell arrays; active flag is not checked. Read-only, no
 * validation, reconstruction, allocation, physical or clock change.
 */
const std::vector<double>& SurfaceRouter2D::couplingExchangeVolumes() const noexcept {
    static const std::vector<double> empty;
    return solver_ ? solver_->last_coupling_exchange() : empty;
}

double SurfaceRouter2D::couplingFlux(int cell) const noexcept {
    // Under AMR DYNAMIC `cell` is an authored cell and the rate comes from the publication; a
    // live exchange point sits on a pinned run cell, which is one authored cell.
    const SurfaceStateData& st = state();
    const MeshData& msh = mesh();
    double rate = st.coupling_flux[static_cast<std::size_t>(cell)];
    if (!solver_ || !(solver_->last_coupling_interval() > 0))
        return rate;
    const auto& exchange = solver_->last_coupling_exchange();
    const double scale = msh.tri_area[cell] * solver_->last_coupling_interval();
    if (!(scale > 0))
        return rate;
    for (std::size_t k = 0; k < std::min(exchange.size(), node_coupling_points_.size()); ++k) {
        const int c = node_coupling_points_[k].cell_idx;
        if ((amr_dynamic_ ? authoredOfRunCell(c) : c) == cell)
            rate -= exchange[k] / scale; // Receipts are positive from surface to node.
    }
    return rate;
}

void SurfaceRouter2D::copyCouplingFluxes(double* values) const noexcept {
    const SurfaceStateData& st = state();
    const MeshData& msh = mesh();
    std::copy(st.coupling_flux.begin(), st.coupling_flux.end(), values);
    if (!solver_ || !(solver_->last_coupling_interval() > 0))
        return;
    const auto& exchange = solver_->last_coupling_exchange();
    for (std::size_t k = 0; k < std::min(exchange.size(), node_coupling_points_.size()); ++k) {
        const int c = node_coupling_points_[k].cell_idx;
        const int cell = amr_dynamic_ ? authoredOfRunCell(c) : c;
        if (cell < 0)
            continue;
        const double scale = msh.tri_area[cell] * solver_->last_coupling_interval();
        if (scale > 0)
            values[cell] -= exchange[k] / scale;
    }
}

double SurfaceRouter2D::netSource(int cell) const noexcept {
    // Retain the solver's other source diagnostics and add only the native
    // exchange that is absent from its prescribed coupling RHS.
    const SurfaceStateData& st = state();
    return st.net_source[cell] + (couplingFlux(cell) - st.coupling_flux[cell]);
}

void SurfaceRouter2D::copyNetSources(double* values) const noexcept {
    copyCouplingFluxes(values);
    const SurfaceStateData& st = state();
    const MeshData& msh = mesh();
    for (int i = 0; i < msh.n_cells(); ++i)
        values[i] = st.net_source[i] + (values[i] - st.coupling_flux[i]);
}

double SurfaceRouter2D::totalExchangeFlow() const {
    double flow = 0.0;
    int nt = mesh_.n_triangles();
    for (int i = 0; i < nt; ++i) {
        flow += state_.coupling_flux[i] * mesh_.tri_area[i];
    }
    if (solver_ && solver_->last_coupling_interval() > 0)
        for (double volume : solver_->last_coupling_exchange())
            flow -= volume / solver_->last_coupling_interval();
    return flow;
}


// ============================================================================
// initGridRainfall (SR-2c) — build the pixel mapping and open the grid file
// ============================================================================

bool SurfaceRouter2D::initGridRainfall(const uncertainty::SoftGridSourceSpec& spec,
                                       const std::string& inp_dir) {
    grid_init_error_.clear();
    std::string path = spec.file_path;
    if (!path.empty() && path[0] != '/' && !inp_dir.empty())
        path = inp_dir + "/" + path;

    if (!grid_reader_.open(path)) {
        // Failed to open — the grid forcing stays inactive and updateRainfall
        // falls back to the gage path, exactly as if it were never configured.
        return false;
    }
    grid_reader_opened_ = true;

    const int nx = grid_reader_.nx();
    const int ny = grid_reader_.ny();
    const auto& x_coords = grid_reader_.x_coords();
    const auto& y_coords = grid_reader_.y_coords();

    // CENTROID mapping: nearest pixel center to each triangle centroid. Grids
    // are small (this is a rainfall field, not the surface mesh), so a linear
    // nearest-index scan per axis is simpler than a binary search and not
    // worth optimizing — this runs once, at init.
    const int nt = mesh_.n_triangles();
    grid_px_.resize(static_cast<std::size_t>(nt));
    for (int i = 0; i < nt; ++i) {
        const double cx = mesh_.tri_cx[static_cast<std::size_t>(i)];
        const double cy = mesh_.tri_cy[static_cast<std::size_t>(i)];

        int ix = 0;
        for (int j = 1; j < nx; ++j)
            if (std::abs(cx - x_coords[static_cast<std::size_t>(j)])
                < std::abs(cx - x_coords[static_cast<std::size_t>(ix)]))
                ix = j;

        int iy = 0;
        for (int j = 1; j < ny; ++j)
            if (std::abs(cy - y_coords[static_cast<std::size_t>(j)])
                < std::abs(cy - y_coords[static_cast<std::size_t>(iy)]))
                iy = j;

        // Row-major (ny, nx) flat index, matching the HDF5 plane layout.
        grid_px_[static_cast<std::size_t>(i)] =
            static_cast<uint32_t>(iy * nx + ix);
    }

    // BILINEAR mapping: 4-pixel weighted gather. Needs at least a 2x2 grid;
    // a degenerate grid falls back to the CENTROID mapping already built above.
    grid_mapping_ = spec.mapping;
    if (grid_mapping_ == uncertainty::GridMapping::BILINEAR) {
        if (nx < 2 || ny < 2) {
            grid_mapping_ = uncertainty::GridMapping::CENTROID;
        } else {
            grid_bilin_idx_.assign(static_cast<std::size_t>(4 * nt), 0);
            grid_bilin_w_.assign(static_cast<std::size_t>(4 * nt), 0.0f);
            for (int i = 0; i < nt; ++i) {
                const double cx = mesh_.tri_cx[static_cast<std::size_t>(i)];
                const double cy = mesh_.tri_cy[static_cast<std::size_t>(i)];
                uint32_t idx4[4];
                double   w4[4];
                uncertainty::bilinearWeights(cx, cy, x_coords, y_coords, idx4, w4);
                const auto base = static_cast<std::size_t>(4 * i);
                for (int k = 0; k < 4; ++k) {
                    grid_bilin_idx_[base + static_cast<std::size_t>(k)] = idx4[k];
                    grid_bilin_w_[base + static_cast<std::size_t>(k)] =
                        static_cast<float>(w4[k]);
                }
            }
        }
    }

    // SP2: spread planes for the ROM's soft-forcing channel. Sized exactly once
    // (the ROM holds raw pointers into them) and zeroed here.
    grid_force_location_ = spec.force_location;
    grid_spread_a_.assign(static_cast<std::size_t>(nt), 0.0);
    grid_spread_b_.assign(static_cast<std::size_t>(nt), 0.0);
    grid_soft_warned_ = false;

    // SP3: correlated coherence. The field is built lazily on the first spread
    // step (it needs the ROM's coefficient column). H7 scope guard: CORR_LEN x
    // MIXED is refused here, where the file's family is first known, as a hard
    // error surfaced by the engine (see gridInitError()).
    grid_soft_corr_len_ = (spec.coherence == uncertainty::Coherence::CORR_LEN)
                              ? spec.corr_len : 0.0;
    grid_soft_field_built_ = false;
    grid_soft_reduced_ = false;
    grid_soft_corr_warned_ = false;
    grid_soft_field_.clear();
    grid_soft_basis_.clear();
    grid_soft_psi_.clear();
    grid_soft_a_.clear();
    if (grid_soft_corr_len_ > 0.0 && grid_reader_.family() == GridFamily::MIXED) {
        grid_init_error_ =
            "[SOFT_RAINFALL_GRID]: COHERENCE CORR_LEN cannot be combined with a "
            "family=MIXED grid: the correlated field carries one coefficient "
            "family per source. Use COHERENCE FULL for MIXED grids, or a single "
            "family with CORR_LEN. (CORR_LEN x MIXED is additive future work -- "
            "PR H7 scope guard.)";
        grid_reader_.close();
        grid_reader_opened_ = false;
        return false;
    }

    grid_2d_active_ = true;
    return true;
}


/**
 * @brief Publish the current batch gage-mean rainfall field before external forcing composition.
 * @param[in,out] ctx Matching gage rainfall/display-unit configuration; logically read by this
 * helper.
 * @note Uses integrated window rates only when their extent matches gage count, otherwise
 * current native gage rates. Copies n_gages values into cached last sample and delegates cell
 * mapping. Requires source extent>=n_gages; allocation can leave cache updated before field
 * mapping. No gage clock or water advance and no per-cell forcing composition here; exclusive
 * field access required.
 */
void SurfaceRouter2D::updateRainfall(SimulationContext& ctx) {
    // SR-2c: with FORCE_LOCATION the grid's /location plane, when present,
    // overrides the gage path entirely for this step -- deterministic gridded
    // rainfall is a complete replacement for the gage forcing, not a blend.
    // SP2: the /spread plane is independent of that choice. It is mapped every
    // step the grid is active and handed to the ROM, using whatever rainfall
    // was finally decided (grid or gages) as the location.
    const float* spread_plane = nullptr;
    bool location_from_grid   = false;

    if (grid_2d_active_ && grid_reader_opened_) {
        const double t_now = ctx.current_time;
        const bool grid_ready = grid_reader_.has_current() || grid_reader_.advance();
        if (grid_ready) {
            // Advance only while a NEXT plane exists and has become valid.
            // GridFileReader::time_next() returns the CURRENT plane's own time
            // when there is no next plane, so without the spread_next() guard
            // this loop runs off the end once t_now passes the last plane's
            // timestamp: advance() then marks the reader exhausted and the
            // grid silently stops forcing for the rest of the run. The last
            // plane is held, as for any step function of time. (The pre-port
            // code had this guard; the SR-2c re-port dropped it. A single-plane
            // grid therefore only worked at t = 0.)
            while (grid_reader_.has_current()
                   && grid_reader_.spread_next() != nullptr
                   && grid_reader_.time_next() < t_now) {
                if (!grid_reader_.advance()) break;
            }

            const float* loc = grid_reader_.location_now();
            spread_plane = grid_reader_.spread_now();

            if (grid_force_location_ && loc) {
                const double to_ms =
                    (ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)) == 0)
                        ? (0.0254 / 3600.0)   // US: in/hr -> m/s
                        : (0.001  / 3600.0);  // SI: mm/hr -> m/s
                const int      nx   = grid_reader_.nx();
                const int      ny   = grid_reader_.ny();
                const uint32_t npix = static_cast<uint32_t>(nx * ny);
                const int      nt   = mesh_.n_triangles();

                for (int i = 0; i < nt; ++i) {
                    double v;
                    if (grid_mapping_ == uncertainty::GridMapping::BILINEAR
                        && !grid_bilin_idx_.empty()) {
                        const auto base = static_cast<std::size_t>(4 * i);
                        v = 0.0;
                        for (int k = 0; k < 4; ++k) {
                            const uint32_t px =
                                grid_bilin_idx_[base + static_cast<std::size_t>(k)];
                            if (px < npix)
                                v += static_cast<double>(
                                        grid_bilin_w_[base + static_cast<std::size_t>(k)])
                                   * static_cast<double>(loc[px]);
                        }
                    } else {
                        const uint32_t px = grid_px_[static_cast<std::size_t>(i)];
                        v = (px < npix) ? static_cast<double>(loc[px]) : 0.0;
                    }
                    state_.rainfall[static_cast<std::size_t>(i)] = v * to_ms;
                }
                location_from_grid = true;
            }
        }
        // No current plane (or no /location while forced) -- the gage path
        // decides the location for this step.
    }

    if (!location_from_grid) updateRainfallFromGages(ctx);

    // SP2: soft forcing from /spread. Only meaningful with a live 2D ROM; the
    // deterministic rainfall above is never altered by it.
    // The mapping and the SR-3c warning run whenever a spread plane exists;
    // only the ROM calls inside need a ROM.
    if (grid_2d_active_ && grid_reader_opened_) {
        if (spread_plane)  updateGridSoftSpread(ctx, spread_plane);
        else if (rom_)     rom_->clearSoftForcing();
    }
}


void SurfaceRouter2D::updateRainfallFromGages(SimulationContext& ctx) {
    const auto n_gages = static_cast<std::size_t>(std::max(ctx.n_gages(), 0));
    const std::vector<double>& rates =
        gage_window_rate_.size() == n_gages ? gage_window_rate_ : ctx.gages.rainfall;
    rain_gage_last_.assign(rates.begin(), rates.begin() + static_cast<std::ptrdiff_t>(n_gages));
    gageRatesToCells(ctx, rain_gage_last_, state_.rainfall);
    ++state_.rain_epoch;
}

/**
 * @brief Map native display-unit gage samples linearly into SI cell rainfall samples.
 * @param[in] ctx Prepared gage count and flow-unit system matching interpolation weights.
 * @param[in] rates At least n_gages input samples, ordinarily in/hr (US) or mm/hr (SI).
 * Integrated samples retain the same extra time factor, making this linear helper useful for
 * cumulative depth.
 * @param[out] out Resized n_cells, filled zero for no gages/NONE; otherwise spatial
 * interpolation or uniform mean converted by native rainfall-to-m/s factor. Existing contents
 * replaced.
 * @note Natural/nearest uses ready precomputed weights; unavailable spatial interpolation falls
 * back to mean of all gages. No finite/admissibility checks, forcing application, water/clock
 * mutation. Allocation may throw after resizing; input/output must not alias because output is
 * resized first.
 */
void SurfaceRouter2D::gageRatesToCells(const SimulationContext& ctx,
                                       const std::vector<double>& rates, std::vector<double>& out,
                                       bool authored_view) const {
    const int n_gages = ctx.n_gages();
    // AMR DYNAMIC: the report's rainfall is per authored cell, through the weights built on
    // the authored centroids; the run's own field goes through interp_ on the run cells.
    const bool authored = authored_view && amr_dynamic_;
    const MeshData& msh = authored ? authored_mesh_ : mesh_;
    const RainfallInterpolator& interp = authored ? authored_interp_ : interp_;
    out.resize(static_cast<std::size_t>(msh.n_triangles()));

    if (n_gages <= 0) {
        std::fill(out.begin(), out.end(), 0.0);
        return;
    }

    // Convert every gage's rainfall (user units, in/hr or mm/hr) to the
    // solver's SI m/s. The conversion is linear, so interpolating the converted
    // values is identical to interpolating then converting.
    const double to_ms = (ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)) == 0)
                             ? (0.0254 / 3600.0) // US: in/hr → m/s
                             : (0.001 / 3600.0); // SI: mm/hr → m/s
    std::vector<double> rain_si(static_cast<std::size_t>(n_gages), 0.0);
    for (int g = 0; g < n_gages; ++g)
        rain_si[static_cast<std::size_t>(g)] = rates[static_cast<std::size_t>(g)] * to_ms;

    if (options_.rainfall_mode == RainfallMode::NONE) {
        std::fill(out.begin(), out.end(), 0.0);
    } else if ((options_.rainfall_mode == RainfallMode::NATURAL_NEIGHBOUR ||
                options_.rainfall_mode == RainfallMode::NEAREST_NEIGHBOUR) &&
               interp.ready()) {
        // Natural-neighbour (Laplace) interpolation inside the gage hull, IDW
        // outside — applied as the precomputed per-cell sparse weighted sum.
        interp.apply(rain_si, out);
    } else {
        // SYSTEM mode (or no located gages): uniform = mean of all gages.
        double mean = 0.0;
        for (double r : rain_si)
            mean += r;
        mean /= static_cast<double>(n_gages);
        std::fill(out.begin(), out.end(), mean);
    }

    // [2D_RAINFALL]: the tagged cells take their own gage.
    const TagRain& tagged = authored ? authored_tag_rain_ : tag_rain_;
    for (std::size_t k = 0; k < tagged.cell.size(); ++k)
        out[static_cast<std::size_t>(tagged.cell[k])] =
            rain_si[static_cast<std::size_t>(tagged.gage[k])] * tagged.factor[k];
}

SurfaceRouter2D::TagRain SurfaceRouter2D::resolveTagRain(const SimulationContext& ctx,
                                                         const MeshData& mesh) {
    TagRain out;
    if (ctx.rainfall_2d.empty())
        return out;
    std::unordered_map<std::string, const Rainfall2DRow*> row_of;
    for (const auto& row : ctx.rainfall_2d)
        row_of.emplace(row.tag, &row);
    const int n = std::min(mesh.n_triangles(), static_cast<int>(mesh.tri_tag.size()));
    for (int i = 0; i < n; ++i) {
        const auto it = row_of.find(mesh.tri_tag[static_cast<std::size_t>(i)]);
        if (it == row_of.end())
            continue;
        out.cell.push_back(i);
        out.gage.push_back(it->second->gage);
        out.factor.push_back(it->second->factor);
    }
    return out;
}

/**
 * @param[in] ctx Matching post-monthly-adjustment native gage rainfall vector, extent>=n_gages.
 * @param[in] runoff_start_s Finite nondecreasing elapsed runoff interval start s.
 * @note Integrates previous held rates to this boundary and installs current rates; stores depth
 * at a report instant crossed by the change. Resizes/resets all gage histories when count
 * changes. No water advance or gage cursor mutation; exactly once per accepted runoff rate
 * change and exclusive history access required. Does not reject backwards/nonfinite input;
 * allocation may partially reset.
 */
void SurfaceRouter2D::bookGageRates(const SimulationContext& ctx, double runoff_start_s) {
    const auto n_gages = static_cast<std::size_t>(std::max(ctx.n_gages(), 0));
    if (gage_rate_.size() != n_gages) {
        gage_rate_.assign(n_gages, 0.0);
        gage_cum_.assign(n_gages, 0.0);
        gage_window_depth_.assign(n_gages, 0.0);
        gage_report_depth_.assign(n_gages, 0.0);
        gage_since_ = 0.0;
    }
    const double report_s = ctx.next_report_ms / 1000.0;
    if (gage_since_ <= report_s && runoff_start_s > report_s)
        for (std::size_t g = 0; g < n_gages; ++g)
            gage_report_depth_[g] = gage_cum_[g] + gage_rate_[g] * (report_s - gage_since_);
    for (std::size_t g = 0; g < n_gages; ++g) {
        gage_cum_[g] += gage_rate_[g] * std::max(0.0, runoff_start_s - gage_since_);
        gage_rate_[g] = ctx.gages.rainfall[g];
    }
    gage_since_ = runoff_start_s;
}

/**
 * @param[in] ctx Prepared matching gage/time-series/report-unit configuration.
 * @param[in] report_date Absolute engine DateTime days, not elapsed seconds.
 * @param[out] out Resized per-cell rainfall m/s, mapped by rainfall policy then composed with
 * current per-cell replace/add forcing arrays; previous contents replaced.
 * @note Queries reporting series independently of runoff-held rate history. No canonical
 * water/rain cumulative/clock advance; may allocate and delegates series lookup. Stable
 * model/forcing and exclusive output buffer required; no generic finite/shape repair.
 */
void SurfaceRouter2D::reportRainfall(const SimulationContext& ctx, double report_date,
                                     std::vector<double>& out) const {
    const int n_gages = ctx.n_gages();
    std::vector<double> rates(static_cast<std::size_t>(std::max(n_gages, 0)), 0.0);
    for (int g = 0; g < n_gages; ++g)
        rates[static_cast<std::size_t>(g)] = gage::getReportRainfallFromSeries(ctx, g, report_date);
    gageRatesToCells(ctx, rates, out, /*authored_view=*/true);
    for (std::size_t i = 0; i < out.size() && i < state_.rainfall_forced.size(); ++i) {
        if (state_.rainfall_forced[i] == 1)
            out[i] = state_.rainfall_force_val[i];
        else if (state_.rainfall_forced[i] == 2)
            out[i] += state_.rainfall_force_val[i];
    }
}

/**
 * @brief Test active CPU support for the runtime prescription API route.
 * @return True for an active CPU marcher and either non-FULL_SWE or qualified coupled
 * second-order FULL_SWE with groundwater and no common stage, with no foreign joint owner. This
 * is a capability gate, not full current-boundary validation. No allocation, state change or
 * lifecycle synchronization.
 */
bool SurfaceRouter2D::runtimeCpuAvailable() const noexcept {
    return active_ && dynamic_cast<const ExplicitInertialSolver*>(solver_.get()) &&
           (options_.momentum != Momentum2D::FULL_SWE ||
            (options_.rk2Stages() && subsurface_.active() && !common_stage_ &&
             (!joint_hydraulic_ || standaloneRk2Checkpointing())));
}

/**
 * @brief Mark the compact non-wall boundary index stale and refresh attached CPU boundary work
 * lists.
 * @note No time-series name reset or physics/clock advance. CPU refresh may allocate/throw after
 * the dirty flag is set and can alter pin/layout caches. Call serially after compatible boundary
 * edits; retained work-list views may become invalid.
 */
void SurfaceRouter2D::invalidateBoundaryIndex() {
    bc_nonwall_dirty_ = true;
    if (auto* marcher = dynamic_cast<ExplicitInertialSolver*>(solver_.get()))
        marcher->refreshBoundaries();
}

// ============================================================================
// updateGridSoftSpread (SP2) -- grid /spread -> 2D ROM, two coefficient planes
// ============================================================================
//
// Re-home of SR-4b/SR-3c onto H7's two-plane API. Differences from the pre-port
// block, all deliberate:
//   * Cells are routed to one of two DISJOINT planes by coefficient family:
//     UNIFORM cells -> plane B (2u-1), NORMAL/LOGNORMAL cells -> plane A
//     (probit). The pre-port `sp *= 3.0` pre-scale of UNIFORM cells under a
//     shared NORMAL column is gone; each cell meets its own family's
//     coefficient. The planes sum to the original spread field.
//   * A CV spread is converted with the rainfall actually in force this step
//     (grid /location when forced, otherwise the gages), so a grid that carries
//     no /location plane still yields a nonzero absolute spread. The pre-port
//     block multiplied by the /location value and so produced zero there.
//   * COHERENCE CORR_LEN is not wired (SP3): the grid runs with FULL coherence
//     and a one-time warning says so.
//
void SurfaceRouter2D::updateGridSoftSpread(SimulationContext& ctx,
                                           const float* spread) {
    using uncertainty::DistType;
    using openswmm::GridFamily;
    using openswmm::GridSpreadKind;

    const int      nt   = mesh_.n_triangles();
    const int      nx   = grid_reader_.nx();
    const int      ny   = grid_reader_.ny();
    const uint32_t npix = static_cast<uint32_t>(nx * ny);
    const double to_ms =
        (ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)) == 0)
            ? (0.0254 / 3600.0)   // US: in/hr -> m/s
            : (0.001  / 3600.0);  // SI: mm/hr -> m/s

    // Gather one grid field value for triangle i under the active mapping.
    // Out-of-range pixels contribute zero.
    auto gather = [&](const float* field, int i) -> double {
        if (grid_mapping_ == uncertainty::GridMapping::BILINEAR
            && !grid_bilin_idx_.empty()) {
            const auto base = static_cast<std::size_t>(4 * i);
            double acc = 0.0;
            for (int k = 0; k < 4; ++k) {
                const uint32_t px = grid_bilin_idx_[base + static_cast<std::size_t>(k)];
                if (px < npix)
                    acc += static_cast<double>(grid_bilin_w_[base + static_cast<std::size_t>(k)])
                           * static_cast<double>(field[px]);
            }
            return acc;
        }
        const uint32_t px = grid_px_[static_cast<std::size_t>(i)];
        return (px >= npix) ? 0.0 : static_cast<double>(field[px]);
    };

    const uint8_t*       fcodes = grid_reader_.family_code_now();
    const GridFamily     gf     = grid_reader_.family();
    const GridSpreadKind sk     = grid_reader_.spread_kind();
    const bool           mixed  = (gf == GridFamily::MIXED) && fcodes;

    bool has_a = false, has_b = false, any_normal = false, any_lognormal = false;
    double max_cv_lognormal = 0.0;

    for (int i = 0; i < nt; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double loc_i = state_.rainfall[ui];   // m/s, final for this step

        // SD / HALFRANGE are absolute rates converted like the location field;
        // CV is relative and becomes an absolute rate via the location rate.
        const double sp = (sk == GridSpreadKind::CV)
            ? gather(spread, i) * loc_i
            : gather(spread, i) * to_ms;

        // Family is categorical: take it from the CENTROID pixel even when the
        // value mapping is BILINEAR.
        DistType fam;
        if (mixed) {
            const uint32_t px = grid_px_[ui];
            const uint8_t code = (px < npix) ? fcodes[px] : uint8_t{0};
            fam = (code == 2) ? DistType::UNIFORM
                : (code == 1) ? DistType::LOGNORMAL : DistType::NORMAL;
        } else {
            fam = (gf == GridFamily::UNIFORM)   ? DistType::UNIFORM
                : (gf == GridFamily::LOGNORMAL) ? DistType::LOGNORMAL
                                                : DistType::NORMAL;
        }

        if (fam == DistType::UNIFORM) {
            grid_spread_b_[ui] = sp;
            grid_spread_a_[ui] = 0.0;
            has_b = true;
        } else {
            grid_spread_a_[ui] = sp;
            grid_spread_b_[ui] = 0.0;
            has_a = true;
            if (fam == DistType::LOGNORMAL) {
                any_lognormal = true;
                if (loc_i > 1.0e-30)
                    max_cv_lognormal = std::max(max_cv_lognormal, std::abs(sp / loc_i));
            } else {
                any_normal = true;
            }
        }
    }

    // NORMAL and LOGNORMAL share the probit coefficient, so one plane serves
    // both; the family label only matters for naming.
    const DistType fam_a = (!any_normal && any_lognormal) ? DistType::LOGNORMAL
                                                          : DistType::NORMAL;
    const double* loc_ptr = state_.rainfall.empty() ? nullptr : state_.rainfall.data();

    if (rom_ && grid_soft_corr_len_ > 0.0) {
        // SP3: correlated coherence. Single family by construction (MIXED was
        // refused at init), so exactly one plane is live.
        const double* sp_plane = has_b ? grid_spread_b_.data() : grid_spread_a_.data();
        const DistType fam = has_b ? DistType::UNIFORM : fam_a;
        if (!grid_soft_field_built_) buildGridSoftField(ctx, fam, sp_plane);
        if (grid_soft_reduced_) {
            rom_->setSoftForcingReduced(loc_ptr, sp_plane, fam,
                                        grid_soft_psi_.data(), grid_soft_a_.data(),
                                        grid_soft_basis_.n_modes());
        } else {
            const SpatialUncertaintyField* sf =
                grid_soft_field_.is_spatial() ? &grid_soft_field_ : nullptr;
            rom_->setSoftForcing(loc_ptr, sp_plane, fam, sf);
        }
    } else if (rom_) {
        if (has_a && has_b) {
            // MIXED: both planes, each with its own family.
            rom_->setSoftForcing(loc_ptr, grid_spread_a_.data(), fam_a, nullptr,
                                 grid_spread_b_.data(), DistType::UNIFORM);
        } else if (has_b) {
            // UNIFORM only: plane B is the sole plane, passed as the primary.
            rom_->setSoftForcing(loc_ptr, grid_spread_b_.data(), DistType::UNIFORM);
        } else {
            // NORMAL/LOGNORMAL only: single plane + null second plane, so this
            // is bit-identical to the pre-H7 single-family call.
            rom_->setSoftForcing(loc_ptr, grid_spread_a_.data(), fam_a);
        }
    }

    // SR-3c: warn once when the lognormal delta-linearization is likely weak.
    if (!grid_soft_warned_ && any_lognormal && max_cv_lognormal > 0.5) {
        ctx.warnings.push_back(
            "WARNING: soft rainfall LOGNORMAL delta approximation has CV > 0.5 "
            "(max CV = " + std::to_string(max_cv_lognormal)
            + ") for the active 2D grid source"
            + (mixed ? " (MIXED family)" : "") + ".");
        grid_soft_warned_ = true;
    }
}


// ============================================================================
// buildGridSoftField (SP3) -- SPDE reduced spatial basis for CORR_LEN (2D)
// ============================================================================
//
// Re-home of the pre-port CL-2c block. Once, lazily: the per-member coefficient
// field depends only on c_i, triangle geometry and corr_len. Marks itself
// attempted first so a fallback never retries per step.
//
void SurfaceRouter2D::buildGridSoftField(SimulationContext& ctx,
                                         uncertainty::DistType family,
                                         const double* spread) {
    grid_soft_field_built_ = true;
    grid_soft_field_.clear();
    grid_soft_basis_.clear();
    grid_soft_psi_.clear();
    grid_soft_a_.clear();
    grid_soft_reduced_ = false;
    if (!rom_ || grid_soft_corr_len_ <= 0.0) return;

    const int M  = rom_->n_ensemble;
    const int nt = mesh_.n_triangles();
    if (M < 2 || nt <= 0) return;

    // Populate the ROM's family-selected coefficients first.
    const double* loc_ptr = state_.rainfall.empty() ? nullptr : state_.rainfall.data();
    rom_->setSoftForcing(loc_ptr, spread, family);
    const std::vector<double> coeff = rom_->softCoeff();  // copy
    if (static_cast<int>(coeff.size()) != M) return;

    try {
        grid_soft_basis_.build(mesh_.tri_cx.data(), mesh_.tri_cy.data(), nt,
                               grid_soft_corr_len_);
        grid_soft_basis_.sampleCoefficients(coeff, family,
                                            UINT64_C(0x2d50f7c0de5eed02), grid_soft_a_);
        const int Ks = grid_soft_basis_.n_modes();
        if (Ks < M) {
            grid_soft_basis_.normalizedModes(grid_soft_a_, M, grid_soft_psi_);
            grid_soft_reduced_ = true;
        } else {
            grid_soft_basis_.materializeField(grid_soft_a_, M, grid_soft_field_.values);
            grid_soft_field_.n_members = M;
            grid_soft_field_.n_cells   = nt;
            grid_soft_reduced_ = false;
        }
    } catch (const std::exception& e) {
        grid_soft_field_.clear(); grid_soft_psi_.clear(); grid_soft_a_.clear();
        grid_soft_reduced_ = false;
        if (!grid_soft_corr_warned_) {
            ctx.warnings.push_back(std::string(
                "WARNING: [SOFT_RAINFALL_GRID] COHERENCE CORR_LEN spatial basis could "
                "not be built (") + e.what() + "); falling back to comonotone (FULL).");
            grid_soft_corr_warned_ = true;
        }
    }
}


/**
 * @brief Resolve compact non-wall boundary descriptors at a held elapsed routing sample.
 * @param[in,out] ctx Matching prepared time-series/curve table store; cursor lookup can advance
 * its mutable lookup cursor without changing the underlying series values or engine clock.
 * @param[in] t Finite elapsed sample s, converted from start_date to absolute DateTime days.
 * @note Rebuilds non-wall slot cache when dirty and resolves deferred names once (-2 to table
 * index, missing becomes -1). Coupled groundwater RK2 returns after name/cache work because its
 * marcher owns Euler-time immutable signal lookup. Otherwise updates stage m or flow m3/s/m from
 * table/display scales; rating curves sample lagged surface head in display elevation units.
 * Constants remain held, missing/out-of-range tables retain prior values. No accepted water
 * transfer. Requires consistent boundary/model shapes and exclusive caches/table cursors;
 * allocation/lookup can partially update.
 */
void SurfaceRouter2D::resolveBoundaryValues(SimulationContext& ctx, double t) {
    const int ne = boundary_.size();
    if (ne == 0)
        return;
    ensureHostCells(ISurfaceSolver::kHostHead | ISurfaceSolver::kHostDepth);

    // Compact the non-WALL slots once. A WALL slot resolves to nothing and is
    // ledgered as nothing, but both passes used to switch over all 3*n_tri
    // slots every routing step to find the perimeter-sized handful that are
    // not WALL.
    if (bc_nonwall_dirty_) {
        bc_nonwall_dirty_ = false;
        bc_nonwall_slots_.clear();
        for (int idx = 0; idx < ne; ++idx)
            if (static_cast<BoundaryType>(boundary_.edge_bc_type[idx]) != BoundaryType::WALL)
                bc_nonwall_slots_.push_back(idx);
    }

    // One-shot: resolve deferred timeseries / curve names to table indices.
    // ctx.tables is only populated post-parse, so this can't happen at parse
    // time; -2 = "name pending", -1 = not found (then treated as constant).
    if (!boundary_names_resolved_) {
        boundary_names_resolved_ = true;
        // Only the slots that hold an index are stored, so visit those.
        boundary_.edge_bc_tseries.edit([&](std::size_t idx, int& ts) {
            if (ts == -2)
                ts = ctx.find_timeseries(boundary_.edge_bc_tseries_name[idx]);
        });
        boundary_.edge_bc_flow_tseries.edit([&](std::size_t idx, int& ts) {
            if (ts == -2)
                ts = ctx.find_timeseries(boundary_.edge_bc_flow_tseries_name[idx]);
        });
        boundary_.edge_bc_rating_curve.edit([&](std::size_t idx, int& curve) {
            if (curve == -2)
                curve = ctx.find_curve(boundary_.edge_bc_rating_curve_name[idx]);
        });
    }

    // The coupled RK2 owner evaluates immutable signals at its Euler times.
    if (subsurface_.active() && options_.rk2Stages())
        return;

    // Timeseries tables are keyed in absolute OADate days (PostParseResolver
    // anchors relative series to start_date), but t is ELAPSED SECONDS from
    // simulation start (ctx.current_time). Convert before the lookup — every
    // other tseries consumer (climate, buildup, external inflows) does the
    // same. Querying with raw seconds clamped every lookup to the series'
    // first value (elapsed seconds < OADate days for the first ~12.8 h of a
    // 2026-dated run), so a TS_STAGE/TS_FLOW boundary behaved as a constant.
    const double abs_t = datetime::addSeconds(ctx.options.start_date, t);

    const int n_tables = static_cast<int>(ctx.tables.tables.size());
    for (const int idx : bc_nonwall_slots_) {
        switch (static_cast<BoundaryType>(boundary_.edge_bc_type[idx])) {
        case BoundaryType::SPECIFIED_STAGE: {
            const int ts = boundary_.edge_bc_tseries[idx];
            if (ts >= 0 && ts < n_tables)
                // Series values are authored in project display units
                // ([TIMESERIES] is 1D data); scale onto the SI datum.
                boundary_.edge_bc_head[idx] =
                    bc_stage_ts_scale_ * table_lookup_cursor(ctx.tables.tables[ts], abs_t);
            break; // else constant: edge_bc_head already holds the value
        }
        case BoundaryType::SPECIFIED_FLOW: {
            const int ts = boundary_.edge_bc_flow_tseries[idx];
            if (ts >= 0 && ts < n_tables)
                // Series values are authored in display flow units per
                // metre (like the constant form); scale to m³/s/m.
                boundary_.edge_bc_flow[idx] =
                    bc_flow_scale_ * table_lookup_cursor(ctx.tables.tables[ts], abs_t);
            break;
        }
        case BoundaryType::RATING_CURVE: {
            const int cv = boundary_.edge_bc_rating_curve[idx];
            if (cv >= 0 && cv < n_tables) {
                // Stage = boundary cell water-surface elevation (lagged to
                // start-of-step). The curve is authored in display units
                // on both axes — stage (x) shares the mesh vertical datum
                // (feet for US), discharge (y) is display flow units per
                // metre of edge — so the SI head converts back to display
                // for the query and the result scales to m³/s/m,
                // consistent with SPECIFIED_FLOW.
                const int i = MeshData::slot_cell(idx);
                boundary_.edge_bc_flow[idx] =
                    bc_flow_scale_ *
                    table_lookupEx(ctx.tables.tables[cv], state_.head[i] / bc_stage_ts_scale_);
            }
            break;
        }
        default:
            break; // WALL, NORMAL_FLOW — nothing to resolve per step
        }
    }
}

/**
 * @brief Consume one completed surface batch's accepted receipts into SI water/report ledgers.
 * @param[in,out] ctx Matching mass_balance_2d and current native coupling_volume before queue
 * handoff.
 * @param[in] dt Positive finite accepted batch duration s; exactly once per batch.
 * @note Ascending cell pass updates gross/raw weather rain cumulative, uses snow liquid or
 * accepted RK2 rain receipts for physical rainfall, drains applied infiltration depth m and
 * signed coupling m3, updates subcatchment recharge pending m3 and final surface storage. Reads
 * cumulative evaporation, managed/GW return and runtime source totals; adds only new gross
 * boundary receipts using prior cumulative markers and deduplicates native node exchange water
 * (ft3 converted to m3). Outfalls were already booked at transfer, not replayed. No physics or
 * clock advance, allocation only in node dedupe. Requires prepared extents and exclusive
 * once-only receipt ownership; no rollback/finite validation. Failure after a consumed prefix is
 * not safe to retry as a fresh batch.
 */
void SurfaceRouter2D::accumulateMassBalance(SimulationContext& ctx, double dt) {
    perf::ProcessTimer process_timer(perf::ProcessPhase::surface_massbal);
    auto& mb = ctx.mass_balance_2d;
    int nt = mesh_.n_triangles();

    // Rain / infiltration / storage in ONE pass over the cells.
    // Each term is summed in ascending cell order. Applied evaporation is
    // already accumulated by the solver and needs no cell pass here.
    const bool do_infil = infil_.active() || common_stage_;
    // Under AMR DYNAMIC on a coarse run mesh the infiltration ledgers are per authored cell (A5'
    // D4): the pass keeps each run cell's applied depth and amrBookInfiltration() books it.
    const bool amr_coarse = amr_dynamic_ && !run_.identity;
    const bool track_cum =
        do_infil && !amr_coarse && infil_cum_applied_.size() == static_cast<std::size_t>(nt);
    double rain_vol = 0.0, infil_vol = 0.0, storage = 0.0;
    const bool split_snow = subsurface_.active() && options_.rk2Stages() && state_.snow.active();
    double snow_rain_total = 0;
    const bool route_aq = do_infil && !amr_coarse &&
                          cell_subcatch_.size() == static_cast<std::size_t>(nt) &&
                          !subcatch_recharge_.empty();
    // Under AMR DYNAMIC the coupling ledger is per authored cell (booked through the overlaps
    // below), so it is sized by the authored mesh, not by the run.
    const bool track_coupling =
        coupling_cum_applied_.size() ==
        static_cast<std::size_t>(amr_dynamic_ ? authored_mesh_.n_triangles() : nt);
    const bool track_memory =
        do_infil && !amr_coarse && infil_applied_since_.size() == static_cast<std::size_t>(nt);
    if (track_memory || (amr_coarse && do_infil && !infil_applied_since_.empty()))
        infil_span_since_ += dt;
    if (amr_coarse && do_infil)
        amr_applied_run_.assign(static_cast<std::size_t>(nt), 0.0);
    // Track 3D (2026-11-27): the cells are visited in fixed blocks. Each cell writes only its
    // own rows, so the blocks run in parallel; the four domain totals are formed as block
    // partials summed in cell order, then added in block order, so the result does not depend
    // on the thread count (it differs from the old single running sum in the last bits). The
    // SUBCATCH_AQUIFER share scatters to subcatchments and keeps the blocks on one thread.
    constexpr int kMassBalanceBlock = ISurfaceSolver::kLedgerBlock;
    const int nblocks = (nt + kMassBalanceBlock - 1) / kMassBalanceBlock;
    mb_block_partials_.assign(static_cast<std::size_t>(nblocks) * 4, 0.0);
    double* partials = mb_block_partials_.data();
    // Plan S3: a backend that keeps the applied ledgers on the device folds them there and hands
    // back the infiltration and storage partials of each block; the pass below then forms only
    // the terms that read host arrays (rain, snow, the offered infiltration of the memory).
    ISurfaceSolver::LedgerFold device_fold_request;
    device_fold_request.block_partials = partials;
    device_fold_request.nblocks = nblocks;
    device_fold_request.infiltration = do_infil;
    const bool device_fold = solver_ && solver_->foldLedgers(device_fold_request);
    if (!device_fold)
        ensureHostSurface(ISurfaceSolver::kHostVolume); // the storage term reads every cell
    const int mb_threads = route_aq ? 1 : std::max(1, std::min(options_.num_threads, nblocks));
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(mb_threads) if (mb_threads > 1)
#endif
    for (int b = 0; b < nblocks; ++b) {
        double rain_b = 0.0, infil_b = 0.0, storage_b = 0.0, snow_b = 0.0;
        const int i_end = std::min(nt, (b + 1) * kMassBalanceBlock);
        for (int i = b * kMassBalanceBlock; i < i_end; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const double area = mesh_.tri_area[ui];
            const double weather_area = common_stage_ ? common_stage_->meshWeatherArea(i) : area;
            const double rain_rate =
                common_stage_
                    ? std::max(0.0, state_.runtime_forcings.rate(1, i, state_.rainfall[ui]))
                    : state_.rainfall[ui];
            if (split_snow) {
                rain_cum_[ui] += rain_rate * weather_area * dt;
                snow_b += state_.snow.owns(i) ? state_.snow.ledgers()[ui].liquid : rain_cum_[ui];
            } else if (!state_.rk2_rain_pending.empty()) {
                const double accepted = state_.rk2_rain_pending[ui];
                rain_b += accepted / dt;
                rain_cum_[ui] += accepted;
                state_.rk2_rain_pending[ui] = 0;
            } else {
                rain_b +=
                    (state_.snow.owns(i) ? state_.liquidRainfall(i) : rain_rate) * weather_area;
                if (!amr_dynamic_)
                    rain_cum_[ui] += rain_rate * weather_area * dt;
            }
            // The offered infiltration of the memory reads host arrays only, so it stays here
            // whichever side folds the applied ledgers.
            if (do_infil && track_memory)
                infil_offered_since_[ui] += state_.infil_rate[ui] * dt;
            if (device_fold)
                continue; // the backend consumed the applied ledgers and summed the storage
            if (do_infil) {
                // APPLIED depth (m) the marcher actually removed since the last
                // read — not a re-derivation at the accepted end-of-step depth.
                // Consumed and zeroed here, so this must run exactly once per
                // routing step.
                // A cell that applied nothing adds only zeros below: skip its writes.
                const double applied = state_.infil_applied[ui];
                if (track_memory)
                    infil_applied_since_[ui] += applied;
                if (applied != 0.0) {
                    state_.infil_applied[ui] = 0.0;
                    infil_b += applied * area;
                    if (track_cum)
                        infil_cum_applied_[ui] += applied;
                    if (amr_coarse)
                        amr_applied_run_[ui] = applied;
                    // U3: the SUBCATCH_AQUIFER share is booked to its subcatchment
                    // here, from the same applied depth, so the recharge and the
                    // 2D ledger can never disagree.
                    if (route_aq && cell_subcatch_[ui] >= 0) {
                        const auto us = static_cast<std::size_t>(cell_subcatch_[ui]);
                        if (us < subcatch_recharge_.size()) {
                            subcatch_recharge_[us] += applied * area;
                        }
                    }
                }
            }
            // C1: signed per-cell coupling volume (m³), drained on the SAME
            // once-per-routing-step pass as infil_applied so the two series share
            // a cadence and can be compared. Positive = the cell received from
            // the node; negative = the node abstracted from the cell. Kept
            // per-cell and signed because the domain totals are two unsigned
            // accumulators that cancel a flip-flopping point to nothing.
            if (track_coupling) {
                // Managed returns have their own aquifer ledger, not a 1D spill.
                if (amr_dynamic_) {
                    // Per authored cell. A coupling cell is pinned, so it is one authored cell;
                    // the shares cover a run cell that is not.
                    if (state_.coupling_applied[ui] != 0.0)
                        for (int p = run_.overlaps.offset[ui]; p < run_.overlaps.offset[ui + 1];
                             ++p)
                            coupling_cum_applied_[static_cast<std::size_t>(
                                run_.overlaps.authored[static_cast<std::size_t>(p)])] +=
                                state_.coupling_applied[ui] *
                                run_.overlaps.fraction[static_cast<std::size_t>(p)];
                } else if (!common_stage_)
                    coupling_cum_applied_[ui] += state_.coupling_applied[ui];
                state_.coupling_applied[ui] = 0.0;
            }
            storage_b += state_.volume[ui];
        }
        partials[4 * b] = rain_b;
        if (!device_fold) {
            partials[4 * b + 1] = infil_b;
            partials[4 * b + 2] = storage_b;
        }
        partials[4 * b + 3] = snow_b;
    }
    for (int b = 0; b < nblocks; ++b) {
        rain_vol += partials[4 * b];
        infil_vol += partials[4 * b + 1];
        storage += partials[4 * b + 2];
        snow_rain_total += partials[4 * b + 3];
    }
    if (amr_dynamic_) {
        // rain_cum_ is per authored cell (plan §3.3): each authored cell takes the rate of the
        // run cell holding it over its own area, so the sum is still the ledger's rainfall_in.
        const auto na = static_cast<std::size_t>(authored_mesh_.n_triangles());
        for (std::size_t a = 0; a < na; ++a)
            rain_cum_[a] += state_.rainfall[static_cast<std::size_t>(run_.run_of_authored[a])] *
                            authored_mesh_.tri_area[a] * dt;
    }
    if (amr_coarse && do_infil)
        amrBookInfiltration(dt);

    // Rainfall inflow (m³): rainfall is m/s after forcings are applied.
    if (split_snow)
        mb.rainfall_in = snow_rain_total;
    else if (common_stage_ && !common_stage_->standaloneLocalBed())
        mb.rainfall_in = common_stage_->meshRain();
    else
        mb.rainfall_in += rain_vol * dt;

    // Every solver records applied evaporation after sharing the cell's
    // finite water budget. An end-depth estimate misses dry-out and would
    // also add a second loss to the cumulative total saved in hot starts.
    mb.evap_out = state_.evap_loss_total;

    // Infiltration loss (m³) — plan §5.5.2 site 5 / §5.5.4. Destination is
    // LOST in this release (D-I4), so it is a true exit from the modelled
    // system. Skipped entirely when no [2D_INFILTRATION*] rows resolved.
    //
    // Unlike the rainfall and evaporation terms above, this is NOT re-derived
    // from the accepted end-of-step state: it is the volume the marcher
    // actually removed, summed as it was removed (state_.infil_applied, above).
    // Re-deriving infilSink() at the end-of-step depth and scaling by the full
    // routing dt is only first-order, and it under-books on exactly the cells
    // that matter — a cell that dries mid-step is sunk at the higher
    // early-step rate but re-derived at the ramped end-of-step rate, and the
    // lazy tier integrates a stale depth across an entire sync interval. On the
    // G3 rain-on-grid gate that left 0.0117 m³ of the 3.775 m³ budget
    // unaccounted: storage fell by more than the ledger booked.
    //
    // The per-cell APPLIED cumulative depth (m) comes from the SAME array in
    // the same pass, which is what keeps
    // sum(infil_cum_applied_[i] * tri_area[i]) == mb.infil_out true by
    // construction. Infil2D::cumulative() cannot serve here: it integrates the
    // unramped capacity the kernel offered, which exceeds the applied loss
    // whenever a cell is drying.
    if (do_infil)
        mb.infil_out += infil_vol;
    // U3 (track I-b) / G1-c item 1 (2026-09-19): the aquifer-bound share is a
    // transfer to the 1D groundwater. It is booked to `infil_to_aquifer` when
    // the runoff step DELIVERS it (SWMMEngine, beside gw_infil_2d_recharge),
    // not here when the marcher applied it: the two ledgers then sum the same
    // volumes and cannot disagree by the routing steps that sit between one
    // runoff drain and the next — the one-step lag the U3 gate measured as a
    // 3.6 % shortfall on a 30-minute run. What is booked here is the volume
    // still in flight (applied, not yet delivered), an assignment.
    if (route_aq) {
        double pending = 0.0;
        for (const double v : subcatch_recharge_)
            pending += v;
        mb.infil_aquifer_pending = pending;
    }

    // G1: and the reverse direction. The two-zone kernel books saturation
    // excess into xacc_to_surface and the marcher's cell loop drains it into
    // the surface as a source, so the volume the SURFACE has actually taken
    // is everything the kernel ever handed over, less whatever is still
    // waiting to be picked up. Cumulative, not incremental — led_dunne is
    // itself cumulative — so this is an assignment.
    //
    // Deriving it here rather than accumulating inside fireCellsImpl is what
    // keeps the hot parallel cell loop free of a shared reduction; the sum is
    // one pass over a vector that only exists when an aquifer resolved.
    if (subsurface_.active()) {
        const auto& gws = subsurface_.state();
        double pending = 0.0;
        for (const double v : gws.xacc_to_surface)
            pending += v;
        // Infiltration the top layer refused returns through the same accumulator as the
        // saturation excess, so both ledgers count toward what the surface received.
        mb.aquifer_in =
            common_stage_ ? common_stage_->meshReturn() : gws.led_dunne + gws.led_reject - pending;
    }

    // Coupling and outfall exchange (m³, SI-native, already capped/clamped —
    // exactly what the 2D domain was asked to move). Outfall sign: + = pipe
    // discharge into 2D (source), − = withdrawal, booked per routing step
    // by OutfallExchange. Junction exchange: the marcher booked the batch's per-node
    // total into nodes.coupling_volume (before the queue move) — read it with
    // a per-node dedupe. Sign: + = 2D→1D drain (out of 2D), − = 1D→2D spill.
    mb_seen_nodes_.clear();
    for (std::size_t k = 0; k < coupling_points_.size(); ++k) {
        const auto& cp = coupling_points_[k];
        if (cp.is_outfall) {
            // Already booked with the actual transfer on each 1D step.
            // A batch net would erase genuine direction reversals.
            continue;
        } else {
            if (!mb_seen_nodes_.insert(cp.node_idx).second)
                continue;
            const double vol = ctx.nodes.coupling_volume[static_cast<std::size_t>(cp.node_idx)] *
                               options_.vol_1d_to_2d;
            if (vol > 0.0)
                mb.coupling_2d_to_1d_out += vol;
            else
                mb.coupling_1d_to_2d_in += -vol;
        }
    }

    // Sum gross accepted transfers at their physical booking sites. Opposing
    // edges and reversals inside a batch must never disappear in a net sum.
    double incoming = 0.0, outgoing = 0.0;
    for (const auto& entry : boundary_.receipts) {
        incoming += entry.second.water_in;
        outgoing += entry.second.water_out;
    }
    mb.boundary_in += incoming - prev_boundary_in_;
    mb.boundary_out += outgoing - prev_boundary_out_;
    prev_boundary_in_ = incoming;
    prev_boundary_out_ = outgoing;

    // Latest storage (m³) — overwrite so the value at simulation end is final
    // (summed in the fused pass above, same ascending order as totalVolume()).
    mb.external_in = mb.external_out = 0.0;
    for (const auto& row : state_.runtime_sources.rows) {
        mb.external_in += row.receipt.water_in;
        mb.external_out += row.receipt.water_out;
    }
    mb.final_storage = storage;
}

namespace {
bool sameName(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::toupper(static_cast<unsigned char>(x)) ==
                      std::toupper(static_cast<unsigned char>(y));
           });
}
} // namespace

void SurfaceRouter2D::renameSpecies(const std::string& from, const std::string& to) {
    const auto follow = [&](std::string& name) {
        if (sameName(name, from))
            name = to;
    };
    for (auto& r : surface_quality_.loading_rows)
        follow(r.species);
    for (auto& r : pending_iq_rows_)
        follow(r.species);
    for (auto& r : pending_ibq_rows_)
        follow(r.species);
    for (auto& r : pending_bq_rows_)
        follow(r.species);
    for (auto& r : gw_.sorption)
        follow(r.species);
    for (auto& r : gw_.initial_quality)
        follow(r.species);
    for (auto& r : gw_.boundary_quality)
        follow(r.species);
    for (auto& src : gw_.sources)
        for (auto& t : src.species)
            follow(t.species);
    gw_.invalidateAuthoringIndexes(); // the initial-quality index is keyed by species
    for (auto& name : options_.report_2d_species)
        follow(name);
}

void SurfaceRouter2D::renameLandUse(const std::string& from, const std::string& to) {
    for (auto& r : surface_quality_.coverage_rows)
        for (auto& use : r.uses)
            if (sameName(use.first, from))
                use.first = to;
}

/**
 * @brief Construct the time integrator when there is none, then initialize it on mesh_ and
 * state_: the pins of the outfall and lid cells, the host reader cells and the ledger
 * bindings. initialize() calls it once; an AMR DYNAMIC adapt resets solver_ and calls it
 * again on the new run mesh, so the backend messages are issued only the first time.
 */
void SurfaceRouter2D::attachSolver(SimulationContext& ctx) {
    const bool porous_heat_requested =
        ctx.options.heat_transport && options_.groundwater != 0 && !aquifer_cfg_.empty() &&
        gw_.options.thermal_model == "POROUS_EQUILIBRIUM" && gw_.options.transport_temperature;
    const bool gw_wanted =
        options_.groundwater < 0 ? !aquifer_cfg_.empty() : options_.groundwater > 0;
    const bool groundwater_requested = gw_wanted && !aquifer_cfg_.empty();
    const bool announce = !solver_announced_;
    solver_announced_ = true;
    if (!solver_) {
        // What this model needs of a plugin solver. Anything the Kokkos
        // marcher lacks (SurfaceCapabilities.hpp) runs on the CPU marcher,
        // loudly, rather than silently losing a process or a transport row.
        // The condition initializeMeshHeat() enables surface heat exchange on.
        const bool surface_heat_requested =
            options_.coupled_heat && ctx.options.heat_transport && state_.transport.temp_row >= 0;
        // AMR DYNAMIC (A5'): the transfer carries the water, the momentum and the species
        // mass; the temperature row, surface heat and 2D groundwater stay outside it.
        if (amr_dynamic_ &&
            (state_.transport.temp_row >= 0 || surface_heat_requested || groundwater_requested ||
             porous_heat_requested || (options_.coupled_heat && ctx.options.heat_transport)))
            throw std::runtime_error("[2D_OPTIONS] AMR DYNAMIC does not run with the overland "
                                     "temperature row, surface heat or 2D groundwater in this "
                                     "release.");
        const std::uint64_t required =
            requiredSurfaceCapabilities(options_, mesh_.n_quads() != 0, state_.transport.active(),
                                        groundwater_requested, porous_heat_requested,
                                        surface_heat_requested) |
            (ctx.coupled_lid_nodes.empty() ? 0 : OPENSWMM_GPU_CAP_SEALED_LIDS);
        std::vector<std::string> plugin_notes;
        solver_ = makeSurfaceSolver(options_, &backend_name_, mesh_.n_triangles(), required,
                                    &plugin_notes);
        // A plugin the search found but could not use was visible on stderr only;
        // a GUI user saw the run go to the next candidate without a word.
        for (const auto& note : plugin_notes)
            if (announce)
                thread_warnings_.emplace_back("2D solver: " + note + "; " + backend_name_ +
                                              " used");
        // Say which solver this run is on. Rides the advisory-warning path
        // (code 0) with the thread notices, so it reaches the .rpt and the
        // GUI's warning callback — the backend choice used to be visible on
        // stderr only, and not at all when AUTO refused the plugin.
        const char* closure = options_.momentum == Momentum2D::FULL_SWE         ? "FULL_SWE"
                              : options_.momentum == Momentum2D::DIFFUSIVE_WAVE ? "DIFFUSIVE_WAVE"
                                                                                : "LOCAL_INERTIAL";
        const std::uint64_t lacking = required & ~kKokkosSurfaceCapabilities;
        const std::string reason =
            !lacking ? std::string()
            : porous_heat_requested && !state_.transport.active()
                ? std::string(" — porous-ground heat requires the CPU marcher")
            : groundwater_requested ? std::string(" — 2D groundwater requires the CPU marcher")
                                    : " — the GPU/Kokkos plugin does not implement " +
                                          surfaceCapabilityNames(lacking) + "; CPU marcher used";
        char buf[640];
        std::snprintf(buf, sizeof buf,
                      "2D solver: %s; MOMENTUM_EQUATION %s; LTS_TIERS %d; %d cells "
                      "(%d quads)%s",
                      backend_name_.c_str(), closure, options_.lts_tiers, mesh_.n_triangles(),
                      mesh_.n_quads(), reason.c_str());
        if (announce)
            thread_warnings_.emplace_back(buf);
        if (announce && options_.momentumPhysics()) {
            std::snprintf(
                buf, sizeof buf,
                "2D optional momentum: f=%.17g s^-1; turbulence=%s; Cs=%.17g; mixing-length c=%.17g; "
                "background nu=%.17g m2/s; interior eddy-viscosity stress; selected quadratic wall traction; "
                "accepted cell velocities.",
                options_.coriolisParameter(), turbulenceName(options_.turbulence),
                options_.smagorinsky_cs, options_.mixing_length_coefficient,
                options_.eddy_viscosity_background);
            thread_warnings_.emplace_back(buf);
        }
    }
    options_.water_heat_capacity =
        ctx.options.heat_transport && ((options_.coupled_heat && state_.transport.temp_row >= 0) ||
                                       (options_.groundwater != 0 && !aquifer_cfg_.empty() &&
                                        gw_.options.thermal_model == "POROUS_EQUILIBRIUM" &&
                                        gw_.options.transport_temperature))
            ? ctx.options.water_density * ctx.options.water_specific_heat
            : runtimeWaterHeatCapacity;
    if (!(options_.water_heat_capacity > 0) || !std::isfinite(options_.water_heat_capacity))
        throw std::runtime_error(
            "[2D heat] Water density and specific heat must give a finite positive capacity.");
    solver_->initialize(mesh_, state_, options_);
    // Outfall transfers land in these cells between advances; every backend
    // keeps them active on tier zero. The GPU backend used to miss the pins,
    // which put Bellinge's outfall and drain flows percent apart from the CPU.
    {
        std::vector<int> cells;
        for (const auto& cp : coupling_points_) {
            if (!cp.is_outfall)
                continue;
            if (cp.vertex_idx < 0)
                cells.push_back(cp.cell_idx);
            else
                for (int p = mesh_.vert_stencil_ptr[cp.vertex_idx];
                     p < mesh_.vert_stencil_ptr[cp.vertex_idx + 1]; ++p)
                    cells.push_back(mesh_.vert_stencil_idx[p]);
        }
        // So do the ponds of capped lids (applyLidReleases).
        cells.insert(cells.end(), lid_release_cell_.begin(), lid_release_cell_.end());
        solver_->pinExternalSourceCells(cells);
        // Plan S4: the cells host readers touch between windows (the sparse gather of section
        // 6.5): every coupling point's cell or vertex stencil, the outfall cells above included.
        std::vector<int> readers = cells;
        for (const auto& cp : coupling_points_) {
            if (cp.vertex_idx < 0)
                readers.push_back(cp.cell_idx);
            else
                for (int p = mesh_.vert_stencil_ptr[cp.vertex_idx];
                     p < mesh_.vert_stencil_ptr[cp.vertex_idx + 1]; ++p)
                    readers.push_back(mesh_.vert_stencil_idx[p]);
        }
        solver_->registerHostCells(readers);
    }
    // Plan S3: a backend that keeps the ledgers on the device mirrors these vectors from here on
    // and folds the applied ledgers into them at every mass-balance read. The vectors are
    // members, so binding them before they are sized is sound.
    ISurfaceSolver::LedgerBindings ledgers;
    ledgers.infil_cumulative = &infil_cum_applied_;
    ledgers.infil_applied_since = &infil_applied_since_;
    ledgers.coupling_cumulative = &coupling_cum_applied_;
    ledgers.subcatch_recharge = &subcatch_recharge_;
    ledgers.cell_subcatch = &cell_subcatch_;
    solver_->bindLedgers(ledgers);
}

/**
 * @brief Build the coupling points on the current mesh_ and resolve them: the COUPLING_CD
 * default, the map rows of nodes that do not couple (dropped), each junction's exchange
 * structure, an outfall's SPREAD and TAILWATER_RELAX, and the COUPLING_AREA AUTO exchange area.
 * initialize() calls it once with the warnings; an AMR DYNAMIC adapt calls it again on the new
 * run mesh without them, so the points an adapt rebuilds carry the same resolved values.
 */
void SurfaceRouter2D::resolveCouplingPoints(SimulationContext& ctx, bool announce) {
    const std::size_t n_warnings = ctx.warnings.size();
    const double mesh_to_si =
        ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)) == 0 ? ucf::FT_TO_M : 1.0;

    // Build coupling point descriptors. A point whose map row did not author
    // a CD takes [2D_OPTIONS] COUPLING_CD (resolved here, after every input
    // section and API edit has landed, so section order does not matter).
    // COUPLING_CD <= 0 would shut every such row; until the option was
    // applied those rows ran at 0.65 (and the GUI could write a 0), so a
    // non-positive value keeps 0.65 with a warning.
    coupling_points_ = buildCouplingPoints(mesh_, ctx);
    const double cd_default = options_.coupling_cd > 0.0 ? options_.coupling_cd : 0.65;
    std::size_t cd_fallbacks = 0;
    for (auto& cp : coupling_points_)
        if (!cp.cd_authored) {
            cp.cd = cd_default;
            ++cd_fallbacks;
        }
    if (!(options_.coupling_cd > 0.0) && cd_fallbacks > 0) {
        char buf[200];
        std::snprintf(buf, sizeof(buf),
                      "2D_OPTIONS COUPLING_CD %g is not a discharge coefficient; "
                      "%zu coupling point(s) without a CD use 0.65.",
                      options_.coupling_cd, cd_fallbacks);
        ctx.warnings.push_back(buf);
    }

    // [2D_NODE_COUPLING]: a node's coupling type decides whether its map rows
    // couple at all. Rows are checked against the node class here (a node's
    // type can change after the row was read), map rows naming a NONE node
    // are dropped with one warning, and a node AUTHORED as coupleable that no
    // map row names is reported — a stale mapping — without failing the run.
    {
        const auto& rows = ctx.node_coupling_2d;
        std::vector<int> row_of_node(static_cast<std::size_t>(ctx.n_nodes()), -1);
        for (int r = 0; r < rows.count(); ++r) {
            const int n = rows.node[static_cast<std::size_t>(r)];
            const auto why =
                nodecoupling2d::checkType(ctx, n, rows.type[static_cast<std::size_t>(r)]);
            if (!why.empty())
                throw std::runtime_error("[2D_NODE_COUPLING] node '" + ctx.node_names.name_of(n) +
                                         "': " + why);
            row_of_node[static_cast<std::size_t>(n)] = r;
        }
        auto type_of = [&](int n) {
            const int r = row_of_node[static_cast<std::size_t>(n)];
            return r >= 0 ? rows.type[static_cast<std::size_t>(r)]
                          : nodecoupling2d::defaultType(ctx, n);
        };
        auto first_names = [&](const std::vector<int>& nodes) {
            std::string s;
            for (std::size_t i = 0; i < nodes.size() && i < 8; ++i)
                s += (i ? ", " : "") + ctx.node_names.name_of(nodes[i]);
            return nodes.size() > 8 ? s + ", ..." : s;
        };

        std::vector<int> ignored;
        std::vector<std::uint8_t> mapped(static_cast<std::size_t>(ctx.n_nodes()), 0);
        coupling_points_.erase(
            std::remove_if(coupling_points_.begin(), coupling_points_.end(),
                           [&](const CouplingPoint& cp) {
                               if (type_of(cp.node_idx) != NodeCoupling2DType::NONE) {
                                   mapped[static_cast<std::size_t>(cp.node_idx)] = 1;
                                   return false;
                               }
                               if (std::find(ignored.begin(), ignored.end(), cp.node_idx) ==
                                   ignored.end())
                                   ignored.push_back(cp.node_idx);
                               return true;
                           }),
            coupling_points_.end());
        if (!ignored.empty())
            ctx.warnings.push_back(
                "WARNING: 2D map rows ignored for " + std::to_string(ignored.size()) +
                " node(s) that are not coupleable ([2D_NODE_COUPLING] type NONE, "
                "explicit or the inlet/virtual-junction default): " +
                first_names(ignored));

        std::vector<int> unmapped;
        for (int r = 0; r < rows.count(); ++r) {
            const int n = rows.node[static_cast<std::size_t>(r)];
            if (rows.type[static_cast<std::size_t>(r)] != NodeCoupling2DType::NONE &&
                !mapped[static_cast<std::size_t>(n)])
                unmapped.push_back(n);
        }
        if (!unmapped.empty())
            ctx.warnings.push_back("WARNING: " + std::to_string(unmapped.size()) +
                                   " node(s) authored as coupleable in [2D_NODE_COUPLING] have no "
                                   "[2D_VERTEX_NODE_MAP] / [2D_TRIANGLE_NODE_MAP] row and do not "
                                   "couple: " +
                                   first_names(unmapped));

        // Exchange law, structure and coefficients of every junction point
        // (the ORIFICE law keeps its map-row cd/area and returns early); an
        // outfall's SPREAD (project length → m) and TAILWATER_RELAX (s).
        for (auto& cp : coupling_points_) {
            const int row = row_of_node[static_cast<std::size_t>(cp.node_idx)];
            if (cp.is_outfall) {
                if (row < 0)
                    continue;
                const auto& p = rows.params[static_cast<std::size_t>(row)];
                const double spread = p[static_cast<std::size_t>(NodeCoupling2DKey::SPREAD)];
                const double relax =
                    p[static_cast<std::size_t>(NodeCoupling2DKey::TAILWATER_RELAX)];
                if (spread > 0.0)
                    cp.spread = spread * mesh_to_si;
                if (relax > 0.0)
                    cp.tw_relax = relax;
                continue;
            }
            resolveExchangeStructure(cp, mesh_, ctx, options_, row, type_of(cp.node_idx),
                                     mesh_to_si);
        }
    }

    // An outfall with no incident hydraulic link cannot exchange through the
    // network, but it can still be fed: a subcatchment whose outlet it is, an
    // [INFLOWS] or [DWF] row, RDII, groundwater, an LID drain or an API lateral
    // inflow. Such an outfall couples one way (plan
    // LINKLESS_OUTFALL_2D_DISCHARGE_2026-12-21): its net inflow discharges onto
    // its mapped cells, while the surface is not its tailwater and cannot drain
    // into it (no link could carry the water). Mark it, without rewriting input.
    std::vector<unsigned char> has_link(static_cast<std::size_t>(ctx.n_nodes()), 0);
    for (int j = 0; j < ctx.n_links(); ++j) {
        if (ctx.links.node1[j] >= 0)
            has_link[ctx.links.node1[j]] = 1;
        if (ctx.links.node2[j] >= 0)
            has_link[ctx.links.node2[j]] = 1;
    }
    std::unordered_set<int> warned_outfalls;
    for (auto& cp : coupling_points_) {
        if (!cp.is_outfall || has_link[cp.node_idx])
            continue;
        cp.discharge_only = true;
        if (warned_outfalls.insert(cp.node_idx).second)
            ctx.warnings.push_back(
                "WARNING: outfall '" + ctx.node_names.name_of(cp.node_idx) +
                "' has no incident hydraulic link; its 2D coupling is one-way: the node's "
                "inflow discharges onto its mapped cells, the surface is not its tailwater "
                "and cannot drain into it.");
    }

    // COUPLING_AREA AUTO: derive the exchange area from the largest
    // connected conduit. Applies to EVERY junction point — the option
    // is the escape hatch for files that baked in a constant default
    // (GUI mappers wrote 2.0 m², 10–300× above the pipes on real
    // models, driving the fill-and-spill churn the warning below
    // describes), and those tokens are indistinguishable from intent.
    // Authored values govern whenever AUTO is not requested.
    // WEIR_ORIFICE points size from their structure instead.
    const std::vector<double> a_pipe_max_m2 = largestConduitAreaM2(ctx, options_);
    for (auto& cp : coupling_points_) {
        if (cp.is_outfall)
            continue;
        const double a_pipe_max = a_pipe_max_m2[static_cast<std::size_t>(cp.node_idx)];
        if (options_.coupling_area_auto && a_pipe_max > 0.0 &&
            cp.law == static_cast<int8_t>(CouplingLaw2D::ORIFICE))
            cp.area = std::clamp(1.25 * a_pipe_max, 0.05, 2.0);
    }
    if (!announce)
        ctx.warnings.resize(n_warnings); // said once, at initialize()
}

/**
 * @brief The node side of the coupling on the current mesh_ and coupling_points_: the
 * above-rim pond mode of the coupled junctions, the live in-marcher exchange points (one cell
 * each), the COUPLING_HEAD sampling cells, and the cells a capped lid's pond lands on.
 * initialize() calls it once with the warnings; an AMR DYNAMIC adapt calls it again on the
 * new run mesh without them. Everything it writes is rebuilt from scratch, so a repeated call
 * is sound; ctx.nodes.ponded_area, which the footprint pass above it accumulates, is not
 * touched here.
 */
void SurfaceRouter2D::buildNodeCoupling(SimulationContext& ctx, bool announce) {
    const double area_2d_to_1d = options_.len_2d_to_1d * options_.len_2d_to_1d;
    ctx.coupled_pond_area.clear();
    ctx.coupled_pond_band.clear();
    pond_track_ptr_.clear();
    pond_track_cell_.clear();
    pond_track_share_.clear();
    pond_chamber_ft2_.clear();
    {
        const auto mode = options_.coupling_pond_mode;
        const double band_m = options_.coupling_rim_band >= 0.0
                                  ? options_.coupling_rim_band
                                  : (mode == CouplingPondMode2D::FOOTPRINT ? 0.0 : 0.05);
        const bool configured = mode != CouplingPondMode2D::FOOTPRINT || band_m > 0.0;
        if (configured && ctx.options.routing_model != RoutingModel::DYNWAVE) {
            if (announce)
                ctx.warnings.push_back(
                    "WARNING: COUPLING_POND_MODE / COUPLING_RIM_BAND apply to dynamic "
                    "wave routing; coupled junctions keep the footprint step.");
        } else if (configured) {
            const auto n = static_cast<std::size_t>(ctx.n_nodes());
            std::vector<double> chamber_m2(n, 0.0);
            for (const auto& cp : coupling_points_)
                if (!cp.is_outfall) {
                    auto& c = chamber_m2[static_cast<std::size_t>(cp.node_idx)];
                    c = std::max(c, cp.chamber_area);
                }
            ctx.coupled_pond_area.assign(n, 0.0);
            ctx.coupled_pond_band.assign(n, band_m * options_.len_2d_to_1d);
            pond_chamber_ft2_.assign(n, 0.0);
            for (std::size_t i = 0; i < n; ++i) {
                if (!ctx.coupled_node[i])
                    continue;
                const double chamber =
                    chamber_m2[i] > 0.0 ? chamber_m2[i] * area_2d_to_1d : ctx.nodes.ponded_area[i];
                pond_chamber_ft2_[i] = chamber;
                ctx.coupled_pond_area[i] =
                    (mode == CouplingPondMode2D::FOOTPRINT) ? ctx.nodes.ponded_area[i] : chamber;
            }
            if (mode == CouplingPondMode2D::TRACKING) {
                // Each coupled node tracks the median-dual share of the cells
                // around its coupling points (the footprint, cell by cell).
                std::vector<std::vector<std::pair<int, double>>> cells(n);
                for (const auto& cp : coupling_points_) {
                    if (cp.is_outfall)
                        continue;
                    auto& list = cells[static_cast<std::size_t>(cp.node_idx)];
                    if (cp.vertex_idx >= 0) {
                        for (int k = mesh_.vert_stencil_ptr[cp.vertex_idx];
                             k < mesh_.vert_stencil_ptr[cp.vertex_idx + 1]; ++k) {
                            const int c = mesh_.vert_stencil_idx[k];
                            list.emplace_back(c, mesh_.tri_area[c] / mesh_.cell_vertex_count(c));
                        }
                    } else {
                        list.emplace_back(cp.cell_idx, mesh_.tri_area[cp.cell_idx]);
                    }
                }
                pond_track_ptr_.assign(n + 1, 0);
                for (std::size_t i = 0; i < n; ++i) {
                    for (const auto& [c, share] : cells[i]) {
                        pond_track_cell_.push_back(c);
                        pond_track_share_.push_back(share);
                    }
                    pond_track_ptr_[i + 1] = static_cast<int>(pond_track_cell_.size());
                }
            }
        }
    }

    // Live in-marcher exchange points: the marcher evaluates the orifice law
    // per 2D substep against live surface heads, so every non-outfall coupling
    // point becomes a SINGLE-CELL point (the lowest-bed incident cell, where
    // water pools — the wet/dry ramp then reflects the real pond, not an
    // incidentally-dry neighbour). Copied AFTER the COUPLING_AREA AUTO pass
    // above so the live exchange sees the derived areas, and published on the
    // state BEFORE solver_->initialize(). Outfall coupling stays on the
    // batch-accumulated injection path.
    {
        node_coupling_points_.clear();
        coupling_head_cells_.clear();
        // COUPLING_HEAD sampling cells. VERTEX: the cells around the mapped
        // vertex. STENCIL_WET_MEAN: the cells whose centroid lies within
        // max(structure diameter, cell size) of the point (a manhole-area
        // average), gathered outward from the point's own cells.
        std::vector<char> seen(static_cast<std::size_t>(mesh_.n_cells()), 0);
        auto add_head_cells = [&](const CouplingPoint& cp, int cell) {
            std::vector<int> start;
            if (cp.vertex_idx >= 0)
                for (int k = mesh_.vert_stencil_ptr[cp.vertex_idx];
                     k < mesh_.vert_stencil_ptr[cp.vertex_idx + 1]; ++k)
                    start.push_back(mesh_.vert_stencil_idx[k]);
            else
                start.push_back(cell);
            if (options_.coupling_head == CouplingHead2D::VERTEX) {
                if (cp.vertex_idx >= 0)
                    coupling_head_cells_.insert(coupling_head_cells_.end(), start.begin(),
                                                start.end());
                return;
            }
            const double cx = cp.vertex_idx >= 0 ? mesh_.vx[cp.vertex_idx] : mesh_.tri_cx[cell];
            const double cy = cp.vertex_idx >= 0 ? mesh_.vy[cp.vertex_idx] : mesh_.tri_cy[cell];
            const double d_struct = cp.law == static_cast<int8_t>(CouplingLaw2D::WEIR_ORIFICE)
                                        ? cp.geo.l_weir / constants::PI_EXACT
                                        : 2.0 * std::sqrt(cp.area / constants::PI_EXACT);
            const double r = std::max(d_struct, std::sqrt(mesh_.tri_area[cell]));
            constexpr std::size_t kMaxCells = 256;
            std::vector<int> queue = start, marked = start;
            for (int c : start)
                seen[static_cast<std::size_t>(c)] = 1;
            for (std::size_t q = 0; q < queue.size() && q < kMaxCells; ++q) {
                const int c = queue[q];
                for (int k = 0; k < mesh_.cell_vertex_count(c); ++k) {
                    const int nb = mesh_.cell_neighbour(c, k);
                    if (nb < 0 || seen[static_cast<std::size_t>(nb)])
                        continue;
                    seen[static_cast<std::size_t>(nb)] = 1;
                    marked.push_back(nb);
                    const double dx = mesh_.tri_cx[nb] - cx, dy = mesh_.tri_cy[nb] - cy;
                    if (dx * dx + dy * dy <= r * r)
                        queue.push_back(nb);
                }
            }
            for (int c : marked)
                seen[static_cast<std::size_t>(c)] = 0;
            if (queue.size() > kMaxCells)
                queue.resize(kMaxCells);
            coupling_head_cells_.insert(coupling_head_cells_.end(), queue.begin(), queue.end());
        };
        for (auto& cp : coupling_points_) {
            if (cp.is_outfall) {
                // An outfall's tailwater samples the same way (plan §6 O3). A
                // discharge-only outfall has no tailwater to sample.
                if (!cp.discharge_only && options_.coupling_head != CouplingHead2D::CELL) {
                    cp.head_begin = static_cast<int>(coupling_head_cells_.size());
                    add_head_cells(cp, cp.cell_idx);
                    cp.head_end = static_cast<int>(coupling_head_cells_.size());
                }
                continue;
            }
            CouplingPoint sc = cp;
            if (options_.coupling_head != CouplingHead2D::CELL) {
                sc.head_begin = static_cast<int>(coupling_head_cells_.size());
                add_head_cells(cp, cp.cell_idx);
                sc.head_end = static_cast<int>(coupling_head_cells_.size());
            }
            if (cp.vertex_idx >= 0) {
                const int v = cp.vertex_idx;
                const int s = mesh_.vert_stencil_ptr[v];
                const int e = mesh_.vert_stencil_ptr[v + 1];
                int lo = cp.cell_idx;
                double zlo = (lo >= 0) ? mesh_.tri_cz[lo] : 1.0e300;
                for (int k = s; k < e; ++k) {
                    const int t = mesh_.vert_stencil_idx[k];
                    if (mesh_.tri_cz[t] < zlo) {
                        zlo = mesh_.tri_cz[t];
                        lo = t;
                    }
                }
                sc.cell_idx = lo;
                sc.vertex_idx = -1;
            }
            node_coupling_points_.push_back(sc);
        }
        state_.coupling_head_cells = coupling_head_cells_.empty() ? nullptr : &coupling_head_cells_;
        if (!node_coupling_points_.empty()) {
            state_.node_coupling = &node_coupling_points_;
            state_.nodes_1d = &ctx.nodes;
            state_.node_pond_base = (ctx.options.routing_model == RoutingModel::DYNWAVE)
                                        ? &ctx.nodes.rpt_full_volume
                                        : &ctx.nodes.full_volume;
            state_.node_spill_volume = nullptr;
            if (ctx.options.routing_model == RoutingModel::DYNWAVE) {
                node_spill_volume_.assign(static_cast<std::size_t>(ctx.n_nodes()), 0.0);
                state_.node_spill_volume = &node_spill_volume_;
            }
        }
    }
    auto& lid_nodes = ctx.coupled_lid_nodes;
    std::sort(lid_nodes.begin(), lid_nodes.end());
    state_.node_lid_sealed = lid_nodes.empty() ? nullptr : &ctx.coupled_lid_sealed;
    // The cells a capped lid's pond lands on: its node's coupling cells, for every lid that
    // can be capped (a finite blowout duration). Pinned with the outfall cells below.
    lid_release_node_.clear();
    lid_release_ptr_.assign(1, 0);
    lid_release_cell_.clear();
    for (const int n : lid_nodes) {
        if (!(ctx.coupled_blowout_duration[static_cast<std::size_t>(n)] > 0.0))
            continue;
        const auto begin = lid_release_cell_.size();
        for (const auto& cp : node_coupling_points_)
            if (cp.node_idx == n && cp.cell_idx >= 0 &&
                std::find(lid_release_cell_.begin() + static_cast<std::ptrdiff_t>(begin),
                          lid_release_cell_.end(), cp.cell_idx) == lid_release_cell_.end())
                lid_release_cell_.push_back(cp.cell_idx);
        if (lid_release_cell_.size() == begin)
            continue;
        lid_release_node_.push_back(n);
        lid_release_ptr_.push_back(static_cast<int>(lid_release_cell_.size()));
    }
    lid_node_names_.clear();
    for (const int n : lid_nodes)
        lid_node_names_.push_back(ctx.node_names.name_of(n));
    if (announce && !lid_nodes.empty()) {
        std::string names;
        for (std::size_t k = 0; k < lid_nodes.size() && k < 5; ++k)
            names += (k ? ", " : "") + ctx.node_names.name_of(lid_nodes[k]);
        if (lid_nodes.size() > 5)
            names += ", ...";
        ctx.warnings.push_back(
            "NOTE: " + std::to_string(lid_nodes.size()) +
            " 2D-coupled node(s) have SurDepth > 0 and start with a sealed lid (" + names +
            "): no ponding or exchange with the mesh until the head reaches rim + SurDepth; "
            "then the lid blows out and the node ponds and exchanges at the rim for its "
            "BLOWOUT_DURATION (COUPLING_BLOWOUT_DURATION by default), after which it is "
            "capped again.");
    }
}

// ---------------------------------------------------------------------------------------------
// AMR DYNAMIC (plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md §3.2–3.3, §4; A3')
// ---------------------------------------------------------------------------------------------

/**
 * @brief Attach the [2D_REFINEMENT] forest to the authored mesh and start on the identity run
 * mesh. Called from initialize() after every authored column, row and boundary slot has
 * landed and before the water is seeded; mesh_ stays the authored mesh until the first adapt.
 */
void SurfaceRouter2D::amrAttach(SimulationContext& ctx, double mesh_to_si) {
    forest_ = std::make_unique<RefinementForest>(attachForest(mesh_));
    authored_mesh_ = mesh_;
    pinned_authored_ = pinnedAuthoredCells(authored_mesh_, &boundary_, {});
    authored_run_ = buildRunMesh(*forest_, authored_mesh_, pinned_authored_);
    if (!authored_run_.identity)
        throw std::logic_error("AMR DYNAMIC: the attached forest's run mesh is not the authored "
                               "mesh");
    run_ = authored_run_;
    amr_dynamic_ = true;
    amrRefreshLevels();
    amr_streak_.assign(static_cast<std::size_t>(forest_->nodeCount()), 0);
    amr_gage_to_si_ = mesh_to_si;
    authored_interp_ = interp_;
    authored_tag_rain_ = tag_rain_;
    published_ = state_;
    published_stale_ = true;
    const int n = mesh_.n_cells();
    amr_stats_.cells_min = amr_stats_.cells_max = amr_stats_.cells_now = n;
    if (const char* force = std::getenv("OPENSWMM_2D_AMR_FORCE")) {
        amr_force_alternate_ = std::strcmp(force, "ALTERNATE") == 0;
        amr_force_coarsen_ = std::strcmp(force, "COARSEN") == 0;
    }
    std::size_t pinned = 0;
    for (const auto p : pinned_authored_)
        pinned += p;
    char buf[400];
    std::snprintf(buf, sizeof buf,
                  "[2D_OPTIONS] AMR DYNAMIC: %d authored cells, %d tree nodes, %zu pinned "
                  "cells; AMR_TERRAIN_TOL %g m, AMR_TERRAIN_RATIO %g, AMR_SURFACE_TOL %g m, "
                  "AMR_INTERVAL %d, AMR_MIN_LEVEL %d%s",
                  n, forest_->nodeCount(), pinned, options_.amr_terrain_tol,
                  options_.amr_terrain_ratio, options_.amr_surface_tol, options_.amr_interval,
                  options_.amr_min_level,
                  amr_force_alternate_ ? "; OPENSWMM_2D_AMR_FORCE=ALTERNATE"
                  : amr_force_coarsen_ ? "; OPENSWMM_2D_AMR_FORCE=COARSEN"
                                       : "");
    ctx.warnings.push_back(buf);
}

void SurfaceRouter2D::amrRefreshLevels() {
    const auto na = static_cast<std::size_t>(authored_mesh_.n_triangles());
    amr_level_authored_.resize(na);
    for (std::size_t a = 0; a < na; ++a)
        amr_level_authored_[a] = run_.level[static_cast<std::size_t>(run_.run_of_authored[a])];
}

int SurfaceRouter2D::authoredOfRunCell(int run_cell) const noexcept {
    if (run_cell < 0 || static_cast<std::size_t>(run_cell) + 1 >= run_.overlaps.offset.size())
        return -1;
    const int b = run_.overlaps.offset[static_cast<std::size_t>(run_cell)];
    const int e = run_.overlaps.offset[static_cast<std::size_t>(run_cell) + 1];
    return e - b == 1 ? run_.overlaps.authored[static_cast<std::size_t>(b)] : -1;
}

/**
 * @brief Publish the run state onto the authored mesh (plan §3.3), when a batch or an adapt
 * left the publication stale. On the identity run mesh the fields are copied; otherwise they
 * are transferred to the authored cells (volumes exact; η from each authored cell's closure)
 * and the vertex and gradient fields are reconstructed on the authored mesh. The published
 * statistics, pointers and scalars are left as they are. noexcept for the const readers: a
 * failure is recorded and raised by the next batch.
 */
void SurfaceRouter2D::publishIfStale() const noexcept {
    if (!amr_dynamic_ || !published_stale_)
        return;
    published_stale_ = false;
    try {
        if (run_.identity) {
            assignTransferredFields(published_, state_);
            return;
        }
        MomentumFields none, out;
        transferRunState(*forest_, run_, state_, none, authored_run_, publish_scratch_, out,
                         options_);
        assignTransferredFields(published_, publish_scratch_);
        if (!amr_infil_rate_.empty())
            published_.infil_rate = amr_infil_rate_; // A5' D4: the authored cells' own rates
        reconstructVertexHeads(authored_mesh_, published_, options_.num_threads);
        refreshOutputGradients(authored_mesh_, published_, options_);
        reconstructVertexRenderDepths(authored_mesh_, published_, options_.dry_depth,
                                      options_.num_threads, publish_eta_);
    } catch (const std::exception& e) {
        amr_publish_error_ = e.what();
    }
}

/**
 * @brief A5' D4: the run cells' held infiltration rates from the authored cells' rates: each run
 * cell takes the area-weighted sum over the authored area it holds, so it offers what its
 * authored cells offer.
 */
void SurfaceRouter2D::amrInfilRatesToRun() {
    if (run_.identity) {
        state_.infil_rate = amr_infil_rate_;
    } else {
        const auto& ov = run_.overlaps;
        for (int c = 0; c < mesh_.n_cells(); ++c) {
            const auto uc = static_cast<std::size_t>(c);
            double offered = 0.0;
            for (int p = ov.offset[uc]; p < ov.offset[uc + 1]; ++p) {
                const auto up = static_cast<std::size_t>(p);
                const auto a = static_cast<std::size_t>(ov.authored[up]);
                offered += amr_infil_rate_[a] * ov.fraction[up] * authored_mesh_.tri_area[a];
            }
            state_.infil_rate[uc] = offered / mesh_.tri_area[uc];
        }
    }
    ++state_.infil_epoch;
}

/**
 * @brief A5' D4: book a routing step's infiltration per authored cell on a coarse run mesh. Each
 * run cell's applied volume goes to its authored cells in proportion to what each offered there
 * (by area where none offered), into the cumulative ledger, the INFIL_MEMORY ledgers and the
 * SUBCATCH_AQUIFER recharge; the offer of the memory is each authored cell's own held rate.
 * @param[in] dt The routing step, s.
 */
void SurfaceRouter2D::amrBookInfiltration(double dt) {
    const auto na = static_cast<std::size_t>(authored_mesh_.n_triangles());
    const bool cum = infil_cum_applied_.size() == na;
    const bool memory = infil_applied_since_.size() == na && infil_offered_since_.size() == na;
    const bool to_aquifer = cell_subcatch_.size() == na && !subcatch_recharge_.empty();
    if (memory)
        for (std::size_t a = 0; a < na; ++a)
            infil_offered_since_[a] += amr_infil_rate_[a] * dt;
    const auto& ov = run_.overlaps;
    for (int c = 0; c < mesh_.n_cells(); ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double applied = amr_applied_run_[uc];
        if (applied == 0.0)
            continue;
        const double volume = applied * mesh_.tri_area[uc];
        double offered = 0.0;
        for (int p = ov.offset[uc]; p < ov.offset[uc + 1]; ++p) {
            const auto up = static_cast<std::size_t>(p);
            const auto a = static_cast<std::size_t>(ov.authored[up]);
            offered += amr_infil_rate_[a] * ov.fraction[up] * authored_mesh_.tri_area[a];
        }
        for (int p = ov.offset[uc]; p < ov.offset[uc + 1]; ++p) {
            const auto up = static_cast<std::size_t>(p);
            const auto a = static_cast<std::size_t>(ov.authored[up]);
            const double held = ov.fraction[up] * authored_mesh_.tri_area[a];
            const double v = volume * (offered > 0.0 ? amr_infil_rate_[a] * held / offered
                                                     : held / mesh_.tri_area[uc]);
            const double depth = v / authored_mesh_.tri_area[a];
            if (cum)
                infil_cum_applied_[a] += depth;
            if (memory)
                infil_applied_since_[a] += depth;
            if (to_aquifer && cell_subcatch_[a] >= 0 &&
                static_cast<std::size_t>(cell_subcatch_[a]) < subcatch_recharge_.size())
                subcatch_recharge_[static_cast<std::size_t>(cell_subcatch_[a])] += v;
        }
    }
}

void SurfaceRouter2D::stepSurfaceQuality(const SimulationContext& ctx, double dt_runoff,
                                         double abs_time, bool is_raining) {
    if (!amr_dynamic_) {
        surface_quality_.step(ctx, mesh_, state_, dt_runoff, abs_time, is_raining);
        return;
    }
    // A5' D3: the step adds to the species rows and the washoff ledger and never reads them, so
    // on a fresh publication with both zeroed it leaves exactly what it washed off.
    published_stale_ = true;
    publishIfStale();
    if (!amr_publish_error_.empty())
        throw std::runtime_error("AMR DYNAMIC publication failed: " + amr_publish_error_);
    auto& pub = published_.transport;
    std::fill(pub.cell_mass.begin(), pub.cell_mass.end(), 0.0);
    std::fill(pub.gained_washoff.begin(), pub.gained_washoff.end(), 0.0);
    surface_quality_.step(ctx, authored_mesh_, published_, dt_runoff, abs_time, is_raining);
    auto& tr = state_.transport;
    for (std::size_t s = 0; s < pub.gained_washoff.size() && s < tr.gained_washoff.size(); ++s)
        tr.gained_washoff[s] += pub.gained_washoff[s];
    const auto& ov = run_.overlaps;
    for (int s = 0; s < tr.n_species; ++s)
        for (int c = 0; c < mesh_.n_cells(); ++c) {
            const auto uc = static_cast<std::size_t>(c);
            for (int p = ov.offset[uc]; p < ov.offset[uc + 1]; ++p) {
                const auto up = static_cast<std::size_t>(p);
                const double washed = pub.cell_mass[pub.idx(s, ov.authored[up])];
                if (washed != 0.0)
                    tr.cell_mass[tr.idx(s, c)] += washed * ov.fraction[up];
            }
        }
    std::fill(tr.cell_runoff_vol.begin(), tr.cell_runoff_vol.end(), 0.0);
    published_stale_ = true; // the next reader publishes the run state again
}

void SurfaceRouter2D::amrAdaptIfDue(SimulationContext& ctx, double dt, bool final_batch) {
    ++amr_batches_;
    if (final_batch)
        return;
    const int interval = std::max(1, options_.amr_interval);
    if (amr_batches_ % interval != 0)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<int> to_join, to_split;
    {
        perf::ProcessTimer t_mark(perf::ProcessPhase::surface_amr_mark);
        amrMark(dt * interval, to_join, to_split);
    }
    if (!to_join.empty() || !to_split.empty())
        amrApply(ctx, to_join, to_split);
    amr_stats_.adapt_seconds +=
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

/**
 * @brief Mark the families to coarsen and the coarse leaves to refine (plan §4.1, §4.2).
 * @details The front is every wet cell with a dry neighbor and every dry cell with a wet one;
 * the halo is every cell a wave can reach from it in one adapt interval (max |u| + √(gh) over
 * the wet cells; each cell crossed counts for its own length) and the front's first ring. A coarse
 * leaf refines in the halo, or wet with a free surface its neighbors disagree with by more than
 * AMR_SURFACE_TOL, or with hidden terrain above AMR_TERRAIN_TOL or AMR_TERRAIN_RATIO of its
 * depth. A family coarsens when the forest can join it, familyMayCoarsen() allows it (the pins
 * and the homogeneity of §4.1 item 1), the result stays at or above AMR_MIN_LEVEL, no child is
 * in the halo, the children are all dry, or all wet with the free surface within
 * AMR_SURFACE_TOL, every wet neighbor's within AMR_SURFACE_TOL of every child's (so the coarse
 * leaf does not refine at the next check) and the hidden terrain within both tolerances, and it
 * has been eligible at two consecutive checks (the thrash guard of §4.1 item 5). The forced
 * modes of the test hook and of OPENSWMM_2D_AMR_FORCE=ALTERNATE mark every allowed family or
 * every coarse leaf; OPENSWMM_2D_AMR_FORCE=COARSEN marks every allowed family at every check.
 */
void SurfaceRouter2D::amrMark(double dt_interval, std::vector<int>& to_join,
                              std::vector<int>& to_split) {
    to_join.clear();
    to_split.clear();
    const RefinementForest& f = *forest_;
    const int nc = mesh_.n_cells();
    int force = amr_force_;
    amr_force_ = 0;
    if (amr_force_alternate_) {
        force = amr_alternate_next_coarsen_ ? 1 : 2;
        amr_alternate_next_coarsen_ = !amr_alternate_next_coarsen_;
    } else if (amr_force_coarsen_) {
        force = 1;
    }
    if (force == 2) {
        for (int c = 0; c < nc; ++c) {
            const int n = run_.leaf.node[static_cast<std::size_t>(c)];
            if (!f.authoredLeaf(n) && (to_split.empty() || to_split.back() != n))
                to_split.push_back(n);
        }
        return;
    }
    if (force == 1) {
        for (const int p : f.coarsenableParents())
            if (f.level(p) >= options_.amr_min_level &&
                familyMayCoarsen(f, run_, authored_mesh_, p, options_.amr_min_level))
                to_join.push_back(p);
        return;
    }

    // Wet cells, the front and the halo (plan §4.2; A4' D2: the halo is the distance a wave
    // crosses in one interval, each cell counting for its own size, plus the front's first
    // ring, so a sliver somewhere in the mesh does not set the reach everywhere).
    const double dry = options_.dry_depth;
    std::vector<std::uint8_t> wet(static_cast<std::size_t>(nc), 0),
        front(static_cast<std::size_t>(nc), 0);
    double speed = 0.0;
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double h = state_.depth[uc];
        if (h > dry) {
            wet[uc] = 1;
            speed = std::max(speed, std::hypot(state_.face_vx[uc], state_.face_vy[uc]) +
                                        std::sqrt(constants::GRAVITY_SI * h));
        }
    }
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        for (int k = 0; k < mesh_.cell_vertex_count(c) && !front[uc]; ++k) {
            const int nb = mesh_.cell_neighbour(c, k);
            if (nb >= 0 && wet[static_cast<std::size_t>(nb)] != wet[uc])
                front[uc] = 1;
        }
    }
    const std::vector<std::uint8_t> guard =
        haloByDistance(mesh_, front, dt_interval > 0.0 ? speed * dt_interval : 0.0);

    // §4.2: coarse leaves that refine back.
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const int n = run_.leaf.node[uc];
        if (f.authoredLeaf(n) || (!to_split.empty() && to_split.back() == n))
            continue;
        bool split = guard[uc] != 0;
        if (!split && wet[uc]) {
            const double h = state_.depth[uc], e_t = f.terrainError(n);
            split = e_t > options_.amr_terrain_tol || e_t > options_.amr_terrain_ratio * h;
            for (int k = 0; k < mesh_.cell_vertex_count(c) && !split; ++k) {
                const int nb = mesh_.cell_neighbour(c, k);
                if (nb >= 0 && wet[static_cast<std::size_t>(nb)] &&
                    std::abs(state_.head[uc] - state_.head[static_cast<std::size_t>(nb)]) >
                        options_.amr_surface_tol)
                    split = true;
            }
        }
        if (split)
            to_split.push_back(n);
    }

    // §4.1: families that coarsen.
    for (const int p : f.coarsenableParents()) {
        const auto up = static_cast<std::size_t>(p);
        bool eligible = f.level(p) >= options_.amr_min_level &&
                        familyMayCoarsen(f, run_, authored_mesh_, p, options_.amr_min_level);
        if (eligible) {
            int n_wet = 0, n_cells = 0;
            double eta_lo = std::numeric_limits<double>::infinity(), eta_hi = -eta_lo,
                   h_min = eta_lo;
            const int first = f.firstChild(p);
            for (int ch = first; ch < first + 4 && eligible; ++ch)
                for (const int c : run_.cells_of_node[static_cast<std::size_t>(ch)]) {
                    if (c < 0)
                        continue;
                    const auto uc = static_cast<std::size_t>(c);
                    if (guard[uc])
                        eligible = false;
                    ++n_cells;
                    if (wet[uc]) {
                        ++n_wet;
                        eta_lo = std::min(eta_lo, state_.head[uc]);
                        eta_hi = std::max(eta_hi, state_.head[uc]);
                        h_min = std::min(h_min, state_.depth[uc]);
                    }
                }
            if (eligible && n_wet != 0) {
                const double e_t = f.terrainError(p);
                eligible = n_wet == n_cells && eta_hi - eta_lo <= options_.amr_surface_tol &&
                           e_t <= options_.amr_terrain_tol &&
                           e_t <= options_.amr_terrain_ratio * h_min;
            }
            // A wet neighbor outside the family must also agree with every family cell: the
            // joined cell's free surface lies between the family's lowest and highest, so it
            // then passes the split test above instead of refining at the next check.
            if (eligible && n_wet != 0)
                for (int ch = first; ch < first + 4 && eligible; ++ch)
                    for (const int c : run_.cells_of_node[static_cast<std::size_t>(ch)]) {
                        if (c < 0)
                            continue;
                        for (int k = 0; k < mesh_.cell_vertex_count(c) && eligible; ++k) {
                            const int nb = mesh_.cell_neighbour(c, k);
                            if (nb < 0 || !wet[static_cast<std::size_t>(nb)])
                                continue;
                            const int node = run_.leaf.node[static_cast<std::size_t>(nb)];
                            if (node >= first && node < first + 4)
                                continue;
                            const double eta = state_.head[static_cast<std::size_t>(nb)];
                            eligible = eta_hi - eta <= options_.amr_surface_tol &&
                                       eta - eta_lo <= options_.amr_surface_tol;
                        }
                    }
        }
        if (!eligible) {
            amr_streak_[up] = 0;
            continue;
        }
        if (amr_streak_[up] < 2)
            ++amr_streak_[up];
        if (amr_streak_[up] >= 2)
            to_join.push_back(p);
    }
}

/**
 * @brief Change the run mesh: refine the marked leaves, coarsen the marked families (the
 * forest's answer is taken: what the closure refuses is counted), build the new run mesh,
 * transfer the water and momentum (plan §4.3), re-slot the boundary conditions, rebuild the
 * coupling, the outfall exchange, the subcatchment deliveries and the rainfall weights on the
 * new cells, and re-initialize the marcher on it with the transferred momentum.
 */
void SurfaceRouter2D::amrApply(SimulationContext& ctx, const std::vector<int>& to_join,
                               const std::vector<int>& to_split) {
    perf::ProcessTimer t_forest(perf::ProcessPhase::surface_amr_forest);
    int split = 0, joined = 0;
    if (!to_split.empty())
        split = forest_->refine(to_split);
    if (!to_join.empty())
        joined = forest_->coarsen(to_join);
    amr_stats_.refused += static_cast<long>(to_join.size()) - joined;
    if (split == 0 && joined == 0)
        return; // the settled state
    for (const int p : to_join)
        amr_streak_[static_cast<std::size_t>(p)] = 0;

    RunMesh next = buildRunMesh(*forest_, authored_mesh_, pinned_authored_);
    t_forest.stop();
    perf::ProcessTimer t_transfer(perf::ProcessPhase::surface_amr_transfer);
    auto* marcher = dynamic_cast<ExplicitInertialSolver*>(solver_.get());
    if (marcher == nullptr)
        throw std::logic_error("AMR DYNAMIC runs on the CPU explicit marcher only");
    ensureHostSurface(ISurfaceSolver::kHostAll);
    MomentumFields from, to;
    from.q_out = marcher->faceDischargeBySlot();
    from.qcx = marcher->cellDischargeX();
    from.qcy = marcher->cellDischargeY();
    SurfaceStateData transferred = state_; // the scalars, pointers and sub-objects carry over
    const TransferReport rep =
        transferRunState(*forest_, run_, state_, from, next, transferred, to, options_);
    t_transfer.stop();
    perf::ProcessTimer t_rebuild(perf::ProcessPhase::surface_amr_rebuild);

    // Boundary slots: a cell with a boundary edge is pinned, so it is the same triangle in
    // both meshes; its edges are matched by their vertex ids (the run mesh keeps the authored
    // vertex ids).
    const auto na = static_cast<std::size_t>(authored_mesh_.n_triangles());
    std::vector<int> new_slot_of_old(static_cast<std::size_t>(mesh_.n_edge_slots()), -1);
    for (std::size_t a = 0; a < na; ++a) {
        const int co = run_.run_of_authored[a], cn = next.run_of_authored[a];
        if (co < 0 || cn < 0 || authoredOfRunCell(co) != static_cast<int>(a))
            continue;
        const auto ucn = static_cast<std::size_t>(cn);
        if (next.overlaps.offset[ucn + 1] - next.overlaps.offset[ucn] != 1)
            continue;
        for (int k = 0; k < mesh_.cell_vertex_count(co); ++k) {
            int va, vb;
            mesh_.cell_edge_vertices(co, k, va, vb);
            for (int j = 0; j < next.mesh.cell_vertex_count(cn); ++j) {
                int wa, wb;
                next.mesh.cell_edge_vertices(cn, j, wa, wb);
                if ((va == wa && vb == wb) || (va == wb && vb == wa))
                    new_slot_of_old[static_cast<std::size_t>(MeshData::slot(co, k))] =
                        MeshData::slot(cn, j);
            }
        }
    }
    boundary_.remapSlots(new_slot_of_old, next.mesh.n_edge_slots());
    bc_nonwall_dirty_ = true;
    // The [2D_BOUNDARY_QUALITY] rows follow their edges the same way (A5' D5); the marcher
    // resolves them against its boundary edges when it attaches. Runtime boundary concentrations
    // are refused under AMR DYNAMIC, so there are none to move.
    if (!transferred.transport.runtime_bc_conc.empty())
        throw std::logic_error("AMR DYNAMIC: runtime boundary concentrations are set");
    for (auto& row : transferred.transport.bc_quality_rows) {
        const int slot =
            row.slot >= 0 && static_cast<std::size_t>(row.slot) < new_slot_of_old.size()
                ? new_slot_of_old[static_cast<std::size_t>(row.slot)]
                : -1;
        if (slot < 0)
            throw std::logic_error("AMR DYNAMIC: a [2D_BOUNDARY_QUALITY] edge is not on a "
                                   "pinned cell");
        row.slot = slot;
    }

    // Swap in the new run mesh and state.
    run_ = std::move(next);
    mesh_ = run_.identity ? authored_mesh_ : run_.mesh;
    state_ = std::move(transferred);
    state_.boundary = &boundary_;
    amrRefreshLevels();
    if (!amr_infil_rate_.empty())
        amrInfilRatesToRun(); // the held rates on the new run cells, from the authored cells

    // Everything built on the cells.
    resolveCouplingPoints(ctx, /*announce=*/false);
    buildNodeCoupling(ctx, /*announce=*/false);
    window_outfall_accum_.assign(coupling_points_.size(), 0.0);
    outfall_exchange_.initialize(mesh_, coupling_points_, ctx);
    if (auto error = subcatch_cells_.build(ctx, mesh_, options_.mesh_to_si_factor); !error.empty())
        throw std::runtime_error(error);
    // build() turns the washoff off; it held nothing (each batch begins by injecting it).
    if (subcatch_cells_.active() && ctx.n_pollutants() > 0 && !ctx.options.ignore_quality)
        subcatch_cells_.enableWashoff(state_.transport.n_pollut);
    interp_.build(mesh_.tri_cx, mesh_.tri_cy, ctx.spatial.gage_x, ctx.spatial.gage_y, ctx.n_gages(),
                  amr_gage_to_si_,
                  options_.rainfall_mode == RainfallMode::NEAREST_NEIGHBOUR
                      ? RainfallInterpolator::Method::NearestNeighbour
                      : RainfallInterpolator::Method::NaturalNeighbour);
    tag_rain_ = resolveTagRain(ctx, mesh_);
    rain_gage_last_.clear(); // the next batch maps the gage rates onto the new cells
    reconstructVertexHeads(mesh_, state_, options_.num_threads);
    refreshOutputGradients(mesh_, state_, options_);
    t_rebuild.stop();

    // The marcher: a fresh initialize on the new mesh (edges, tiers, pins, readers), then the
    // transferred momentum and the volumes it reconstructs from.
    perf::ProcessTimer t_attach(perf::ProcessPhase::surface_amr_attach);
    amr_prior_stats_ = foldRunStats(amr_prior_stats_, solver_->run_stats());
    solver_.reset();
    attachSolver(ctx);
    marcher = dynamic_cast<ExplicitInertialSolver*>(solver_.get());
    if (marcher == nullptr)
        throw std::logic_error("AMR DYNAMIC runs on the CPU explicit marcher only");
    marcher->startClocksAt(sim_time_);
    if (!to.q_out.empty())
        marcher->setFaceDischargeBySlot(to.q_out);
    if (!to.qcx.empty())
        marcher->setCellDischarge(to.qcx, to.qcy);
    marcher->resyncFromVolumes(sim_time_);
    t_attach.stop();
    render_dirty_ = true;
    published_stale_ = true;

    ++amr_stats_.adapts;
    amr_stats_.families_joined += joined;
    amr_stats_.families_split += split;
    amr_stats_.cells_now = mesh_.n_cells();
    amr_stats_.cells_min = std::min(amr_stats_.cells_min, amr_stats_.cells_now);
    amr_stats_.cells_max = std::max(amr_stats_.cells_max, amr_stats_.cells_now);
    amr_stats_.max_eta_shift = std::max(amr_stats_.max_eta_shift, rep.max_eta_shift);
    amr_stats_.volume_drift =
        std::max(amr_stats_.volume_drift, std::abs(rep.volume_after - rep.volume_before));
}

} // namespace openswmm::twoD
