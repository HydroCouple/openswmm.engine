/**
 * @file      ExplicitFvSolver.cpp
 * @brief     Implementation of the CPU explicit finite-volume 1D network solver.
 *
 * @see ExplicitFvSolver.hpp
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ExplicitFvSolver.hpp"
#include <string_view>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>

#include "FvKernels.hpp"
#include "../HydClosureKernels.hpp"
#include "../../core/Constants.hpp"
#include "../../core/PerfTimers.hpp"
#include "../../transport/fvkernels/SpeciesTransportKernels.hpp"

#ifdef SWMM_USE_OPENMP
#include <omp.h>
#endif

namespace openswmm::fv {

namespace k = kernels;

namespace {

/**
 * @brief Read an optional environment override for an OpenMP loop threshold.
 *
 * No complete-consumption/range validation. Module constants call this during initialization;
 * function itself does not cache.
 *
 * @param[in] name Non-NULL NUL-terminated environment variable name.
 * @param[in] dflt Fallback when variable absent or empty.
 * @return atoi of nonempty variable, otherwise dflt; malformed prefix can yield0 and negative
 *     values are retained.
 */
int ompMinEnv(const char* name, int dflt) {
    const char* e = std::getenv(name);
    return (e && e[0]) ? std::atoi(e) : dflt;
}
/// Face flux loops (the global pass and each LTS firing): each face writes only
/// its own flux and states, so the loop is bit-identical at any thread count.
/// Measured 2026-11-29 on Bellinge (10 h, THREADS 8, quiet, cell gate 2,048;
/// due faces per firing by LTS level 160 / 1,244 / 3,592 / 4,400 / 4,608 /
/// 5,075): router step 146.8 s at 4,096, 142.7 s at 2,048. At 1,024 the gain
/// over 2,048 was not steady and system time rose.
const int kOmpMinFaces = ompMinEnv("OPENSWMM_FV_OMP_MIN_FACES", 2048);

/// The per-cell loops (depth refresh, cell update, LTS cell firing): each
/// writes only its own cell. Measured the same way with the face gate at 4,096
/// (due cells per firing 64 / 768 / 2,693 / 3,457 / 3,655 / 4,060 of 4,060):
/// wall 244.7 s at 4,096 against 218.9 s at 2,048 (the global cell update
/// 21.7 to 8.5 s). Under a machine load of 91 the threaded run lost; the
/// variables restore 4,096 there.
const int kOmpMinCells = ompMinEnv("OPENSWMM_FV_OMP_MIN_CELLS", 2048);

/// Node solves (Phase 3d): each junction's algebraic solve re-evaluates only
/// its own incident faces and writes only its own head, so the loop is
/// order-independent and bit-identical at any thread count. A solve costs
/// ~10 face fluxes, so far fewer items amortize the fork/join than a cell loop.
/// Measured 2026-11-07 on Bellinge (1,015 conduits, ~5,000 cells; face and
/// cell loops never reach their gates there), 5 h window, wall s, serial 48.5:
///     gate     64     128    256    512
///     2 thr   53.0   40.3   39.9   43.1
///     8 thr   36.5   37.1   38.1   40.3
/// At 64 the many small regions (64-127 junctions) cost more than two threads
/// recover; 256 keeps the 8-thread gain within noise of 64 with half the
/// parallel regions of 128 — each region is a wait on a descheduled worker
/// when the machine is loaded (see plan §5k item 4).
const int kOmpMinNodes = ompMinEnv("OPENSWMM_FV_OMP_MIN_NODES", 256);

/// Column-separation vacuum limit (FvKernels.hpp), shared with the device marcher.
using k::kCavHead;

/// limitSlope moved to transport/fvkernels/SpeciesTransportKernels.hpp
/// (phase E0) — shared between the species kernels and the hydrodynamic
/// second-order reconstruction below.
using openswmm::transport::fvkernels::limitSlope;

} // namespace

// ===========================================================================
// Lifecycle
// ===========================================================================

void ExplicitFvSolver::initialize(NetworkMeshData& mesh, NetworkStateData& state,
                                  const FvOptions& opts) {
    mesh_ = &mesh;
    state_ = &state;
    opts_ = opts;

    const auto nf = static_cast<std::size_t>(mesh.n_faces());
    const auto nc = static_cast<std::size_t>(mesh.n_cells());
    const auto nn = static_cast<std::size_t>(mesh.n_nodes());
    const auto ns = static_cast<std::size_t>(std::max(0, state.n_species));

    if (water_tracking_) {
        water_.resize(nf, mesh.struct_link.size(), nc, nn);
        save_water_ = water_;
        rk_water_ = water_;
    }

    // Node capacity attributes are optional on a hand-built mesh (the solver
    // unit tests construct NetworkMeshData directly). Default them rather than
    // indexing short vectors: no ponding, no surcharge depth.
    if (mesh.node_sur_depth.size() < nn)
        mesh.node_sur_depth.resize(nn, 0.0);
    if (mesh.node_can_pond.size() < nn)
        mesh.node_can_pond.resize(nn, 0);
    // Same reason: faceSide indexes face_geom unconditionally, so a mesh that
    // never went through NetworkMeshBuilder must get the per-cell fallback
    // here rather than reading an empty vector. No-op for a built mesh.
    mesh.deriveFaceGeom();
    if (mesh.face_gate.size() < nf)
        mesh.face_gate.resize(nf, 0);
    if (mesh.face_culvert.size() < nf)
        mesh.face_culvert.resize(nf, -1);

    f_mass_.assign(nf, 0.0);
    f_mom_.assign(nf, 0.0);
    f_sstar_.assign(nf, 0.0);
    f_corr_l_.assign(nf, 0.0);
    f_corr_r_.assign(nf, 0.0);
    f_phi_l_.assign(ns * nf, 0.0);
    f_phi_r_.assign(ns * nf, 0.0);
    f_phi_flux_.assign(ns * nf, 0.0);
    f_state_l_.assign(nf, k::FaceState{});
    f_state_r_.assign(nf, k::FaceState{});
    f_flux_.assign(nf, k::FaceFlux{});
    hllc_ = (opts.riemann == RiemannSolver::HLLC);
    cell_slope_.assign(nc, 0.0);
    cell_eta_slope_.assign(nc, 0.0);
    cell_u_slope_.assign(nc, 0.0);
    cell_ho2_.assign(nc, 0);

    cell_eta_.assign(nc, 0.0);
    cell_u_.assign(nc, 0.0);
    cell_ah_.assign(nc, 0.0);
    cell_t_.assign(nc, 0.0);
    cell_i1_.assign(nc, 0.0);
    cell_q_int_.assign(nc, 0.0);
    // Unsteady friction (issue #156): scratch sized only when active so the
    // default path allocates nothing.
    uf_grad_.assign((opts.unsteady_friction != 0) ? nc : 0, 0.0);

    // TPA pressure closure (issue #156 Phase 4): the regime flag lives in the
    // STATE so the static membership predicates see it; empty ⇒ SLOT closure
    // everywhere (bit-inert default). Cold start: all-free (worst case one
    // spurious re-pressurization step after a hotstart — TPA plan §5).
    tpa_ = (opts.pressure_closure == 1);
    // Dev switch for the slot/free-surface interface treatment (entrance
    // lock investigation, 2026-09-11): OPENSWMM_FV_MIXED_WAVE=0 restores the
    // symmetric Davis estimate and the acoustic vented-node ghost.
    {
        const char* mw = std::getenv("OPENSWMM_FV_MIXED_WAVE");
        mixed_wave_ = !(mw && mw[0] == '0');
        mw_rh_ = mixed_wave_;
        const char* d1 = std::getenv("OPENSWMM_FV_DEG1");
        deg1_guard_slot_ = !(d1 && d1[0] == '1');
        const char* cp = std::getenv("OPENSWMM_FV_CENSUS_PASS");
        census_pass_far_ = !(cp && cp[0] == '0');
        const char* lf = std::getenv("OPENSWMM_FV_LTS_FIT");
        lts_fit_ = (lf && lf[0] == '1');
        // Phase 4a sweep: OPENSWMM_FV_CFL overrides the deck's FV_CFL so the
        // analytic harnesses run unchanged. Dev only.
        if (const char* cf = std::getenv("OPENSWMM_FV_CFL")) {
            const double v = std::atof(cf);
            if (v > 0.0 && v <= 1.0)
                opts_.cfl = v;
        }
    }
    if (tpa_) {
        state.cell_tpa.assign(nc, 0);
        tpa_scratch_.assign(nc, 0);
        tpa_eta_scratch_.assign(nc, 0.0);
    } else {
        state.cell_tpa.clear();
        tpa_scratch_.clear();
        tpa_eta_scratch_.clear();
    }

    withdrawal_rates_.assign(nn, 0.0);
    unmet_withdrawal_.assign(nn, 0.0);
    save_unmet_ = unmet_withdrawal_;
    rk_unmet_ = unmet_withdrawal_;
    node_exch_.assign(nn, 0.0);
    node_in_.assign(nn, 0.0);
    node_out_.assign(nn, 0.0);
    flood_vol_.assign(nn, 0.0);
    node_qdummy_.assign(mesh.struct_is_dummy.empty() ? 0 : nn, 0.0);
    dummy_vol_.assign(mesh.struct_link.size(), 0.0);
    struct_applied_vol_.assign(mesh.struct_link.size(), 0.0);
    node_struct_scale_.assign(mesh.struct_link.empty() ? 0 : nn, 0.0);
    inlet_control_.assign(static_cast<std::size_t>(mesh.n_conduits()), 0);

    cell_tier_.assign(nc, 0);
    node_tier_.assign(nn, 0);
    face_tier_.assign(nf, 0);
    cell_up_retier_.assign(nc, kNeverCrossedUp);
    retier_count_ = 0;
    relax_beta_.assign(nf, 0.0);
    acc_a_.clear();
    acc_q_.clear();
    acc_nvol_.clear();
    cells_by_tier_.clear();
    faces_by_tier_.clear();
    nodes_by_tier_.clear();
    lts_tiers_ = 1;
    tier_occupancy_.fill(0);

    cell_active_.assign(nc, 1);
    active_faces_.clear();
    lists_valid_ = false;
    since_rebuild_ = 0;
    census_count_ = 0;
    dt_cache_ = 0.0;
    dt_census_ = 0.0;
    lts_valid_ = false;
    lts_countdown_ = 0;
    lts_dt0_ = 0.0;
    cell_dt_cap_.clear();
    tier_cap_hold_ = 0;

    total_steps_ = 0;
    total_flux_ = 0;
    min_h_ = 0.0;
    sim_time_ = 0.0;
    active_sum_ = 0.0;
    active_min_ = -1.0;
    active_max_ = -1.0;
    active_n_ = 0;
    n_macro_cycles_ = 0;
    n_macro_rejected_ = 0;
    state_clean_ = false;
    acc_dirty_ = false;

    refreshDepths();
    refreshNodeAreas();

    // Algebraic-junction eligibility. Static for the run: plain junctions
    // (no storage table) with at least one incident face and no structure
    // link. A node with only structure links has no face flux to balance — its
    // residual would carry no head dependence — so it keeps the bucket
    // machinery. Outfalls are excluded by kind; virtual junctions never reach
    // the node paths at all (their only node-level state is a lateral inflow,
    // which refreshStructFlows diverts into the two spliced cells).
    //
    // A weir, orifice, outlet or pump discharge is evaluated from the node
    // heads and held across the substeps it spans. Into or out of a
    // zero-storage junction nothing buffers that lagged source: the solved
    // head flipped between empty and the rim and the CSO chamber's overflow
    // booked as flooding (Bellinge G80F66X, 2026-11-03). Their end junctions
    // keep the bucket path with the engine surface area, as DW gives every
    // junction. DUMMY links take their discharge from the solver's own fluxes
    // and leave their ends eligible. A street inlet's capture and street nodes
    // exchange water by the head difference between them (#32), a source of the
    // same kind, so they keep the bucket path too.
    std::vector<char> struct_end(nn, 0);
    for (std::size_t s = 0; s < mesh_->struct_link.size(); ++s) {
        if (!mesh_->struct_is_dummy.empty() && mesh_->struct_is_dummy[s])
            continue;
        struct_end[static_cast<std::size_t>(mesh_->struct_n1[s])] = 1;
        struct_end[static_cast<std::size_t>(mesh_->struct_n2[s])] = 1;
    }
    for (std::size_t un = 0; un < mesh_->node_inlet.size() && un < nn; ++un)
        if (mesh_->node_inlet[un])
            struct_end[un] = 1;
    node_alg_.assign(nn, 0);
    node_carry_.assign(nn, 0.0);
    node_vfull_.assign(nn, 0.0);
    pond_refused_.assign(nn, 0.0);
    node_pass_static_.assign(nn, 0);
    node_pass_.assign(nn, 0);
    node_pub_static_.assign(nn, 0);
    node_pub_.assign(nn, 0);
    for (std::size_t un = 0; un < nn; ++un) {
        node_vfull_[un] = nodeVolumeFromDepth(static_cast<int>(un), mesh_->node_full_depth[un]);
        node_alg_[un] = (mesh_->node_kind[un] == kNodeJunction && mesh_->node_vol_off[un] < 0 &&
                         mesh_->node_face_ptr[un + 1] > mesh_->node_face_ptr[un] && !struct_end[un])
                            ? 1
                            : 0;
        // "Clean" = every incident face is a plain conduit face. A culvert
        // inlet or a flap gate needs its head- and direction-dependent law
        // applied against a solved node state, not bypassed by a direct face,
        // and its node head is a genuine headwater that must not be
        // reconstructed away.
        bool clean = node_alg_[un] != 0;
        if (clean) {
            for (int p = mesh_->node_face_ptr[un]; p < mesh_->node_face_ptr[un + 1]; ++p) {
                const auto uf =
                    static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
                if (mesh_->face_culvert[uf] >= 0 || mesh_->face_gate[uf] != 0)
                    clean = false;
            }
        }
        // Static half of the PUBLISH test: clean at ANY degree. The degree-2
        // restriction below exists because the SOLVER's direct-face bypass
        // needs exactly two faces to present to each other; reconstructing a
        // REPORTED stage from the incident wet cells has no such requirement.
        node_pub_static_[un] = clean ? 1 : 0;
        // Static half of the pass-through test: clean AND exactly two faces.
        if (clean && mesh_->node_face_ptr[un + 1] - mesh_->node_face_ptr[un] == 2)
            node_pass_static_[un] = 1;
    }

    // Each face of such a junction and what it sees through it (face_far_):
    // the lookups faceSide, computeFaceFlux and the census made per call by
    // walking the junction's two faces.
    face_far_.assign(nf, FaceFar{});
    for (std::size_t un = 0; un < nn; ++un) {
        if (!node_pass_static_[un])
            continue;
        const auto ub = static_cast<std::size_t>(mesh_->node_face_ptr[un]);
        if (mesh_->node_face_idx[ub] == mesh_->node_face_idx[ub + 1])
            continue;
        for (std::size_t e = 0; e < 2; ++e) {
            const std::size_t up_this = ub + e;
            const std::size_t up_far = ub + (1 - e);
            const auto uof = static_cast<std::size_t>(mesh_->node_face_idx[up_far]);
            FaceFar& far = face_far_[static_cast<std::size_t>(mesh_->node_face_idx[up_this])];
            far.cell = (mesh_->face_cl[uof] >= 0) ? mesh_->face_cl[uof] : mesh_->face_cr[uof];
            const double s_this = mesh_->node_face_sign[up_this];
            const double s_far = mesh_->node_face_sign[up_far];
            far.carries_u = far.cell >= 0 && s_this != 0.0 && s_far != 0.0;
            const double odir = (mesh_->face_cl[uof] >= 0)
                                    ? static_cast<double>(mesh_->face_dir_l[uof])
                                    : static_cast<double>(mesh_->face_dir_r[uof]);
            far.ufac = -s_this * s_far * odir;
        }
    }

    // Rim cap for the diverted lateral (face_a_rim_ in the header): the
    // receiving cell's area at the junction rim, per boundary face of every
    // statically pass-through-eligible junction. Static for the run, as the
    // rim and the cell bed are. The rim is the same ceiling the solved path
    // brackets against (solveAlgebraicNode's `top`).
    face_a_rim_.assign(nf, std::numeric_limits<double>::infinity());
    face_lat_spill_.assign(nf, 0.0);
    for (std::size_t un = 0; un < nn; ++un) {
        if (!node_pass_static_[un])
            continue;
        const double full = mesh_->node_full_depth[un];
        if (!(full > 0.0))
            continue;
        const double rim = mesh_->node_invert[un] + full +
                           (mesh_->node_can_pond[un] ? 0.0 : mesh_->node_sur_depth[un]);
        for (int p = mesh_->node_face_ptr[un]; p < mesh_->node_face_ptr[un + 1]; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
            const int c = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (c < 0)
                continue;
            const auto uc = static_cast<std::size_t>(c);
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
            if (g.is_open)
                continue; // a real free surface has no slot to overfill
            const double h_rim = rim - mesh_->cell_zb[uc];
            face_a_rim_[uf] = (h_rim > 0.0) ? k::areaOfDepth(g, h_rim) : 0.0;
        }
    }
    // Seed the conserved node water before the engine opens its inventories.
    // Algebraic/virtual junctions and stage reservoirs own no artificial bucket.
    for (std::size_t n = 0; n < nn; ++n) {
        if (mesh.node_kind[n] == kNodeVirtual || mesh.node_kind[n] == kNodeOutfall ||
            algebraicActive(static_cast<int>(n)))
            state.node_volume[n] = 0;
        else
            state.node_volume[n] = nodeVolumeFromDepth(
                static_cast<int>(n), std::max(0.0, state.node_head[n] - mesh.node_invert[n]));
    }

    {
        const char* snap = std::getenv("OPENSWMM_FV_SETTLE_SNAPSHOT");
        settle_snapshot_ = (snap && snap[0] == '1');
    }
    settle_snapshot_live_ = false;
    device_bound_ = false;
    device_note_printed_ = false;
    device_advances_ = 0;
    device_fallbacks_ = 0;
    device_fallback_reason_ = nullptr;
    if (marcher_)
        bindDevice();
}

// ===========================================================================
// Device marcher (FvDeviceMarcher.hpp)
// ===========================================================================

bool ExplicitFvSolver::deviceSupports(const FvOptions& opts, int n_species, std::string* why) {
    // Every item, not the first: a user who clears one must not find the next only by trying.
    std::string reasons;
    auto add = [&reasons](const char* reason) {
        if (!reasons.empty())
            reasons += "; ";
        reasons += reason;
    };
    if (opts.order >= 2)
        add("FV_ORDER 2");
    if (opts.time_integration != TimeIntegration::EULER)
        add("FV_TIME_INTEGRATION RK2");
    if (opts.unsteady_friction != 0)
        add("unsteady friction");
    if (opts.pressurized_implicit)
        add("FV_PRESSURIZED_IMPLICIT");
    if (n_species > 0)
        add("advected species");
    if (opts.cfl_census_interval > 1)
        add("FV_CFL_CENSUS_INTERVAL above 1");
    if (opts.node_feedback_dt)
        add("the node feedback step bound");
    if (!reasons.empty() && why)
        *why = reasons;
    return reasons.empty();
}

void ExplicitFvSolver::bindDevice() {
    const NetworkMeshData& m = *mesh_;
    const int nc = m.n_cells(), nf = m.n_faces(), nn = m.n_nodes();
    const int ncond = m.n_conduits();
    const int ns = static_cast<int>(m.struct_link.size());

    std::string why;
    bool ok = deviceSupports(opts_, state_->n_species, &why);

    // An array the kernels index unconditionally must cover its range; a
    // hand-built mesh may leave optional ones short, and those stay null.
    auto need = [&](std::size_t have, int want, const char* name) {
        if (ok && have < static_cast<std::size_t>(want)) {
            ok = false;
            why = std::string("mesh array ") + name + " is not filled";
        }
    };
    need(m.cell_geom.size(), nc, "cell_geom");
    need(m.cell_conduit.size(), nc, "cell_conduit");
    need(m.cell_face0.size(), nc, "cell_face0");
    need(m.cell_face1.size(), nc, "cell_face1");
    need(m.cell_side0.size(), nc, "cell_side0");
    need(m.cell_side1.size(), nc, "cell_side1");
    need(m.cell_zb.size(), nc, "cell_zb");
    need(m.face_cr.size(), nf, "face_cr");
    need(m.face_node.size(), nf, "face_node");
    need(m.face_geom.size(), nf, "face_geom");
    need(m.face_zb.size(), nf, "face_zb");
    need(m.face_dir_l.size(), nf, "face_dir_l");
    need(m.face_dir_r.size(), nf, "face_dir_r");
    need(m.conduit_roughness.size(), ncond, "conduit_roughness");
    need(m.conduit_rough_factor.size(), ncond, "conduit_rough_factor");
    if (!m.conduit_ks.empty()) // absent on a hand-built mesh: Manning everywhere
        need(m.conduit_ks.size(), ncond, "conduit_ks");
    need(m.conduit_loss_inlet.size(), ncond, "conduit_loss_inlet");
    need(m.conduit_loss_outlet.size(), ncond, "conduit_loss_outlet");
    need(m.node_face_ptr.size(), nn + 1, "node_face_ptr");
    need(m.node_full_depth.size(), nn, "node_full_depth");
    need(m.node_ponded_area.size(), nn, "node_ponded_area");
    need(m.node_kind.size(), nn, "node_kind");
    need(m.node_vol_off.size(), nn, "node_vol_off");
    need(m.struct_n1.size(), ns, "struct_n1");
    need(m.struct_n2.size(), ns, "struct_n2");
    bool culverts = false;
    for (int f = 0; f < nf; ++f)
        culverts = culverts || m.face_culvert[static_cast<std::size_t>(f)] >= 0;
    if (culverts) {
        need(m.conduit_section.size(), ncond, "conduit_section");
        need(m.conduit_slope.size(), ncond, "conduit_slope");
        need(m.conduit_culvert_curve.size(), ncond, "conduit_culvert_curve");
        need(m.conduit_culvert_mitered.size(), ncond, "conduit_culvert_mitered");
    }
    bool tables = false;
    for (int n = 0; ok && n < nn; ++n)
        tables = tables || m.node_vol_off[static_cast<std::size_t>(n)] >= 0;
    if (tables) {
        need(m.node_vol_dmax.size(), nn, "node_vol_dmax");
        need(m.node_vol_atop.size(), nn, "node_vol_atop");
    }
    if (!ok) {
        std::fprintf(stderr, "[openswmm FV] %s backend not used: outside its scope: %s\n",
                     marcher_->label(), why.c_str());
        if (std::string_view(marcher_->label()) == "metal")
            throw std::runtime_error("Metal FV network does not support " + why);
        marcher_.reset();
        return;
    }

    const int n_node_faces = m.node_face_ptr[static_cast<std::size_t>(nn)];

    // Position of each boundary face in its node's row, and each row sorted by
    // face index (the order limitPositivity's face loop sums a node's outflow).
    dev_face_npos_.assign(static_cast<std::size_t>(nf), 0);
    dev_node_face_sorted_.assign(m.node_face_idx.begin(), m.node_face_idx.begin() + n_node_faces);
    for (int n = 0; n < nn; ++n) {
        const int b = m.node_face_ptr[static_cast<std::size_t>(n)];
        const int e = m.node_face_ptr[static_cast<std::size_t>(n) + 1];
        for (int p = b; p < e; ++p)
            dev_face_npos_[static_cast<std::size_t>(m.node_face_idx[static_cast<std::size_t>(p)])] =
                p - b;
        std::sort(dev_node_face_sorted_.begin() + b, dev_node_face_sorted_.begin() + e);
    }

    // Structures touching each node, ascending, so a per-node gather adds
    // them in the order the structure loops do.
    dev_node_struct_ptr_.assign(static_cast<std::size_t>(nn) + 1, 0);
    for (int s = 0; s < ns; ++s) {
        const auto us = static_cast<std::size_t>(s);
        ++dev_node_struct_ptr_[static_cast<std::size_t>(m.struct_n1[us]) + 1];
        if (m.struct_n2[us] != m.struct_n1[us])
            ++dev_node_struct_ptr_[static_cast<std::size_t>(m.struct_n2[us]) + 1];
    }
    for (int n = 0; n < nn; ++n)
        dev_node_struct_ptr_[static_cast<std::size_t>(n) + 1] +=
            dev_node_struct_ptr_[static_cast<std::size_t>(n)];
    dev_node_struct_idx_.assign(
        static_cast<std::size_t>(dev_node_struct_ptr_[static_cast<std::size_t>(nn)]), 0);
    {
        std::vector<int> cursor(dev_node_struct_ptr_.begin(), dev_node_struct_ptr_.end() - 1);
        for (int s = 0; s < ns; ++s) {
            const auto us = static_cast<std::size_t>(s);
            dev_node_struct_idx_[static_cast<std::size_t>(
                cursor[static_cast<std::size_t>(m.struct_n1[us])]++)] = s;
            if (m.struct_n2[us] != m.struct_n1[us])
                dev_node_struct_idx_[static_cast<std::size_t>(
                    cursor[static_cast<std::size_t>(m.struct_n2[us])]++)] = s;
        }
    }

    dev_node_vj_face_.assign(static_cast<std::size_t>(nn), -1);
    if (m.node_vj_face.size() >= static_cast<std::size_t>(nn))
        dev_node_vj_face_ = m.node_vj_face;
    dev_struct_q_.assign(static_cast<std::size_t>(ns), 0.0);
    dev_struct_q_cap_.assign(static_cast<std::size_t>(ns), -1.0);
    dev_fixed_nan_.assign(static_cast<std::size_t>(nn), std::numeric_limits<double>::quiet_NaN());
    dev_node_qdummy_.assign(static_cast<std::size_t>(nn), 0.0);

    auto opt = [](const auto& v, int want) {
        return (want > 0 && v.size() >= static_cast<std::size_t>(want)) ? v.data() : nullptr;
    };

    substep::Arrays h{};
    h.n_cells = nc;
    h.n_faces = nf;
    h.n_nodes = nn;
    h.n_structs = ns;
    h.cell_geom = m.cell_geom.data();
    h.cell_conduit = m.cell_conduit.data();
    h.cell_face0 = m.cell_face0.data();
    h.cell_face1 = m.cell_face1.data();
    h.cell_side0 = m.cell_side0.data();
    h.cell_side1 = m.cell_side1.data();
    h.cell_dx = m.cell_dx.data();
    h.cell_zb = m.cell_zb.data();
    h.face_cl = m.face_cl.data();
    h.face_cr = m.face_cr.data();
    h.face_node = m.face_node.data();
    h.face_geom = m.face_geom.data();
    h.face_culvert = m.face_culvert.data();
    h.face_npos = dev_face_npos_.data();
    h.face_gate = m.face_gate.data();
    h.face_zb = m.face_zb.data();
    h.face_dir_l = m.face_dir_l.data();
    h.face_dir_r = m.face_dir_r.data();
    h.face_a_rim = face_a_rim_.data();
    h.conduit_section = opt(m.conduit_section, ncond);
    h.conduit_roughness = m.conduit_roughness.data();
    h.conduit_rough_factor = m.conduit_rough_factor.data();
    h.conduit_ks = m.conduit_ks.empty() ? nullptr : m.conduit_ks.data();
    h.conduit_bed_width = m.conduit_bed_width.empty() ? nullptr : m.conduit_bed_width.data();
    h.conduit_bed_ks = m.conduit_bed_ks.empty() ? nullptr : m.conduit_bed_ks.data();
    h.conduit_loss_inlet = m.conduit_loss_inlet.data();
    h.conduit_loss_outlet = m.conduit_loss_outlet.data();
    h.conduit_slope = opt(m.conduit_slope, ncond);
    h.conduit_culvert_curve = opt(m.conduit_culvert_curve, ncond);
    h.conduit_culvert_mitered = opt(m.conduit_culvert_mitered, ncond);
    h.node_face_ptr = m.node_face_ptr.data();
    h.node_face_idx = m.node_face_idx.data();
    h.node_face_sign = m.node_face_sign.data();
    h.node_face_sorted = dev_node_face_sorted_.data();
    h.node_struct_ptr = dev_node_struct_ptr_.data();
    h.node_struct_idx = dev_node_struct_idx_.data();
    h.node_invert = m.node_invert.data();
    h.node_full_depth = m.node_full_depth.data();
    h.node_ponded_area = m.node_ponded_area.data();
    h.node_sur_depth = m.node_sur_depth.data();
    h.node_vfull = node_vfull_.data();
    h.node_vol_dmax = opt(m.node_vol_dmax, nn);
    h.node_vol_atop = opt(m.node_vol_atop, nn);
    h.node_vol_tbl = m.node_vol_tbl.empty() ? nullptr : m.node_vol_tbl.data();
    h.node_vol_off = m.node_vol_off.data();
    h.node_vj_face = dev_node_vj_face_.data();
    h.node_can_pond = m.node_can_pond.data();
    h.node_kind = m.node_kind.data();
    h.node_alg = node_alg_.data();
    h.node_pass_static = node_pass_static_.data();
    h.node_dummy_drain = opt(m.node_dummy_drain, nn);
    h.struct_n1 = m.struct_n1.data();
    h.struct_n2 = m.struct_n2.data();
    h.struct_is_dummy = opt(m.struct_is_dummy, ns);
    h.geom = m.geom.data();
    h.cfl = opts_.cfl;
    h.mixed_wave = mixed_wave_;
    h.mw_rh = mw_rh_;
    h.deg1_guard_slot = deg1_guard_slot_;
    h.census_pass_far = census_pass_far_;
    h.have_dummy = !m.struct_is_dummy.empty();
    h.tpa = tpa_;
    dev_host_ = h;

    FvDeviceMesh dm;
    dm.n_conduits = ncond;
    dm.conduit_cell_begin = m.conduit_cell_begin.data(); // plan N3: the publish kernel's rows
    dm.conduit_cell_count = m.conduit_cell_count.data();
    for (auto* v : {&publish_.sum_len, &publish_.q_len, &publish_.a_len, &publish_.slot_vol,
                    &publish_.diverged})
        v->assign(static_cast<std::size_t>(ncond), 0.0);
    cells_on_device_ = false;
    publish_valid_ = false;
    dm.n_geom = static_cast<int>(m.geom.size());
    dm.n_node_faces = n_node_faces;
    dm.n_node_structs = dev_node_struct_ptr_[static_cast<std::size_t>(nn)];
    dm.n_vol_tbl = static_cast<int>(m.node_vol_tbl.size());
    dm.host = h;
    marcher_->bind(dm);
    device_bound_ = true;

    // The marcher steps globally with every cell and face active, and a step
    // it cannot take must follow the same schedule, the same work lists and
    // the same residual rule on the CPU.
    opts_.lts = false;
    opts_.compaction = false;
    settle_snapshot_ = true;
}

bool ExplicitFvSolver::advanceOnDevice(double t_current, double t_target,
                                       const FvStepForcing& forcing, double& t_reached,
                                       long& steps) {
    if (!marcher_ || !device_bound_)
        return false;
    const char* why = nullptr;
    if (forcing.refresh && opts_.structure_coupling == StructureCoupling::SUBSTEP)
        why = "FV_STRUCTURE_COUPLING SUBSTEP";
    else if (water_tracking_)
        why = "accepted-water tracking (quality, conduit losses or a receipt trace)";
    else if (conservative_node_balance_)
        why = "the conservative node balance";
    else if (pressure_candidate_)
        why = "the pressure-storage candidate";
    else if (step_sink_)
        why = "the conduit step record";
    else if (forcing.node_source_max && forcing.n_nodes < mesh_->n_nodes())
        why = "a short node_source_max array";
    if (why) {
        if (std::string_view(marcher_->label()) == "metal")
            throw std::runtime_error(std::string("Metal FV network cannot advance with ") + why);
        ++device_fallbacks_;
        if (!device_fallback_reason_)
            device_fallback_reason_ = why;
        if (!device_note_printed_) {
            device_note_printed_ = true;
            std::fprintf(stderr,
                         "[openswmm FV] %s backend not used for this step: %s is outside its "
                         "scope; the CPU loop runs instead\n",
                         marcher_->label(), why);
        }
        return false;
    }
    // Test switch (plan N2 gate): every other routing step runs on the CPU loop, so the device
    // step after it starts from state the host wrote and the identity harness checks the handoff.
    static const bool alternate = std::getenv("OPENSWMM_FV_DEVICE_ALTERNATE") != nullptr;
    if (alternate && (++device_alternate_tick_ % 2) == 0) {
        if (!alternate_note_printed_) {
            alternate_note_printed_ = true;
            std::fprintf(stderr,
                         "[openswmm FV] %s backend alternating with the CPU loop "
                         "(OPENSWMM_FV_DEVICE_ALTERNATE)\n",
                         marcher_->label());
        }
        ++device_fallbacks_;
        return false;
    }

    const int nn = mesh_->n_nodes();
    const int ns = static_cast<int>(mesh_->struct_link.size());
    for (int s = 0; s < ns; ++s) {
        const auto us = static_cast<std::size_t>(s);
        const auto link = static_cast<std::size_t>(mesh_->struct_link[us]);
        if (forcing.structure_flow)
            dev_struct_q_[us] = forcing.structure_flow[link];
        if (forcing.link_q_cap)
            dev_struct_q_cap_[us] = forcing.link_q_cap[link];
    }
    FvDeviceAdvance a;
    a.t_current = t_current;
    a.t_target = t_target;
    substep::Arrays& h = a.host;
    h = dev_host_;
    h.has_lateral = forcing.node_lateral != nullptr;
    h.has_source_max = forcing.node_source_max != nullptr;
    h.has_structure_flow = forcing.structure_flow != nullptr;
    h.has_q_cap = forcing.link_q_cap != nullptr;
    h.has_conduit_loss = forcing.conduit_loss != nullptr;
    h.has_withdrawal = forcing.node_withdrawal != nullptr;
    h.node_lateral = forcing.node_lateral;
    h.node_fixed_head = forcing.node_fixed_head ? forcing.node_fixed_head : dev_fixed_nan_.data();
    h.node_source_max = forcing.node_source_max;
    h.node_withdrawal = forcing.node_withdrawal;
    h.struct_q = dev_struct_q_.data();
    h.struct_q_cap = dev_struct_q_cap_.data();
    h.conduit_loss = forcing.conduit_loss;
    h.cell_qlat = cell_qlat_.data();
    h.node_pass = node_pass_.data();
    h.node_lat_div = node_lat_div_.data();
    h.node_surf_area = state_->node_surf_area.data();

    pointStateArrays(h);
    // Plan N3: the per-conduit publish values form on the device and the cell and face arrays
    // stay there, unless OPENSWMM_FV_PULL_CELLS asks for the old full pull (the bisection switch).
    static const bool pull_cells = std::getenv("OPENSWMM_FV_PULL_CELLS") != nullptr;
    a.keep_cells_on_device = !pull_cells && !publish_.sum_len.empty();
    a.publish.sum_len = publish_.sum_len.data();
    a.publish.q_len = publish_.q_len.data();
    a.publish.a_len = publish_.a_len.data();
    a.publish.slot_vol = publish_.slot_vol.data();
    a.publish.cell_h = state_->cell_h.data(); // comes down with the packet, so it stays current
    a.publish.diverged = publish_.diverged.data();
    a.diverged_velocity = kDivergedVelocity;
    a.diverged_depth = kDivergedDepth;
    a.refresh_cells = device_refresh_pending_;

    const FvDeviceResult r = marcher_->advance(a);
    if (!r.ok)
        throw std::runtime_error(std::string("FV device backend failed: ") +
                                 (r.error ? r.error : "no detail"));
    cells_on_device_ = r.cells_on_device;
    publish_valid_ = r.cells_on_device;
    device_refresh_pending_ = false;
    if (cells_on_device_) {
        // The test switch: a host reader that forgot ensureHostCells sees NaN, not old water.
        // (The flow integral is left alone: advanceImpl zeroes it before the next upload.)
        static const bool poison = std::getenv("OPENSWMM_FV_POISON_STALE") != nullptr;
        if (poison) {
            const double nan = std::numeric_limits<double>::quiet_NaN();
            for (auto* v : {&state_->cell_a, &state_->cell_q, &cell_eta_, &cell_u_, &cell_ah_,
                            &cell_t_, &cell_i1_, &f_mass_, &f_mom_, &f_corr_l_, &f_corr_r_,
                            &relax_beta_, &face_lat_spill_})
                std::fill(v->begin(), v->end(), nan);
        }
    }

    ++device_advances_;
    t_reached = r.t_reached;
    steps = r.steps;
    total_flux_ += r.flux_evals;
    if (r.steps > 0) {
        last_h_ = r.last_h;
        min_h_ = (min_h_ <= 0.0) ? r.min_h : std::min(min_h_, r.min_h);
        dt_cache_ = r.dt_cache;
    }
    // The device ran every face with every cell active; whatever the CPU loop
    // cached about its own lists and census is stale.
    all_faces_live_ = true;
    lists_valid_ = false;
    census_count_ = 0;
    return true;
}

void ExplicitFvSolver::pointStateArrays(substep::Arrays& h) {
    const int nn = mesh_->n_nodes();
    double* qdummy = node_qdummy_.size() >= static_cast<std::size_t>(nn) ? node_qdummy_.data()
                                                                         : dev_node_qdummy_.data();
    h.cell_a = state_->cell_a.data();
    h.cell_q = state_->cell_q.data();
    h.cell_h = state_->cell_h.data();
    h.cell_eta = cell_eta_.data();
    h.cell_u = cell_u_.data();
    h.cell_ah = cell_ah_.data();
    h.cell_t = cell_t_.data();
    h.cell_i1 = cell_i1_.data();
    h.cell_q_int = cell_q_int_.data();
    h.node_volume = state_->node_volume.data();
    h.node_head = state_->node_head.data();
    h.node_carry = node_carry_.data();
    h.node_exch = node_exch_.data();
    h.node_in = node_in_.data();
    h.node_out = node_out_.data();
    h.flood_vol = flood_vol_.data();
    h.unmet = unmet_withdrawal_.data();
    h.node_qstruct = node_qstruct_.data();
    h.node_qdummy = qdummy;
    h.f_mass = f_mass_.data();
    h.f_mom = f_mom_.data();
    h.f_corr_l = f_corr_l_.data();
    h.f_corr_r = f_corr_r_.data();
    h.relax_beta = relax_beta_.data();
    h.face_lat_spill = face_lat_spill_.data();
    h.f_state_l = f_state_l_.data();
    h.f_state_r = f_state_r_.data();
    h.struct_applied_vol = struct_applied_vol_.data();
    h.dummy_vol = dummy_vol_.data();
    h.inlet_control = inlet_control_.data();
    h.cell_tpa = tpa_ ? state_->cell_tpa.data() : nullptr;
}

void ExplicitFvSolver::ensureHostCells() {
    if (!cells_on_device_ || !marcher_ || !device_bound_)
        return;
    substep::Arrays h = dev_host_;
    pointStateArrays(h);
    marcher_->pullCells(h);
    cells_on_device_ = false;
    publish_valid_ = false;
}

void ExplicitFvSolver::reinitialize(double /*t0*/) {
    if (!mesh_)
        return;
    ensureHostCells(); // plan N3: refreshDepths reads the cell areas
    lts_valid_ = false;
    cell_dt_cap_.clear();
    tier_cap_hold_ = 0;
    std::fill(cell_up_retier_.begin(), cell_up_retier_.end(), kNeverCrossedUp);
    lists_valid_ = false;
    census_count_ = 0;
    dt_cache_ = 0.0;
    dt_census_ = 0.0;
    state_clean_ = false; // the caller may have written the state
    refreshDepths();
    refreshNodeAreas();
}

double ExplicitFvSolver::refreshConduitGeometry(int conduit, const FvGeometry& g_new,
                                                double /*t_now*/, GeomChangePolicy policy) {
    if (!mesh_ || !state_)
        return 0.0;
    if (conduit < 0 || conduit >= mesh_->n_conduits())
        return 0.0;
    const auto ur = static_cast<std::size_t>(conduit);

    // With a device marcher the cell arrays stay on the device between advances
    // (plan N3) and the host copies hold what the last advance uploaded. The
    // reconciliation below reads and rewrites cell_a, so the device's values
    // come down first; reinitialize() at the end pulled them AFTER the read and
    // overwrote the reconciled areas with the device's old ones.
    ensureHostCells();

    // The OLD closure must outlive the swap: CONSERVE_DEPTH inverts area in it
    // (depthOfArea -> areaOfDepth -> sectionArea -> eval->getAofY(g.xs, .)), so
    // a reference into mesh_->geom would read the new section halfway through.
    //
    // Sections are SHARED: mesh_->geom is indexed by section, and every
    // conduit with identical geometry points at the same entry
    // (NetworkMeshBuilder's geom_memo). Overwriting it in place would silently
    // re-shape every one of them, so this conduit is given a section of its
    // own and repointed at it — the conduit it was sharing with keeps the
    // original. geom may reallocate here, so g_old is a value and g is bound
    // only after the push_back.
    const int sec_old = mesh_->conduit_section[ur];
    const FvGeometry g_old = mesh_->geom[static_cast<std::size_t>(sec_old)];

    const int c0 = mesh_->conduit_cell_begin[ur];
    const int nc = mesh_->conduit_cell_count[ur];

    const int sec_new = static_cast<int>(mesh_->geom.size());
    mesh_->geom.push_back(g_new);
    mesh_->conduit_section[ur] = sec_new;
    for (int i = 0; i < nc; ++i)
        mesh_->cell_geom[static_cast<std::size_t>(c0 + i)] = sec_new;
    const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(sec_new)];

    // How far the FLOW INVERT moved. Both closures measure depth from their own
    // lowest point, so a section sitting on a raised bed reports a smaller depth
    // for the same water surface. Moving cell_zb by the same amount keeps the
    // free-surface ELEVATION the physical quantity and the local depth the
    // bookkeeping one — which is the only reading under which "sediment
    // deposition removes capacity" comes out with the right sign.
    const double dz = g.bed_offset - g_old.bed_offset;

    double displaced = 0.0;
    for (int i = 0; i < nc; ++i) {
        const auto uc = static_cast<std::size_t>(c0 + i);
        double a_old = state_->cell_a[uc];
        if (a_old < 0.0)
            a_old = 0.0;
        mesh_->cell_zb[uc] += dz;

        if (policy == GeomChangePolicy::CONSERVE_DEPTH) {
            // Solid material intruded: the free surface stays where it is and
            // the displaced water leaves the conduit. Booked and returned, so
            // the caller can close the mass balance — an unbooked change is
            // indistinguishable from a continuity bug in the report.
            const double h_old = k::depthOfArea(g_old, a_old);
            // Same surface elevation, new bed: the depth available above the
            // raised bed is smaller by exactly the bed rise. Clamped at dry —
            // a bed that rises above the old surface leaves no water at all,
            // and all of it is displaced.
            double h_new = h_old - dz;
            if (h_new < 0.0)
                h_new = 0.0;
            const double a_new = k::areaOfDepth(g, h_new);
            state_->cell_a[uc] = a_new;
            displaced += (a_old - a_new) * mesh_->cell_dx[uc];

            // Momentum: hold the VELOCITY, not the discharge. Q = u*A with A
            // changed would keep the flux constant through a section that just
            // lost part of its opening, which is the one reading that cannot be
            // right; velocity continuity is what a sudden area change actually
            // preserves for the water that stays.
            const double u_old = (a_old > 0.0) ? state_->cell_q[uc] / a_old : 0.0;
            state_->cell_q[uc] = u_old * a_new;
        }
        // CONSERVE_VOLUME: cell_a is left exactly as it is. Depth follows from
        // the new closure in refreshDepths() below, and the displaced volume is
        // 0 by construction — nothing left the conduit.
    }

    // Faces. buildNetworkMesh assigns face sections in two passes: every face
    // takes its adjacent cell's section — the LEFT cell's, or the right one's
    // at an upstream boundary (NetworkMeshData::deriveFaceGeom) — and then both
    // faces at a clean degree-2 node between two different sections get one
    // section-averaged geometry, unless either side carries a compiled
    // boundary. Every run-time change installs a compiled boundary
    // (Router::refreshConduitGeometry builds it from the polygon), so after it
    // no averaged pair can involve this conduit, and a full rebuild's result
    // is reproduced exactly by:
    //   * re-deriving every face that touches one of this conduit's cells, and
    //   * giving the PARTNER face at each of its degree-2 end nodes — the
    //     neighbouring conduit's boundary face, which carried the averaged
    //     section — its own cell's section back.
    // Faces are found through cell OWNERSHIP (this conduit's contiguous cell
    // range), never by comparing a section index with a conduit index: sections
    // are shared between conduits with identical geometry, so the two index
    // spaces differ, and the cells above already point at sec_new. Faces of
    // every other conduit — including ones still sharing sec_old, and averaged
    // pairs at nodes this conduit does not touch — are left as they are. The
    // C-property holds for ANY consistent per-face choice, so well-balancedness
    // is untouched; the interface merely drops to first order in the width
    // step, as it does everywhere else a compiled boundary meets a section.
    const auto ownsCell = [&](int c) { return c >= c0 && c < c0 + nc; };
    const auto cellRule = [&](std::size_t uf) {
        const int c = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
        return (c >= 0) ? mesh_->cell_geom[static_cast<std::size_t>(c)] : mesh_->face_geom[uf];
    };
    const int nfaces = mesh_->n_faces();
    for (int f = 0; f < nfaces; ++f) {
        const auto uf = static_cast<std::size_t>(f);
        if (!ownsCell(mesh_->face_cl[uf]) && !ownsCell(mesh_->face_cr[uf]))
            continue;
        mesh_->face_geom[uf] = cellRule(uf);
        const int node = mesh_->face_node[uf];
        if (node < 0)
            continue; // interior or spliced face
        const auto un = static_cast<std::size_t>(node);
        const int nb = mesh_->node_face_ptr[un];
        const int ne = mesh_->node_face_ptr[un + 1];
        if (ne - nb != 2)
            continue; // averaging needs degree 2
        for (int k = nb; k < ne; ++k) {
            const int fp = mesh_->node_face_idx[static_cast<std::size_t>(k)];
            if (fp != f)
                mesh_->face_geom[static_cast<std::size_t>(fp)] =
                    cellRule(static_cast<std::size_t>(fp));
        }
    }

    // The device holds its own copy of the mesh: geom has a new entry (and may
    // have reallocated under the pointer the bind took), and this conduit's
    // cells and faces point at it now. Bind the mesh as it is; the marcher
    // copies all of it, a per-section upload being a follow-up.
    refreshDeviceMesh();

    // Every cached quantity derived from the section is now wrong: depths and
    // free surfaces (refreshDepths), the node surface areas the coupling reads,
    // the LTS tiering, and the active lists. reinitialize() is exactly this
    // set, and routing it through one place keeps the two entry points from
    // drifting apart. The lists it invalidates are rebuilt by the next advance
    // from that step's forcing, as every advance does; between steps there is
    // no forcing to rebuild them from (the Router's is a local of its step).
    reinitialize(0.0);
    return displaced;
}

void ExplicitFvSolver::finalize() {
    mesh_ = nullptr;
    state_ = nullptr;
}

INetworkSolver::RunStats ExplicitFvSolver::run_stats() const noexcept {
    RunStats s;
    s.nsteps = total_steps_;
    s.nflux = total_flux_;
    s.last_h = last_h_;
    s.min_h = min_h_;
    s.avg_h = (total_steps_ > 0) ? sim_time_ / static_cast<double>(total_steps_) : 0.0;
    if (active_n_ > 0) {
        s.active_frac_mean = active_sum_ / static_cast<double>(active_n_);
        s.active_frac_min = active_min_;
        s.active_frac_max = active_max_;
    }
    // LTS tier histogram (§6.12): cells counted once per re-tier, so the
    // distribution is what the report needs to show tiering was active — a run
    // that quietly collapsed to one tier reads as n_tiers == 1 here rather than
    // as a silently ordinary run.
    s.n_tiers = std::min(lts_tiers_, static_cast<int>(kMaxLtsTiers));
    for (int k = 0; k < s.n_tiers; ++k)
        s.tier_cells[k] = tier_occupancy_[static_cast<std::size_t>(k)];
    s.dt_argmin_pressurized = dt_argmin_pressurized_;
    s.dt_argmin_band = dt_argmin_band_;
    s.dt_argmin_free = dt_argmin_free_;
    s.dt_argmin_node = dt_argmin_node_;
    s.n_macro_cycles = n_macro_cycles_;
    s.n_macro_rejected = n_macro_rejected_;
    return s;
}

// ===========================================================================
// Node storage relation
// ===========================================================================

// Above the rim a ponding node's storage IS its ponded area, and BOTH
// conversions have to say so. The solver re-seeds each node's volume from the
// head it is holding at the top of every routing step; with the ponding tail
// missing from these two functions that re-seed re-derived a 4 ft-deep pond as
// MIN_SURFAREA x 4 ft and threw the pond away every step — the surface never
// climbed past the rim and the water left the mass balance entirely.
double ExplicitFvSolver::nodeVolumeFromDepth(int node, double depth) const {
    const auto un = static_cast<std::size_t>(node);
    if (depth <= 0.0)
        return 0.0;
    const double full = mesh_->node_full_depth[un];
    if (mesh_->node_can_pond[un] && full > 0.0 && depth > full)
        return nodeVolumeFromDepth(node, full) + (depth - full) * mesh_->node_ponded_area[un];
    const int off = mesh_->node_vol_off[un];
    if (off < 0) // junction: linear in depth
        return state_->node_surf_area[un] * depth;

    const double dmax = mesh_->node_vol_dmax[un];
    const int n = kNodeVolSamples;
    const double vmax = mesh_->node_vol_tbl[static_cast<std::size_t>(off + n - 1)];
    if (depth >= dmax)
        return vmax + mesh_->node_vol_atop[un] * (depth - dmax);

    const double dd = dmax / static_cast<double>(n - 1);
    int i = static_cast<int>(depth / dd);
    if (i > n - 2)
        i = n - 2;
    if (i < 0)
        i = 0;
    const double t = (depth - static_cast<double>(i) * dd) / dd;
    const double v0 = mesh_->node_vol_tbl[static_cast<std::size_t>(off + i)];
    const double v1 = mesh_->node_vol_tbl[static_cast<std::size_t>(off + i + 1)];
    return v0 + (v1 - v0) * t;
}

double ExplicitFvSolver::nodeDepthFromVolume(int node, double volume) const {
    const auto un = static_cast<std::size_t>(node);
    if (volume <= 0.0)
        return 0.0;
    const double full = mesh_->node_full_depth[un];
    if (mesh_->node_can_pond[un] && full > 0.0) {
        const double v_full = nodeVolumeFromDepth(node, full);
        if (volume > v_full)
            return full + (volume - v_full) / mesh_->node_ponded_area[un];
    }
    const int off = mesh_->node_vol_off[un];
    if (off < 0) {
        const double a = state_->node_surf_area[un];
        return (a > 0.0) ? volume / a : 0.0;
    }
    const int n = kNodeVolSamples;
    const double dmax = mesh_->node_vol_dmax[un];
    const double dd = dmax / static_cast<double>(n - 1);
    const double vmax = mesh_->node_vol_tbl[static_cast<std::size_t>(off + n - 1)];
    if (volume >= vmax) {
        const double atop = mesh_->node_vol_atop[un];
        if (atop > 0.0)
            return dmax + (volume - vmax) / atop;
        // A physical chamber has no shaft storage above its rim. At exact
        // capacity keep the rim head; surplus must enter applyNodeCapacity's
        // flooding branch, without dividing by zero or inventing storage.
        return volume == vmax ? dmax : full + mesh_->node_sur_depth[un] + 1.0;
    }

    int lo = 0, hi = n - 1;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (mesh_->node_vol_tbl[static_cast<std::size_t>(off + mid)] <= volume)
            lo = mid;
        else
            hi = mid;
    }
    const double v0 = mesh_->node_vol_tbl[static_cast<std::size_t>(off + lo)];
    const double v1 = mesh_->node_vol_tbl[static_cast<std::size_t>(off + lo + 1)];
    const double t = (v1 > v0) ? (volume - v0) / (v1 - v0) : 0.0;
    return (static_cast<double>(lo) + t) * dd;
}

// ===========================================================================
// State refresh
// ===========================================================================

// The closure at the cell's own depth, kept beside cell_h. Every consumer that
// used to evaluate A/T/I₁ at cell_h reads these instead; a dry or TPA-flagged
// cell stores zeros because no consumer reads the cache in those states
// (faceSide takes the TPA branch, the census uses t_slot). Per-cell writes
// only, so it is safe inside the parallel cell loops.
void ExplicitFvSolver::cacheClosure(std::size_t uc, const FvGeometry& g, double h,
                                    double* radius) noexcept {
    if (h > k::kDryDepth && !tpaCell(uc)) {
        perf::count(perf::n_fv_geom_area);
        perf::count(perf::n_fv_geom_width);
        perf::count(perf::n_fv_geom_i1);
        // One panel locate for all three: the closure's A, T and I₁ come
        // from the same cubic.
        const k::ClosureEval e =
            radius ? k::closureEval(g.closure_tbl, h, *radius) : k::closureEval(g.closure_tbl, h);
        cell_ah_[uc] = e.a;
        cell_t_[uc] = e.t;
        cell_i1_[uc] = e.i1;
    } else {
        cell_ah_[uc] = 0.0;
        cell_t_[uc] = 0.0;
        cell_i1_[uc] = 0.0;
        if (radius)
            *radius = k::hydRadOfDepth(g, tpaCell(uc) ? g.y_full : h);
    }
}

void ExplicitFvSolver::refreshDepths() {
    perf::GatedTimer _pt(perf::sec_fv_refreshdep);
    const int nc = mesh_->n_cells();
    // Every iteration reads and writes only its OWN cell index, and
    // depthOfArea is a pure function of (const geometry, area) -- no table
    // cursor, no shared scratch -- so the loop carries no dependence and the
    // result is bit-identical to the serial order regardless of thread count
    // (there is no reduction here to reassociate). The inversion counter is
    // hoisted out: incrementing it per iteration would be a data race, and
    // the count is exactly nc either way.
    perf::count(perf::n_fv_invert, static_cast<long>(nc));
    perf::CounterBatch counters;
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(static) if (nc >= kOmpMinCells) private(counters)
#endif
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        double a = state_->cell_a[uc];
        if (a < 0.0)
            a = 0.0;
        const bool tpa_cell = tpaCell(uc); // regime-consistent h(A) (#156)
        const double h = tpa_cell ? k::tpaDepthOfArea(g, a) : k::depthOfArea(g, a);
        state_->cell_a[uc] = a;
        state_->cell_h[uc] = h;
        cell_eta_[uc] = mesh_->cell_zb[uc] + h;
        cacheClosure(uc, g, h);
        if (!tpa_cell && h <= k::kDryDepth) {
            state_->cell_q[uc] = 0.0;
            cell_u_[uc] = 0.0;
        } else if (tpa_cell) {
            // A flagged cell has no dry cutoff above, so a == 0.0 exactly
            // would put inf/NaN in cell_u_ (issue #156 R4b). Floor at
            // kDryArea, the same vacuum floor faceSide's TPA side uses.
            cell_u_[uc] = state_->cell_q[uc] / std::max(a, k::kDryArea);
        } else {
            cell_u_[uc] = state_->cell_q[uc] / a;
        }
    }
}

void ExplicitFvSolver::refreshNodeAreas() {
    const int nn = mesh_->n_nodes();
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (mesh_->node_kind[un] == kNodeVirtual) {
            state_->node_surf_area[un] = 0.0;
            continue;
        }
        if (mesh_->node_vol_off[un] >= 0) {
            // Storage node: the flattened table carries the geometry. The area
            // is reported, not used to advance, so read it off the local slope.
            const double d = std::max(0.0, state_->node_head[un] - mesh_->node_invert[un]);
            const double dd = mesh_->node_vol_dmax[un] / static_cast<double>(kNodeVolSamples - 1);
            const double v0 = nodeVolumeFromDepth(n, d);
            const double v1 = nodeVolumeFromDepth(n, d + dd);
            state_->node_surf_area[un] = std::max((v1 - v0) / dd, constants::MIN_SURFAREA);
            continue;
        }

        // Junction / outfall / divider: the ENGINE's own storage convention,
        // fixed for the run (NetworkMeshData::node_area). Two properties fall
        // out, and both are load-bearing:
        //
        //   * V = A_s*depth is a genuine state relation because A_s is
        //     constant, so re-seeding the ledger from the head between routing
        //     steps is exact instead of creating (A_s_new - A_s_old)*depth of
        //     water out of nothing;
        //   * the volume the solver holds is the SAME function of depth the
        //     mass balance reports, so no water is stored where continuity
        //     cannot see it.
        //
        // Tracking the live conduit top width instead — DW's convention, and
        // the obvious first guess — violates both, and cost ~0.3 % of routing
        // continuity on Example1.
        state_->node_surf_area[un] = mesh_->node_area[un];
    }
}

// ===========================================================================
// Work-list compaction (plan §5.2.1)
// ===========================================================================

void ExplicitFvSolver::rebuildActiveLists() {
    perf::GatedTimer _pt(perf::sec_fv_rebuild);
    const int nc = mesh_->n_cells();
    const int nf = mesh_->n_faces();

    // Both exits invalidate the tier cache. Doing it only on the compacted
    // path would make the re-tier CADENCE depend on whether compaction is on,
    // and the cadence is part of the integration schedule — §6.10 would fail
    // for a reason that has nothing to do with which faces were skipped.
    lts_valid_ = false;

    // Faces left out of the list keep whatever they last held, and the node
    // update reads every one of its faces — so clear the flux arrays here, at
    // the one point where the list changes.
    std::fill(f_mass_.begin(), f_mass_.end(), 0.0);
    std::fill(f_mom_.begin(), f_mom_.end(), 0.0);
    std::fill(f_corr_l_.begin(), f_corr_l_.end(), 0.0);
    std::fill(f_corr_r_.begin(), f_corr_r_.end(), 0.0);

    if (!opts_.compaction) {
        std::fill(cell_active_.begin(), cell_active_.end(), char{1});
        active_faces_.resize(static_cast<std::size_t>(nf));
        for (int f = 0; f < nf; ++f)
            active_faces_[static_cast<std::size_t>(f)] = f;
        lists_valid_ = true;
        since_rebuild_ = 0;
        return;
    }

    // Seed: any cell holding water or momentum, plus any cell fed by a node
    // that stands above the conduit invert — a dry pipe hanging off a full
    // manhole must not be skipped. A TPA-SEALED cell is active at any h
    // (issue #156 R4a): a sealed sub-atmospheric column has NEGATIVE cell_h,
    // so an at-rest one (q exactly 0) read as dry here, was deactivated, and
    // updateTpaFlags then cleared its seal — converting a resting vacuum
    // column into a free-surface film whose eta sits ~|hs| above the truth,
    // primed to inject that head on reactivation. Today only q's float
    // non-zeroness protects the quiescent sealed column (the P5 at-rest
    // pressurized class); this makes the protection structural.
    // A cell that receives a diverted junction lateral (cell_qlat_, filled by
    // refreshStructFlows) is active whatever its depth: updateCells is the
    // only place the injection lands, and it skips inactive cells. Without
    // this a lateral into a DRY reach vanished — the node had marked it
    // delivered (node_lat_div_), the ledger booked it as inflow, and no cell
    // ever took it. Measured on a 7 km tunnel filling from dry (Klaver
    // Example_02, 2026-09-13): 100 % of the first 70 min of lateral inflow at
    // a degree-2 junction lost, 4.7 % of the run's total, until the wetting
    // front from upstream activated the cells.
    const bool have_qlat = !cell_qlat_.empty();
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        cell_active_[uc] = (state_->cell_h[uc] > k::kDryDepth || state_->cell_q[uc] != 0.0 ||
                            (have_qlat && cell_qlat_[uc] != 0.0) || tpaCell(uc))
                               ? char{1}
                               : char{0};
    }
    for (int f = 0; f < nf; ++f) {
        const auto uf = static_cast<std::size_t>(f);
        const int nd = mesh_->face_node[uf];
        if (nd < 0)
            continue;
        const auto un = static_cast<std::size_t>(nd);
        // Storage and prescribed-stage nodes can wet a dry port between
        // rebuilds, including inside RK2 or an LTS cycle. Keep their receiving
        // cells (and the normal propagation halo) active from the outset.
        // Otherwise relaxOneNode can debit storage through an inactive face
        // while updateCells skips its receiver, destroying the transferred water.
        const bool independent_head =
            !node_alg_[un] || (!mesh_->node_can_pond.empty() && mesh_->node_can_pond[un]);
        // A dry junction that is being fed (a lateral inflow, or a structure
        // discharging into it) rises between rebuilds, and its next node solve
        // sends the water into its conduits. Its ports are therefore live now,
        // not when the head is seen above the invert at the next rebuild: a dry
        // culvert fed 120 cfs flooded its inlet for the held steps (#226; a
        // conduit used to start on a 1e-4 ft film that kept it active).
        const bool fed = (forcing_ && forcing_->node_lateral && forcing_->node_lateral[un] > 0.0) ||
                         (un < node_qstruct_.size() && node_qstruct_[un] > 0.0);
        if (!independent_head && !fed && state_->node_head[un] - mesh_->face_zb[uf] <= k::kDryDepth)
            continue;
        const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
        if (cell >= 0)
            cell_active_[static_cast<std::size_t>(cell)] = 1;
    }

    // Each flux evaluation can wet one more cell. RK2 evaluates it twice per
    // accepted step, so its numerical domain of dependence needs twice the
    // halo before the next rebuild (even when the physical CFL is below one).
    // Otherwise stage two can export water to an inactive receiving cell.
    // The halo keeps a stale list conservative for kRebuildInterval steps.
    // Every face the non-compacted run would give a NON-ZERO
    // flux is therefore in the list; the ones left out have two dry sides and
    // riemannFlux returns exactly 0.0 for those — which is what makes
    // compaction results-TRANSPARENT rather than merely close (§6.10).
    //
    // The first level also guarantees both sides of every active face are
    // active, so no active face can dump flux into a cell that is never
    // updated (which would lose mass).
    //
    // Double-buffered on purpose. Growing the set IN PLACE lets a single sweep
    // carry the flag along the whole face array in index order, so the "halo"
    // silently becomes the entire downstream reach and compaction stops
    // compacting anything. Each level must expand by exactly one cell.
    halo_prev_.assign(cell_active_.begin(), cell_active_.end());
    const int halo_levels =
        kRebuildInterval * (opts_.time_integration == TimeIntegration::RK2 ? 2 : 1);
    for (int level = 0; level < halo_levels; ++level) {
        bool grew = false;
        for (int f = 0; f < nf; ++f) {
            const auto uf = static_cast<std::size_t>(f);
            const int cl = mesh_->face_cl[uf];
            const int cr = mesh_->face_cr[uf];
            if (cl < 0 || cr < 0)
                continue;
            const auto ul = static_cast<std::size_t>(cl);
            const auto ur = static_cast<std::size_t>(cr);
            if (halo_prev_[ul] && !cell_active_[ur]) {
                cell_active_[ur] = 1;
                grew = true;
            }
            if (halo_prev_[ur] && !cell_active_[ul]) {
                cell_active_[ul] = 1;
                grew = true;
            }
        }
        // Ordinary junctions connect separate boundary faces, so a face-only
        // halo stops at conduit ends. One node solve can send arriving water
        // into any incident conduit; grow those receivers in the same level.
        for (std::size_t un = 0; un < node_alg_.size(); ++un) {
            if (!node_alg_[un])
                continue;
            const int begin = mesh_->node_face_ptr[un];
            const int end = mesh_->node_face_ptr[un + 1];
            bool connected = false;
            for (int p = begin; p < end && !connected; ++p) {
                const int f = mesh_->node_face_idx[static_cast<std::size_t>(p)];
                const int c = mesh_->face_cl[f] >= 0 ? mesh_->face_cl[f] : mesh_->face_cr[f];
                connected = c >= 0 && halo_prev_[static_cast<std::size_t>(c)];
            }
            if (!connected)
                continue;
            for (int p = begin; p < end; ++p) {
                const int f = mesh_->node_face_idx[static_cast<std::size_t>(p)];
                const int c = mesh_->face_cl[f] >= 0 ? mesh_->face_cl[f] : mesh_->face_cr[f];
                if (c >= 0 && !cell_active_[static_cast<std::size_t>(c)]) {
                    cell_active_[static_cast<std::size_t>(c)] = 1;
                    grew = true;
                }
            }
        }
        if (!grew)
            break;
        halo_prev_.assign(cell_active_.begin(), cell_active_.end());
    }

    active_faces_.clear();
    for (int f = 0; f < nf; ++f) {
        const auto uf = static_cast<std::size_t>(f);
        const int cl = mesh_->face_cl[uf];
        const int cr = mesh_->face_cr[uf];
        const bool la = (cl >= 0) && cell_active_[static_cast<std::size_t>(cl)];
        const bool ra = (cr >= 0) && cell_active_[static_cast<std::size_t>(cr)];
        if (la || ra)
            active_faces_.push_back(f);
    }

    const double frac =
        (nf > 0) ? static_cast<double>(active_faces_.size()) / static_cast<double>(nf) : 1.0;
    active_sum_ += frac;
    ++active_n_;
    active_min_ = (active_min_ < 0.0) ? frac : std::min(active_min_, frac);
    active_max_ = (active_max_ < 0.0) ? frac : std::max(active_max_, frac);

    lists_valid_ = true;
    since_rebuild_ = 0;
}

// ===========================================================================
// CFL census
// ===========================================================================

int ExplicitFvSolver::passThroughFarCell(int face, int nd) const noexcept {
    if (nd < 0 || node_pass_.empty() || !node_pass_[static_cast<std::size_t>(nd)] ||
        !algebraicActive(nd))
        return -1;
    return face_far_[static_cast<std::size_t>(face)].cell;
}

double ExplicitFvSolver::censusDt(bool press_edit, bool tiered) const {
    perf::GatedTimer _pt(perf::sec_fv_census);
    perf::count(perf::n_fv_census);
    perf::count(perf::n_fv_census_face, static_cast<long>(active_faces_.size()));
    double dt = std::numeric_limits<double>::max();
    static const bool kDtTrace = [] {
        const char* e = std::getenv("OPENSWMM_FV_DT_TRACE");
        return e && e[0] == '1';
    }();
    int trace_face = -1;
    double trace_dx = 0.0, trace_speed = 0.0;

    // FACE-based, not cell-based. A cell-only census misses the wave speed a
    // BOUNDARY GHOST carries: a surcharged manhole standing above the crown
    // presents a pressurized ghost whose celerity is the slot celerity (~100
    // ft/s) to a part-full pipe whose own cells report ~5 ft/s. That is the
    // single most common configuration in a real sewer, and stepping on the
    // cell speed over-runs the true CFL limit by more than an order of
    // magnitude — the pipe empties instead of filling.
    for (const int f : active_faces_) {
        const auto uf = static_cast<std::size_t>(f);
        const int cl = mesh_->face_cl[uf];
        const int cr = mesh_->face_cr[uf];
        const int nd = mesh_->face_node[uf];

        double speed = 0.0;
        double dx_ref = 1.0e30;

        // R2 census edit: on a FULL face the implicit pass covers this
        // substep, a pressurized side no longer time-steps its acoustic pair
        // explicitly, so its bound is advective only. Face-level eligibility
        // comes from the SAME predicate classify() uses, so gated/culvert
        // faces AND transition (DELTA) faces — which stay entirely explicit,
        // bores included — keep the full explicit bound.
        const std::uint8_t fmode = press_edit
                                       ? PressurizedHeadSolver::faceModeOf(*mesh_, *state_, f)
                                       : PressurizedHeadSolver::kNone;

        auto consider_cell = [&](int cell) {
            const auto uc = static_cast<std::size_t>(cell);
            dx_ref = std::min(dx_ref, mesh_->cell_dx[uc]);
            const double h = state_->cell_h[uc];
            const bool tpa_c = tpaCell(uc); // full of water at any h (#156)
            if (!tpa_c && h <= k::kDryDepth)
                return;
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
            if (fmode == PressurizedHeadSolver::kFull &&
                (tpa_c || (!g.is_open && h >= g.y_crown))) {
                speed = std::max(speed, std::fabs(cell_u_[uc]));
                return;
            }
            // T(cell_h) from the cache filled at the depth write — the same
            // widthOfDepth(g, h) this used to evaluate, bit for bit.
            speed = std::max(speed,
                             std::fabs(cell_u_[uc]) +
                                 k::celerity(state_->cell_a[uc], tpa_c ? g.t_slot : cell_t_[uc]));
        };
        if (cl >= 0)
            consider_cell(cl);
        if (cr >= 0)
            consider_cell(cr);

        if (nd >= 0) {
            const int other = (cl >= 0) ? cl : cr;
            // Pass-through junction (plan Phase 1e): the flux presents the FAR
            // cell's centred state at this face (faceSide), so the census
            // bounds THAT state — not a ghost rebuilt from node_head − z_face,
            // which after a drop offset stands above the downstream crown and
            // carries the slot celerity the flux never sees (Bellinge measured
            // a dry-weather dt0 of 0.036 s from exactly this).
            const int far = census_pass_far_ ? passThroughFarCell(f, nd) : -1;
            if (far >= 0) {
                const auto ufar = static_cast<std::size_t>(far);
                const bool tpa_f = tpaCell(ufar);
                if (tpa_f || state_->cell_h[ufar] > k::kDryDepth) {
                    const FvGeometry& gfar =
                        mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[ufar])];
                    speed = std::max(speed, std::fabs(cell_u_[ufar]) +
                                                k::celerity(state_->cell_a[ufar],
                                                            tpa_f ? gfar.t_slot : cell_t_[ufar]));
                }
            } else if (other >= 0) {
                const auto uo = static_cast<std::size_t>(other);
                const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uo])];
                const double hg =
                    state_->node_head[static_cast<std::size_t>(nd)] - mesh_->face_zb[uf];
                if (hg > k::kDryDepth) {
                    // Same edit for the ghost: an implicit-covered face
                    // integrates the ghost's acoustic exchange in the head
                    // system. A pressurized ghost feeding a FREE cell is the
                    // filling bore, stays explicit (fmode == kNone there),
                    // and keeps its full celerity.
                    if (fmode == PressurizedHeadSolver::kFull && !g.is_open && hg >= g.y_crown) {
                        speed = std::max(speed, std::fabs(cell_u_[uo]));
                    } else {
                        perf::count(perf::n_fv_geom_area);
                        perf::count(perf::n_fv_geom_width);
                        const double ag = k::areaOfDepth(g, hg);
                        speed = std::max(speed, std::fabs(cell_u_[uo]) +
                                                    k::celerity(ag, k::widthOfDepth(g, hg)));
                    }
                }
            }
        }

        if (speed > 1.0e-12 && dx_ref < 1.0e29) {
            const double dt_f = opts_.cfl * dx_ref / speed;
            if (dt_f < dt) {
                dt = dt_f;
                trace_face = f;
                trace_dx = dx_ref;
                trace_speed = speed;
            }
        }
    }

    // dt-argmin attribution (slot program R0): classify the binding element
    // once per census — pressurized / taper-band / free from the argmin
    // face's wettest side (ghost included), or the node bound when a node
    // loop below lowers dt past the face census. Telemetry only.
    bool node_owns_dt = false;
    census_argmin_ = 0;
    auto count_argmin = [&]() {
        if (node_owns_dt) {
            ++dt_argmin_node_;
            census_argmin_ = 1;
            return;
        }
        if (trace_face < 0)
            return;
        const auto uf = static_cast<std::size_t>(trace_face);
        const int cl = mesh_->face_cl[uf], cr = mesh_->face_cr[uf];
        const int nd = mesh_->face_node[uf];
        double h_max = 0.0;
        const FvGeometry* gm = nullptr;
        auto consider = [&](int cell, double h) {
            if (cell < 0 || h <= h_max)
                return;
            h_max = h;
            gm = &mesh_->geom[static_cast<std::size_t>(
                mesh_->cell_geom[static_cast<std::size_t>(cell)])];
        };
        if (cl >= 0)
            consider(cl, state_->cell_h[static_cast<std::size_t>(cl)]);
        if (cr >= 0)
            consider(cr, state_->cell_h[static_cast<std::size_t>(cr)]);
        if (nd >= 0) {
            const int other = (cl >= 0) ? cl : cr;
            if (other >= 0)
                consider(other,
                         state_->node_head[static_cast<std::size_t>(nd)] - mesh_->face_zb[uf]);
        }
        if (!gm)
            return;
        if (h_max >= gm->y_full) {
            ++dt_argmin_pressurized_;
            census_argmin_ = 2;
        } else if (h_max >= gm->y_crown) {
            ++dt_argmin_band_;
            census_argmin_ = 3;
        } else {
            ++dt_argmin_free_;
            census_argmin_ = 4;
        }
    };

    // Diagnostic: report which face is setting the step, and what its dx and
    // wave speed are. Explaining a substep count needs the argmin, not the min.
    if (kDtTrace) {
        static long calls = 0;
        if ((calls++ % 2000) == 0 && trace_face >= 0) {
            const auto uf = static_cast<std::size_t>(trace_face);
            const int cl = mesh_->face_cl[uf], cr = mesh_->face_cr[uf];
            const int cc = (cl >= 0) ? cl : cr;
            const auto uc = static_cast<std::size_t>(cc);
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
            const double h = state_->cell_h[uc];
            std::fprintf(stderr,
                         "[fv-dt] dt=%.4f face=%d node=%d dx=%.2f speed=%.2f "
                         "(cell %d conduit %d h=%.3f y_full=%.2f u=%.2f c=%.2f T=%.4f)\n",
                         dt, trace_face, mesh_->face_node[uf], trace_dx, trace_speed, cc,
                         mesh_->cell_conduit[uc], h, g.y_full, cell_u_[uc],
                         k::celerity(state_->cell_a[uc], k::widthOfDepth(g, h)),
                         k::widthOfDepth(g, h));
        }
    }

    // Node constraint. A coupled node behaves like an extra control volume of
    // effective length A_s/T, and with the MIN_SURFAREA floor that length is
    // often FAR shorter than Δx — a manhole is the stiff element of an
    // otherwise coarse mesh. Omitting this term under EXPLICIT coupling is the
    // classic way an explicit 1D network solver appears stable on a single
    // reach and rings on a real network.
    //
    const int nn = mesh_->n_nodes();
    // Semi-implicit coupling removes the node's STABILITY limit — the damped
    // response cannot ring — but not its ACCURACY requirement: a manhole whose
    // head swings within a step is still under-resolved, however stable it is.
    //
    // Tiering is what supplies that resolution cheaply. With FV_LTS on the node
    // gets its own fine tier from nodeStableDt() and fires at its own rate
    // while the conduit cells stay coarse, so the global step is free of it.
    // With tiering off there is nowhere to put the requirement but the global
    // step, and it has to be honoured — measured on the reference model at
    // Δx = 20 ft, dropping it without tiering moved mean peak-flow agreement
    // from 7.2 % to 18.8 % and the worst conduit from 18.7 % to 128 %.
    //
    // The skip belongs to the census that bounds a macro cycle, where every
    // node does fire on its own tier, and to nothing else. Gates on the option
    // (`opts_.lts`), on eligibility (`ltsEligible()`) and on the tier count
    // each let it reach global substeps — RK2 and species runs, one tier
    // (FV_LTS_MAX_TIERS 1, or a re-tier that finds nothing to separate), the
    // tail of a routing step that a whole cycle no longer fits, a rejected
    // cycle — and each dropped the bound, with its measured 10-50× accuracy
    // loss, where a node steps with everything else. tunnelmh's 10 ft²
    // regulator went 115 % off global stepping with one tier, and the
    // routing-step tails rang the pid-extran structure junctions (2026-12-20).
    //
    // The relaxation was swept rather than assumed: with tiering on, 1×, 4×,
    // 16×, 64× and unbounded gave 14.7 / 7.3 / 5.1 / 5.1 / 5.0 s at 7.2 / 7.2 /
    // 7.1 / 7.2 / 7.2 % mean agreement.
    if (tiered) {
        if (dt >= std::numeric_limits<double>::max() * 0.5)
            dt = 1.0e30;
        count_argmin();
        return dt;
    }
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (mesh_->node_kind[un] == kNodeVirtual)
            continue;
        // Algebraic junctions: no storage bound, but the ghost-feedback bound
        // above still applies. On this path (tiering not running) there is
        // nowhere to put it but the global step.
        if (!node_alg_.empty() && node_alg_[un]) {
            if (opts_.node_feedback_dt) {
                // A junction the implicit pass folds has no explicit
                // ghost-feedback loop left to bound — its head is a row of
                // the SPD system (slot program R2).
                if (press_edit && nodePressFolded(n))
                    continue;
                const double dt_n = algebraicNodeStableDt(n);
                if (dt_n < dt) {
                    dt = dt_n;
                    node_owns_dt = true;
                }
            }
            continue;
        }
        // Outfalls: head imposed, volume never integrated — nothing to bound
        // (mirrors nodeStableDt's skip, same rationale).
        if (mesh_->node_kind[un] == kNodeOutfall)
            continue;
        const double as = state_->node_surf_area[un];
        if (!(as > 0.0))
            continue;
        const int b = mesh_->node_face_ptr[un];
        const int e = mesh_->node_face_ptr[un + 1];
        for (int p = b; p < e; ++p) {
            const int f = mesh_->node_face_idx[static_cast<std::size_t>(p)];
            const auto uf = static_cast<std::size_t>(f);
            const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (cell < 0)
                continue;
            const auto uc = static_cast<std::size_t>(cell);
            if (!cell_active_[uc])
                continue;
            const double h = state_->cell_h[uc];
            if (h <= k::kDryDepth)
                continue;
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
            const double t = k::widthOfDepth(g, h);
            if (t <= 0.0)
                continue;
            const double c_wave = k::celerity(state_->cell_a[uc], t);
            const double dt_n = k::faceCflDt(opts_.cfl, as / t, cell_u_[uc], c_wave);
            if (dt_n < dt) {
                dt = dt_n;
                node_owns_dt = true;
            }
        }
    }

    if (dt >= std::numeric_limits<double>::max() * 0.5)
        dt = 1.0e30;
    count_argmin();
    return dt;
}

void ExplicitFvSolver::recountCensusArgmin() const noexcept {
    switch (census_argmin_) {
    case 1:
        ++dt_argmin_node_;
        break;
    case 2:
        ++dt_argmin_pressurized_;
        break;
    case 3:
        ++dt_argmin_band_;
        break;
    case 4:
        ++dt_argmin_free_;
        break;
    default:
        break;
    }
}

// ===========================================================================
// Species transport — forwarders to the shared kernels (phase E0)
// ===========================================================================
//
// The scalar reconstruction, Zalesak FCT flux limiting, and implicit
// dispersion bodies moved VERBATIM to
// transport/fvkernels/SpeciesTransportKernels.cpp so the standalone Eulerian
// ARD engine shares this exact implementation
// (plans/transport/EULERIAN_ARD_TRANSPORT_PLAN.md, D-UT1 as amended).
// This solver supplies its members through a non-owning view; behavior is
// bitwise-identical to the pre-move code.

transport::fvkernels::SpeciesKernelView ExplicitFvSolver::speciesKernelView() {
    transport::fvkernels::SpeciesKernelView v;
    v.mesh = mesh_;
    v.state = state_;
    v.scalar_scheme = opts_.scalar_scheme;
    v.limiter = opts_.limiter;
    v.dispersion = opts_.dispersion;
    v.hllc = hllc_;
    v.f_mass = &f_mass_;
    v.f_sstar = &f_sstar_;
    v.f_state_l = &f_state_l_;
    v.f_state_r = &f_state_r_;
    v.f_flux = &f_flux_;
    v.cell_u = &cell_u_;
    v.cell_active = &cell_active_;
    v.active_faces = &active_faces_;
    v.f_phi_l = &f_phi_l_;
    v.f_phi_r = &f_phi_r_;
    v.f_phi_flux = &f_phi_flux_;
    v.cell_slope = &cell_slope_;
    v.lo_flux = &lo_flux_;
    v.anti_flux = &anti_flux_;
    v.td = &td_;
    v.anew = &anew_;
    v.rplus = &rplus_;
    v.rminus = &rminus_;
    return v;
}

void ExplicitFvSolver::reconstructScalars(double dt) {
    transport::fvkernels::reconstructScalars(speciesKernelView(), dt);
}

// ===========================================================================
// Second-order state reconstruction (FV_ORDER 2)
// ===========================================================================

/**
 * @brief Limited linear slopes of the free surface and velocity per cell.
 *
 * @details MUSCL on (η, u) rather than on (A, Q). Two reasons, both structural:
 *
 *   * **Well-balancedness survives.** A lake at rest has η constant, so every
 *     slope is exactly zero and the second-order scheme degenerates to the
 *     first-order one — which §6.1 already proves is exact. Reconstructing A or
 *     h instead would give every cell on a sloping bed a non-zero slope at
 *     rest, and lake-at-rest would hold only to truncation error.
 *   * **The bed is not limited.** It is linear within a conduit, so its
 *     gradient is exact (`cell_dzdx`); depth at a face is then the difference
 *     of two separately reconstructed quantities, η and z, which is what keeps
 *     the two consistent.
 *
 * The companion piece is the centred bed source added in updateCells: at second
 * order the two faces of a cell see DIFFERENT reconstructed depths, so the
 * hydrostatic flux difference no longer vanishes at rest on its own.
 */
void ExplicitFvSolver::reconstructState() {
    perf::GatedTimer _pt(perf::sec_fv_reconstruct);
    const int nc = mesh_->n_cells();
    if (opts_.order < 2) {
        std::fill(cell_eta_slope_.begin(), cell_eta_slope_.end(), 0.0);
        std::fill(cell_u_slope_.begin(), cell_u_slope_.end(), 0.0);
        std::fill(cell_ho2_.begin(), cell_ho2_.end(), char{0});
        return;
    }

    // Admissibility. Linear reconstruction is only meaningful where the cell is
    // small compared with the scales it is reconstructing. The binding one here
    // is the BED: a cell whose ends differ in elevation by an appreciable
    // fraction of the water depth cannot carry a linear free surface across
    // itself, and extrapolating the bed to its faces gives a negative depth
    // upstream. Measured on a 6000 ft conduit meshed as ONE cell (COARSE mode,
    // 12 ft fall, ~2 ft deep): unguarded second order drove the steady
    // discharge from 300 cfs to 0. Cells that fail the test fall back to the
    // first-order path, which is exactly what the flag gates.
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double h = state_->cell_h[uc];
        const double fall = std::fabs(mesh_->cell_dzdx[uc]) * mesh_->cell_dx[uc];
        // TPA-flagged cells stay first-order: the HO2 bed source and slope
        // extrapolation evaluate free-surface geometry, which a pressurized
        // (possibly sub-atmospheric) cell no longer has (#156).
        cell_ho2_[uc] = (h > k::kDryDepth && fall < 0.5 * h && !tpaCell(uc)) ? char{1} : char{0};
    }

    for (int ch = 0; ch < mesh_->n_chains(); ++ch) {
        const int b = mesh_->chain_ptr[static_cast<std::size_t>(ch)];
        const int e = mesh_->chain_ptr[static_cast<std::size_t>(ch) + 1];
        for (int i = b; i < e; ++i) {
            const int c = mesh_->chain_cells[static_cast<std::size_t>(i)];
            const auto uc = static_cast<std::size_t>(c);
            // A cell without a stencil is FIRST order: not a second-order cell
            // with zero slopes. The latter still bed-extrapolated its face
            // depths under a flat surface and a flat velocity and still took
            // the centred bed source — a scheme of neither order. Ordinary
            // junctions end chains, so at one cell per conduit every cell was
            // one: on the SWASHES transcritical bump FV_ORDER 2 read l1 17.8 %
            // against 5.2 % at order 1, with MINMOD and VANLEER bit-identical
            // because no slope was ever limited (#229).
            if (i == b || i == e - 1 || !cell_active_[uc] || !cell_ho2_[uc]) {
                cell_eta_slope_[uc] = 0.0;
                cell_u_slope_[uc] = 0.0;
                cell_ho2_[uc] = 0;
                continue;
            }
            const int cm = mesh_->chain_cells[static_cast<std::size_t>(i - 1)];
            const int cp = mesh_->chain_cells[static_cast<std::size_t>(i + 1)];
            const auto um = static_cast<std::size_t>(cm);
            const auto up = static_cast<std::size_t>(cp);
            // A dry neighbour carries no usable state; falling back to first
            // order at the wet/dry front is what keeps the front positive.
            // Fully first order, as above: a thin film beside the front kept
            // on the second-order face path took a bed source its faces did
            // not balance, and the SWASHES Thacker bowl diverged on the dry
            // bank at -1000 to -2000 ft/s (#229).
            if (state_->cell_h[um] <= k::kDryDepth || state_->cell_h[up] <= k::kDryDepth ||
                state_->cell_h[uc] <= k::kDryDepth) {
                cell_eta_slope_[uc] = 0.0;
                cell_u_slope_[uc] = 0.0;
                cell_ho2_[uc] = 0;
                continue;
            }
            const double dm = 0.5 * (mesh_->cell_dx[um] + mesh_->cell_dx[uc]);
            const double dp = 0.5 * (mesh_->cell_dx[uc] + mesh_->cell_dx[up]);
            const double dirc = static_cast<double>(mesh_->chain_dir[static_cast<std::size_t>(i)]);
            const double dirm =
                static_cast<double>(mesh_->chain_dir[static_cast<std::size_t>(i - 1)]);
            const double dirp =
                static_cast<double>(mesh_->chain_dir[static_cast<std::size_t>(i + 1)]);

            // Deadband on the free-surface difference. eta is reconstructed
            // from the stored area, so a lake at rest carries ulp-level noise
            // in eta; without this the limiter turns that noise into a real
            // slope (superbee doubles it), the momentum equation integrates the
            // resulting face imbalance, and machine-precision lake-at-rest
            // decays over a long run. Same reasoning — and the same 1e-12 ft
            // threshold — as the 2D marcher's kEtaDeadband.
            const double d_eta_m = cell_eta_[uc] - cell_eta_[um];
            const double d_eta_p = cell_eta_[up] - cell_eta_[uc];
            if (std::fabs(d_eta_m) < k::kEtaDeadband && std::fabs(d_eta_p) < k::kEtaDeadband) {
                cell_eta_slope_[uc] = 0.0;
            } else {
                cell_eta_slope_[uc] = limitSlope(d_eta_m / dm, d_eta_p / dp, opts_.limiter) * dirc;
            }

            // u is ODD under an axis flip, so neighbours are brought into this
            // cell's frame before differencing.
            const double um_axis = cell_u_[um] * dirm * dirc;
            const double up_axis = cell_u_[up] * dirp * dirc;
            const double gm_u = (cell_u_[uc] - um_axis) / dm;
            const double gp_u = (up_axis - cell_u_[uc]) / dp;
            cell_u_slope_[uc] = limitSlope(gm_u, gp_u, opts_.limiter);
        }
    }
}

// ===========================================================================
// Face reconstruction + flux
// ===========================================================================

void ExplicitFvSolver::faceSide(int face, int cell, int node, double zstar, int dir,
                                double u_interior, k::FaceState& out, double& i1_raw,
                                double& z_side, bool measure_only) const {
    const auto uf = static_cast<std::size_t>(face);
    const FvGeometry* g = nullptr;
    double eta = 0.0, h_raw = 0.0, u = 0.0;
    z_side = 0.0;
    // Set when this side is a cell presented at its stored centred depth, so
    // the closure at h_raw is exactly what cacheClosure() holds for it.
    bool centred = false;
    std::size_t uc_cached = 0;
    // Set when this side is a ghost built from the node's own head (a vented
    // node's free surface), as opposed to a pass-through far cell or a
    // closed-end mirror: only that ghost takes the free-surface celerity cap.
    bool node_head_ghost = false;

    // The section this FACE reconstructs in — the same one for both sides, so
    // the Riemann problem is posed between states in a single geometry. It is
    // the cells' own section everywhere except at a width step between two
    // conduits (mesh.face_geom), where using each side's own section would
    // leave the step's wall exerting no force on the flow.
    //
    // That shared section belongs to a live splice. A node with its own head
    // poses a separate problem at each face, and there the average is wrong: a
    // 0.7 m + 0.191 m pair shares 0.446 m, so the big pipe drained through 40 %
    // of its area at its own velocity while the small one drew through a face
    // 5.5x its own (Bellinge G70F62Y and G80F66X, 2026-11-04: 96 % of a CSO
    // chamber's inflow flooded upstream, ±200 cfs in the small pipe).
    const int face_nd = mesh_->face_node[uf];
    const FvGeometry* gf = &mesh_->faceSection(
        face, face_nd >= 0 && !node_pass_.empty() &&
                  node_pass_[static_cast<std::size_t>(face_nd)] && algebraicActive(face_nd));

    if (cell >= 0) {
        const auto uc = static_cast<std::size_t>(cell);
        g = &mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        if (opts_.order < 2 || !cell_ho2_[uc]) {
            // First order: the cell-centred state, taken from the stored depth
            // rather than recomputed as eta - z_b. Those differ by an ulp, and
            // lake-at-rest is asserted at machine precision — recomputing it
            // here is enough to break §6.1.
            eta = cell_eta_[uc];
            h_raw = state_->cell_h[uc];
            u = static_cast<double>(dir) * cell_u_[uc];
            z_side = mesh_->cell_zb[uc];
            centred = true;
            uc_cached = uc;
        } else {
            // Extrapolate to the face along the cell's own axis. `half` is
            // signed: positive toward the cell's downstream end. The BED is
            // extrapolated with its exact gradient and the free surface with
            // its limited one, and the depth is their difference — which is
            // what keeps a lake at rest exactly balanced (zero eta slope leaves
            // h varying with the bed alone, as it must).
            const bool is_left = (mesh_->face_cl[uf] == cell);
            const double sgn = is_left ? static_cast<double>(mesh_->face_dir_l[uf])
                                       : -static_cast<double>(mesh_->face_dir_r[uf]);
            const double half = sgn * 0.5 * mesh_->cell_dx[uc];
            z_side = mesh_->cell_zb[uc] + mesh_->cell_dzdx[uc] * half;
            eta = cell_eta_[uc] + cell_eta_slope_[uc] * half;
            h_raw = std::max(0.0, eta - z_side);
            u = static_cast<double>(dir) * (cell_u_[uc] + cell_u_slope_[uc] * half);
        }
    } else {
        const int other = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
        const auto uo = static_cast<std::size_t>(other);
        g = &mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uo])];
        if (node >= 0) {
            // Node ghost: depth from the node head over the conduit invert at
            // this end, velocity extrapolated from the interior cell. Sending it
            // through the SAME Riemann solver as an interior face is what gives
            // wave reflection off the node, choking and supercritical approach
            // flow for free — instead of a dQ/dH linearization (plan §3.4).
            const auto und = static_cast<std::size_t>(node);
            eta = state_->node_head[und];
            h_raw = std::max(0.0, eta - mesh_->face_zb[uf]);
            u = u_interior;
            z_side = mesh_->face_zb[uf];
            node_head_ghost = true;
            // PASS-THROUGH junction: the ghost presents the FAR cell's full
            // centred state — surface, depth, bed — so together with the far
            // velocity (computeFaceFlux) the two node faces reproduce the
            // direct spliced face this pair replaces. Presenting the solved
            // node head at the node invert instead loses ~1 mm of head per
            // junction to split-Riemann dissipation, which a 199-junction
            // subcritical chain integrates into a 0.23 m backwater
            // (macdonald-long-sub L1 0.228 → 0.0064 with this treatment).
            if (!node_pass_.empty() && node_pass_[und] && algebraicActive(node)) {
                const int oc = face_far_[uf].cell;
                if (oc >= 0) {
                    const auto uoc = static_cast<std::size_t>(oc);
                    eta = cell_eta_[uoc];
                    h_raw = state_->cell_h[uoc];
                    z_side = mesh_->cell_zb[uoc];
                    node_head_ghost = false;
                }
            }
        } else {
            // Closed end (dead-end conduit, or a test wall): mirror the interior
            // state and reverse its velocity. The Riemann solver then returns
            // zero mass flux and the correct hydrostatic pressure — a reflecting
            // wall, rather than the dry-bed OUTflow a null ghost would produce.
            eta = cell_eta_[uo];
            h_raw = state_->cell_h[uo];
            u = -u_interior;
            z_side = mesh_->face_zb[uf];
        }
    }

    // measure_only asks for the reconstructed BED only — it is pass 1 of
    // computeFaceFlux, whose sole output is z* = max(z_L, z_R). Every z_side
    // branch above is arithmetic on stored bed values (cell_zb, the second-order
    // dzdx extrapolation, face_zb, or the pass-through far cell's bed), so the
    // geometry below is not needed: leaving it here cost two virtual
    // getAofY/getRofY-class evaluations per face side whose result the probe
    // pass discarded (its i1 out-param is written twice and never read).
    if (measure_only) {
        i1_raw = 0.0;
        out = k::FaceState{};
        return;
    }

    // TPA pressurized side (issue #156 Phase 4): the closure line extends to
    // hs < 0, so neither dry cutoff applies — the pipe is full of water at
    // (possibly sub-atmospheric) piezometric head. Which regime a SIDE uses:
    // a cell side follows its own cell's flag; a node ghost follows the
    // interior cell's flag when the node is SEALED (SUR_DEPTH > 0) — a vented
    // node's ghost carries hs = 0 by construction (plan §A3) unless its head
    // stands above the face's crown (below); a closed-end mirror ghost mirrors
    // the interior regime.
    //
    // Where a pressurization front crosses a cell on a slope, the two sides of
    // its higher face must still meet on one area-head relation. The flagged
    // cell is full at its centre, but its head at the raised face bed is below
    // that face's crown, beside a part-full neighbour or a vented node. On the
    // TPA line it showed a full pipe there, beside the neighbour's part-full
    // section at the same head, and HLL carried the area jump at the acoustic
    // speed as a standing flux. So such a cell shows its free-surface section
    // at that face, keeping its own TPA moment for the well-balanced
    // correction. A vented node's ghost whose head stands above the face's
    // crown, beside a flagged cell, likewise shows the slot line: the closure
    // table's slot carries a pressure term the TPA line leaves out. A flagged
    // cell below its own crown is a sealed or not yet vented column and keeps
    // the line (updateTpaFlags vents it). Without these, a storage drained by
    // a pipe whose crown at the storage stood above both heads filled from an
    // outfall 1 cm below its rim at 6.8 m3/s, the same pipe at rest held a
    // false step of 1 mm to 10 cm with the cell count, and a pumped force main
    // into a free outfall peaked 20 % under the slot closure (2026-12-21).
    bool tpa_side = false;
    bool free_side = false;
    if (tpa_) {
        const bool below_crown = eta - zstar < gf->y_full;
        if (cell >= 0) {
            const auto uct = static_cast<std::size_t>(cell);
            tpa_side = tpaCell(uct);
            if (tpa_side && below_crown && state_->cell_h[uct] >= g->y_full) {
                if (node >= 0) {
                    free_side = mesh_->node_sur_depth[static_cast<std::size_t>(node)] <= 0.0;
                } else {
                    const int nb =
                        (mesh_->face_cl[uf] == cell) ? mesh_->face_cr[uf] : mesh_->face_cl[uf];
                    free_side = nb >= 0 && !tpaCell(static_cast<std::size_t>(nb));
                }
            }
        } else {
            const int other2 = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (other2 >= 0) {
                const bool interior_tpa = tpaCell(static_cast<std::size_t>(other2));
                if (node >= 0) {
                    tpa_side = interior_tpa &&
                               (mesh_->node_sur_depth[static_cast<std::size_t>(node)] > 0.0 ||
                                !below_crown);
                } else {
                    tpa_side = interior_tpa;
                }
            }
        }
    }
    if (tpa_side && !free_side) {
        // Use the UNCLAMPED piezometric depth (eta − z_side): every h_raw
        // branch above floors at 0, which is wrong for a sub-atmospheric
        // column whose head can sit below the local invert.
        i1_raw = k::tpaI1OfDepth(*g, eta - z_side);
        const double h_star_t = eta - zstar; // signed; no clamp
        double a_t = k::tpaAreaOfDepth(*gf, h_star_t);
        if (a_t < k::kDryArea)
            a_t = k::kDryArea; // vacuum floor guard
        out.a = a_t;
        out.u = u;
        out.q = a_t * u;
        out.c = k::celerity(a_t, gf->t_slot); // acoustic celerity
        out.i1 = k::tpaI1OfDepth(*gf, h_star_t);
        out.press = (mixed_wave_ && mw_rh_) ? uint8_t{1} : uint8_t{0};
        return;
    }

    // i1_raw stays in the CELL's own section — it is the cell's true
    // hydrostatic moment, and the difference from the reconstructed one is the
    // correction that puts the balance back (computeFaceFlux).
    // ...and only a CELL side's is ever read: computeFaceFlux books the
    // Audusse correction as a cell source and drops a ghost side's i1_raw
    // (`(cl >= 0) ? … : 0.0`), so evaluating it there was pure waste — one
    // area and one I₁ per node face per flux, and per node-solve trial.
    if (free_side) {
        i1_raw = k::tpaI1OfDepth(*g, eta - z_side); // the cell's own TPA moment
    } else if (cell >= 0 && h_raw > k::kDryDepth) {
        if (centred) {
            i1_raw = cell_i1_[uc_cached]; // I₁(cell_h), cached at the write
        } else {
            // Second-order side: reconstructed depth, no cache — one locate.
            i1_raw = k::closureI1(g->closure_tbl, h_raw);
            perf::count(perf::n_fv_geom_i1);
        }
    } else {
        i1_raw = 0.0;
    }

    const double h_star = std::max(0.0, eta - zstar);
    if (h_star <= k::kDryDepth) {
        out = k::FaceState{};
        return;
    }
    // …while the reconstructed state is evaluated in the FACE's section, which
    // both sides share. Where they are the same section (every prismatic face)
    // this is the identical computation — and where the reconstructed depth IS
    // the stored depth (the higher-bed side, z* being its own bed), it is the
    // cached one: same function, same arguments, same bits.
    // Slot/free-surface interface treatment (OPENSWMM_FV_MIXED_WAVE, on by
    // default): a side standing in the slot is flagged so waveSpeeds can bound
    // the wave crossing into a free-surface neighbour by the bore speed. A
    // vented junction's own-head ghost never takes part (press 2): marked
    // free, a face whose cell side stands in the slot too (a whole tunnel
    // pressurized 50 m above the junction crowns) became a "slot/free" pair
    // and the bound cut the acoustic waves at every lateral junction — the
    // node solve then found no head below its ceiling, clamped at the rim
    // and booked 63 000 m³ of "flooding" at junctions whose published depth
    // never exceeded half their rim (Klaver Example_02, 2026-09-13). The
    // entrance lock the bound exists for lives at the INTERIOR slot/free
    // faces (measured: the bound alone releases it, a ghost celerity cap
    // alone does not). That cap — the vented ghost held to the free-surface
    // crown celerity — was removed the same day: with the ghost in the slot
    // and the cell beside it momentarily free it fed a 20× overloaded 0.5 ft
    // pipe through a near-upwind flux at 4.4 cfs, a 2× over-conveying limit
    // cycle. A sealed node's ghost carries the slot celerity like any side.
    auto finish = [&](k::FaceState& o) {
        if (!mixed_wave_)
            return;
        o.press = (mw_rh_ && !gf->is_open && h_star >= gf->y_full) ? uint8_t{1} : uint8_t{0};
        if (node_head_ghost && node >= 0 &&
            mesh_->node_sur_depth[static_cast<std::size_t>(node)] <= 0.0)
            o.press = mw_rh_ ? uint8_t{2} : uint8_t{0};
    };
    if (centred && gf == g && h_star == h_raw && !free_side) {
        out.a = cell_ah_[uc_cached];
        out.u = u;
        out.q = out.a * u;
        out.c = k::celerity(out.a, cell_t_[uc_cached]);
        out.i1 = cell_i1_[uc_cached];
        finish(out);
        return;
    }
    perf::count(perf::n_fv_geom_area);
    perf::count(perf::n_fv_geom_width);
    perf::count(perf::n_fv_geom_i1);
    // Fused: A, T and I₁ from one panel locate.
    const k::ClosureEval e = k::closureEval(gf->closure_tbl, h_star);
    out.a = e.a;
    out.u = u;
    out.q = e.a * u;
    out.c = k::celerity(e.a, e.t);
    out.i1 = e.i1;
    finish(out);
}

void ExplicitFvSolver::computeFluxes() {
    perf::GatedTimer _pt(perf::sec_fv_flux);
    const int n_act = static_cast<int>(active_faces_.size());

    perf::CounterBatch counters;
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(static) if (n_act >= kOmpMinFaces) private(counters)
#endif
    for (int a = 0; a < n_act; ++a)
        computeFaceFlux(active_faces_[static_cast<std::size_t>(a)]);
    total_flux_ += n_act;
}

void ExplicitFvSolver::computeFaceFlux(int f, bool mass_only, NodeFaceMemo* memo) {
    {
        const auto uf = static_cast<std::size_t>(f);
        const int cl = mesh_->face_cl[uf];
        const int cr = mesh_->face_cr[uf];
        const int nd = mesh_->face_node[uf];

        k::FaceState L, R;
        double i1l = 0.0, i1r = 0.0, zdummy = 0.0;
        if (memo != nullptr && memo->valid) {
            // A later trial head of one node solve: z*, the ghost velocity and the cell side
            // are the first trial's (NodeFaceMemo); only the ghost reads the node head.
            if (cl >= 0) {
                L = memo->cell;
                i1l = memo->i1_cell;
                faceSide(f, cr, nd, memo->zstar, mesh_->face_dir_r[uf], memo->u_int, R, i1r, zdummy,
                         false);
            } else {
                faceSide(f, cl, nd, memo->zstar, mesh_->face_dir_l[uf], memo->u_int, L, i1l, zdummy,
                         false);
                R = memo->cell;
                i1r = memo->i1_cell;
            }
        } else {
            // Whether the node is presenting its two faces to each other (see
            // faceSide): the ghost's bed and velocity below follow from it.
            const bool pass = nd >= 0 && !node_pass_.empty() &&
                              node_pass_[static_cast<std::size_t>(nd)] && algebraicActive(nd);

            // Pass 1: resolve each side's reconstructed bed, so the hydrostatic
            // z* = max(z_L, z_R) is built from the values the flux will actually
            // use. At first order these are the cell-centred beds and this is a
            // no-op; at second order taking z* from the cell CENTRES instead would
            // reintroduce the very imbalance the reconstruction removes.
            k::FaceState probe;
            double zl = 0.0, zr = 0.0, i1probe = 0.0;
            if (cl >= 0 && cr >= 0 &&
                (opts_.order < 2 || (!cell_ho2_[static_cast<std::size_t>(cl)] &&
                                     !cell_ho2_[static_cast<std::size_t>(cr)]))) {
                // Centred physical sides use exactly these stored beds. Resolve
                // them without traversing the general ghost/geometry path twice.
                zl = mesh_->cell_zb[static_cast<std::size_t>(cl)];
                zr = mesh_->cell_zb[static_cast<std::size_t>(cr)];
            } else if (opts_.order < 2) {
                // First order with a ghost side: the probe below would return
                // the cell side's stored bed and, for the ghost, the face bed
                // or the far cell's bed through a pass-through junction. Read
                // them here instead of making the two calls.
                const int oc = pass ? face_far_[uf].cell : -1;
                const double z_ghost =
                    (oc >= 0) ? mesh_->cell_zb[static_cast<std::size_t>(oc)] : mesh_->face_zb[uf];
                zl = (cl >= 0) ? mesh_->cell_zb[static_cast<std::size_t>(cl)] : z_ghost;
                zr = (cr >= 0) ? mesh_->cell_zb[static_cast<std::size_t>(cr)] : z_ghost;
            } else {
                faceSide(f, cl, nd, 0.0, mesh_->face_dir_l[uf], 0.0, probe, i1probe, zl, true);
                faceSide(f, cr, nd, 0.0, mesh_->face_dir_r[uf], 0.0, probe, i1probe, zr, true);
            }
            const double zstar = std::max(zl, zr);

            // The ghost inherits the interior cell's velocity, expressed in the
            // face frame — resolve it first, regardless of which side the node is on.
            const int interior = (cl >= 0) ? cl : cr;
            double u_int = (interior >= 0)
                               ? static_cast<double>((cl >= 0) ? mesh_->face_dir_l[uf]
                                                               : mesh_->face_dir_r[uf]) *
                                     cell_u_[static_cast<std::size_t>(interior)]
                               : 0.0;

            // PASS-THROUGH junction: the ghost carries the FAR cell's velocity —
            // the water that actually arrives through the node — instead of its
            // own side's, which never transmitted momentum across the interface
            // (bump-subcritical L1 0.105 → 0.008 with this treatment; see the
            // matching depth/bed presentation in faceSide).
            if (pass) {
                const FaceFar& far = face_far_[uf];
                if (far.carries_u) {
                    // Through-flow continuity: inflow at the far face is outflow
                    // here; map the far cell's velocity from its face frame into
                    // this one.
                    u_int = far.ufac * cell_u_[static_cast<std::size_t>(far.cell)];
                }
            }

            faceSide(f, cl, nd, zstar, mesh_->face_dir_l[uf], u_int, L, i1l, zdummy, false);
            faceSide(f, cr, nd, zstar, mesh_->face_dir_r[uf], u_int, R, i1r, zdummy, false);
            if (memo != nullptr) {
                memo->valid = true;
                memo->zstar = zstar;
                memo->u_int = u_int;
                memo->cell = (cl >= 0) ? L : R;
                memo->i1_cell = (cl >= 0) ? i1l : i1r;
            }
        }

        // A ghost built from the node's own head (not a pass-through far cell, not a closed end)
        // carries the cell side's discharge where the inherited velocity would carry it
        // supercritically into the node at the node's greater depth (k::ghostKeepsDischarge).
        if (nd >= 0 && (cl < 0 || cr < 0) &&
            !(!node_pass_.empty() && node_pass_[static_cast<std::size_t>(nd)] &&
              algebraicActive(nd) && face_far_[uf].cell >= 0)) {
            if (cl < 0)
                k::ghostKeepsDischarge(L, R, -1.0);
            else
                k::ghostKeepsDischarge(R, L, 1.0);
        }

        // Mass-only trial (plan Phase 1c): the algebraic node solve reads back
        // f_mass_ alone per trial head. Same reconstruction, same wave speeds,
        // same gate and culvert decisions — riemannMassFlux is bit-identical to
        // riemannFlux().mass — so the residual sequence, hence the root and the
        // final full flux, are unchanged; what is skipped is the momentum flux,
        // the contact speed, the Audusse corrections and ~130 bytes of stores.
        if (mass_only) {
            double mass = k::riemannMassFlux(L, R);
            const uint8_t gate_m = mesh_->face_gate[uf];
            if (gate_m != 0 && ((mass > 0.0 && (gate_m & 1u)) || (mass < 0.0 && (gate_m & 2u))))
                mass = 0.0;
            const int cvr_m = mesh_->face_culvert[uf];
            if (cvr_m >= 0 && mass > 0.0 && nd >= 0) {
                const auto ucv = static_cast<std::size_t>(cvr_m);
                const FvGeometry& gc =
                    mesh_->geom[static_cast<std::size_t>(mesh_->conduit_section[ucv])];
                const double head =
                    state_->node_head[static_cast<std::size_t>(nd)] - mesh_->face_zb[uf];
                double dqdh = 0.0;
                const double q_cap = hydkernels::culvertInflow(
                    mass, head, gc.y_full, gc.xs.a_full, mesh_->conduit_slope[ucv],
                    mesh_->conduit_culvert_curve[ucv], mesh_->conduit_culvert_mitered[ucv] != 0,
                    dqdh);
                if (q_cap < mass) {
                    mass = q_cap;
                    inlet_control_[ucv] = 1;
                }
            }
            if (nd >= 0 && forcing_ && forcing_->node_source_max && nd < forcing_->n_nodes) {
                const double cap = forcing_->node_source_max[nd];
                if (cl < 0 && mass > cap)
                    mass = cap;
                if (cr < 0 && mass < -cap)
                    mass = -cap;
            }
            f_mass_[uf] = mass;
            return;
        }

        k::FaceFlux fl = k::riemannFlux(L, R);

        // Non-prismatic pass-through junction — RESOLVED 2026-08-13 by giving
        // the face its own section (mesh.face_geom, see faceSide). Both sides
        // of a width step are now reconstructed in ONE shared section, so the
        // pair poses a single well-posed Riemann problem and the per-side
        // hydrostatic correction below IS the wall-pressure term.
        //
        // The earlier additive closures failed because they were bolted onto a
        // flux that was ill-posed to begin with: each side was reconstructed in
        // its OWN geometry, so no added term could fix it and each one
        // double-counted (p2d-sub-short nx=20: splice-only l1 0.186, plus
        // convective ½Q̂²Δ(1/A) → 0.313, plus wall-pressure ½gΔI1(h̄) → 0.286).
        // With the shared face section instead, the SWASHES §3.5 family goes
        // from l1 5.4-16.5% to 0.17-0.60% and the jump on p2d-jump-long lands
        // within half a cell (7.50 m → 0.50 m). Prismatic decks are
        // bit-identical: there the face section IS the cells' section.

        // Flap gate. A check valve, not a wall: the face stays open while the
        // flux runs the permitted way and closes the instant it would reverse.
        // Closing it means MIRRORING the interior state across the face — equal
        // depth, reversed velocity — which is the standard reflective boundary:
        // it returns exactly zero mass flux and leaves the interior side its
        // own hydrostatic pressure, so the gate holds water back without
        // inventing momentum. Zeroing f_mass alone would leave a momentum flux
        // the closed gate never transmits.
        const uint8_t gate = mesh_->face_gate[uf];
        if (gate != 0 && ((fl.mass > 0.0 && (gate & 1u)) || (fl.mass < 0.0 && (gate & 2u)))) {
            if (cl < 0) {
                L = R;
                L.u = -R.u;
                L.q = -R.q;
            } else {
                R = L;
                R.u = -L.u;
                R.q = -L.q;
            }
            fl = k::riemannFlux(L, R);
            fl.mass = 0.0; // exact, not merely symmetric to rounding
        }

        // Culvert inlet control (FHWA HEC-5). Applied HERE, as a cap on the
        // inflow crossing the culvert's upstream face, rather than by
        // overwriting links.flow after the fact: publishFv books the node
        // ledger from these very fluxes, so a post-hoc rewrite left the
        // reported flow and the continuity balance describing different runs.
        //
        // a_full is the PER-BARREL area while the flux is the aggregate
        // section, which reproduces legacy culvert.c exactly — it likewise
        // compares Link.newFlow against a per-barrel capacity.
        const int cvr = mesh_->face_culvert[uf];
        if (cvr >= 0 && fl.mass > 0.0 && nd >= 0) {
            const auto ucv = static_cast<std::size_t>(cvr);
            const FvGeometry& gc =
                mesh_->geom[static_cast<std::size_t>(mesh_->conduit_section[ucv])];
            const double head =
                state_->node_head[static_cast<std::size_t>(nd)] - mesh_->face_zb[uf];
            double dqdh = 0.0;
            const double q_cap = hydkernels::culvertInflow(
                fl.mass, head, gc.y_full, gc.xs.a_full, mesh_->conduit_slope[ucv],
                mesh_->conduit_culvert_curve[ucv], mesh_->conduit_culvert_mitered[ucv] != 0, dqdh);
            if (q_cap < fl.mass) {
                // Inlet control means the INLET is the control section, so the
                // face becomes a prescribed-discharge boundary and its flux is
                // the physical flux at that discharge, F = [Q, Q²/A + g·I₁],
                // evaluated on the upwind (node-side) state. Scaling the
                // Riemann flux instead is not self-consistent: scaling
                // momentum with mass strips the pressure that resists the
                // flow (a 58 ft/s startup spike), and leaving momentum alone
                // strips nothing and gives 151 ft/s.
                const k::FaceState& up = (cl < 0) ? L : R;
                const double a_up = (up.a > k::kDryArea) ? up.a : k::kDryArea;
                fl.mass = q_cap;
                fl.mom = q_cap * q_cap / a_up + k::kGravity * up.i1;
                inlet_control_[static_cast<std::size_t>(cvr)] = 1;
            }
        }

        if (nd >= 0 && forcing_ && forcing_->node_source_max && nd < forcing_->n_nodes) {
            const double cap = forcing_->node_source_max[nd];
            const double accepted = cl < 0 ? std::min(fl.mass, cap) : std::max(fl.mass, -cap);
            if (accepted != fl.mass) {
                // A limited stage becomes a prescribed-discharge boundary;
                // retain hydrostatic pressure when its donor runs dry.
                const auto& up = cl < 0 ? L : R;
                fl.mass = accepted;
                fl.mom = accepted * accepted / std::max(up.a, k::kDryArea) + k::kGravity * up.i1;
            }
        }
        f_mass_[uf] = fl.mass;
        f_mom_[uf] = fl.mom;
        f_state_l_[uf] = L;
        f_state_r_[uf] = R;
        // Species-only stores (plan Phase 1g): the contact speed and the whole
        // flux record are read by the transport kernels alone (the implicit
        // head update only WRITES them, to keep the species copies coherent),
        // so a run without species skips the 48 bytes per face flux. The face
        // STATES stay: the degree-1 fallback and the implicit view read them.
        if (state_->n_species > 0) {
            f_sstar_[uf] = fl.sstar;
            f_flux_[uf] = fl;
        }
        // Audusse well-balanced correction — a CELL source, so it exists only
        // on sides that are cells.
        f_corr_l_[uf] = (cl >= 0) ? k::kGravity * (i1l - L.i1) : 0.0;
        f_corr_r_[uf] = (cr >= 0) ? k::kGravity * (i1r - R.i1) : 0.0;
    }
}

// ===========================================================================
// Positivity limiting
// ===========================================================================

double ExplicitFvSolver::algebraicAvailableWater(std::size_t node, double dt, double pending,
                                                 const std::vector<double>& cell_scales) const {
    double volume = state_->node_volume[node] + std::min(0.0, node_carry_[node]) + pending;
    if (forcing_)
        volume += dt * (nodeLateral(*forcing_, node) + node_qstruct_[node] + nodeQDummy(node));
    for (int p = mesh_->node_face_ptr[node]; p < mesh_->node_face_ptr[node + 1]; ++p) {
        const auto f = static_cast<std::size_t>(mesh_->node_face_idx[p]);
        const double incoming = mesh_->node_face_sign[p] * f_mass_[f];
        if (incoming <= 0)
            continue;
        const int c = mesh_->face_cl[f] >= 0 ? mesh_->face_cl[f] : mesh_->face_cr[f];
        volume += dt * incoming * (c >= 0 ? cell_scales[c] : 1.0);
    }
    return std::max(0.0, volume);
}

void ExplicitFvSolver::limitPositivity(double dt) {
    perf::GatedTimer _pt(perf::sec_fv_positivity);
    const int nc = mesh_->n_cells();
    const int nn = mesh_->n_nodes();
    static thread_local std::vector<double> out_cell, out_node;
    out_cell.assign(static_cast<std::size_t>(nc), 0.0);
    out_node.assign(static_cast<std::size_t>(nn), 0.0);

    for (const int f : active_faces_) {
        const auto uf = static_cast<std::size_t>(f);
        // An implicit pressure solve may have replaced the Riemann flux.
        // Bound that final shared flux too, before either domain integrates it.
        const int nd = mesh_->face_node[uf];
        if (nd >= 0 && forcing_ && forcing_->node_source_max && nd < forcing_->n_nodes) {
            const double cap = forcing_->node_source_max[nd];
            const bool left = mesh_->face_cl[uf] < 0;
            const double accepted = left ? std::min(f_mass_[uf], cap) : std::max(f_mass_[uf], -cap);
            if (accepted != f_mass_[uf]) {
                const auto& up = left ? f_state_l_[uf] : f_state_r_[uf];
                f_mass_[uf] = accepted;
                f_mom_[uf] =
                    accepted * accepted / std::max(up.a, k::kDryArea) + k::kGravity * up.i1;
                if (state_->n_species > 0) {
                    f_flux_[uf].mass = f_mass_[uf];
                    f_flux_[uf].mom = f_mom_[uf];
                }
            }
        }
        const double fa = f_mass_[uf];
        if (fa == 0.0)
            continue;
        if (fa > 0.0) { // exporting side is L
            if (mesh_->face_cl[uf] >= 0)
                out_cell[static_cast<std::size_t>(mesh_->face_cl[uf])] += fa;
            else if (mesh_->face_node[uf] >= 0)
                out_node[static_cast<std::size_t>(mesh_->face_node[uf])] += fa;
        } else { // exporting side is R
            if (mesh_->face_cr[uf] >= 0)
                out_cell[static_cast<std::size_t>(mesh_->face_cr[uf])] -= fa;
            else if (mesh_->face_node[uf] >= 0)
                out_node[static_cast<std::size_t>(mesh_->face_node[uf])] -= fa;
        }
    }

    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (out_cell[uc] <= 0.0) {
            out_cell[uc] = 1.0;
            continue;
        }
        out_cell[uc] =
            k::positivityScale(state_->cell_a[uc] * mesh_->cell_dx[uc], out_cell[uc], dt);
    }
    if (forcing_ && std::any_of(mesh_->struct_is_dummy.begin(), mesh_->struct_is_dummy.end(),
                                [](auto v) { return v != 0; }))
        refreshDummyFlows(
            dt, *forcing_,
            [&](std::size_t node) {
                double volume = 0;
                for (int p = mesh_->node_face_ptr[node]; p < mesh_->node_face_ptr[node + 1]; ++p) {
                    int f = mesh_->node_face_idx[p],
                        c = mesh_->face_cl[f] >= 0 ? mesh_->face_cl[f] : mesh_->face_cr[f];
                    double q = mesh_->node_face_sign[p] * f_mass_[f];
                    volume += q * dt * (q > 0 && c >= 0 ? out_cell[c] : 1.0);
                }
                return volume;
            },
            false);
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (out_node[un] <= 0.0) {
            out_node[un] = 1.0;
            continue;
        }
        // A prescribed stage is an external reservoir, not a finite node
        // inventory. Its accepted exchange funds inflow to the network.
        if (forcing_ && forcing_->node_fixed_head && std::isfinite(forcing_->node_fixed_head[un])) {
            out_node[un] = 1.0;
            continue;
        }
        // An algebraic junction is an interface: the water its faces carry
        // lives in the cells (whose own positivity still guards it), not in a
        // node bucket. Capping the draw at the bucket's volume is exactly the
        // artificial transshipment bound this mode exists to remove.
        if (algebraicActive(n)) {
            // A zero-storage interface can pass incoming water immediately,
            // but cannot finance outgoing flux with a negative carry.
            out_node[un] = conservative_node_balance_
                               ? k::positivityScale(algebraicAvailableWater(un, dt, 0.0, out_cell),
                                                    out_node[un], dt)
                               : 1.0;
            continue;
        }
        const double scale =
            k::positivityScale(state_->node_volume[un] - pondBase(un), out_node[un], dt);
        if (scale < 1.0 && pondBase(un) > 0.0)
            pond_refused_[un] += (1.0 - scale) * out_node[un] * dt; // see updateNodes
        out_node[un] = scale;
    }

    for (const int f : active_faces_) {
        const auto uf = static_cast<std::size_t>(f);
        const double fa = f_mass_[uf];
        if (fa == 0.0)
            continue;
        double s;
        if (fa > 0.0) {
            s = (mesh_->face_cl[uf] >= 0)
                    ? out_cell[static_cast<std::size_t>(mesh_->face_cl[uf])]
                    : ((mesh_->face_node[uf] >= 0)
                           ? out_node[static_cast<std::size_t>(mesh_->face_node[uf])]
                           : 1.0);
        } else {
            s = (mesh_->face_cr[uf] >= 0)
                    ? out_cell[static_cast<std::size_t>(mesh_->face_cr[uf])]
                    : ((mesh_->face_node[uf] >= 0)
                           ? out_node[static_cast<std::size_t>(mesh_->face_node[uf])]
                           : 1.0);
        }
        if (s < 1.0) {
            // The IDENTICAL scaled flux updates both incident volumes, so
            // conservation is untouched by the limiter.
            f_mass_[uf] *= s;
            f_mom_[uf] *= s;
        }
    }
}

// ===========================================================================
// Semi-implicit node coupling (plan §7B.1)
// ===========================================================================

void ExplicitFvSolver::relaxNodeFluxes(double dt, const FvStepForcing& forcing) {
    perf::GatedTimer _pt(perf::sec_fv_nodesolve);
    all_faces_live_ = true; // global path: every face was just computed
    const int nn = mesh_->n_nodes();
    const auto& fold = press_.foldedNodes();
    const bool have_fold = press_step_ && !fold.empty();
    node_solve_list_.clear();
    for (int n = 0; n < nn; ++n) {
        // A junction the implicit pass folds is a ROW of the SPD head
        // system — solving or damping it here would overwrite the very
        // fluxes the solve is about to own (slot program R2).
        if (have_fold && fold[static_cast<std::size_t>(n)])
            continue;
        node_solve_list_.push_back(n);
    }
    solveNodes(node_solve_list_, [&](int) { return dt; }, forcing);
}

// Phase 3d: the node solves in parallel. Every node's solve reads cell state
// and its own incident faces and writes only those faces and its own head
// (a pass-through ghost reads the FAR CELL, never another node), so the
// nodes are independent and the result is bit-identical in any order and at
// any thread count. Private counter batches retain exact operation counts
// without contended increments in the inner loops. Dynamic schedule: a
// junction's cost varies with its bracket expansion (1 to ~80 residuals).
template <class DtOf>
void ExplicitFvSolver::solveNodes(const std::vector<int>& nodes, DtOf&& dt_of,
                                  const FvStepForcing& forcing) {
    // Split by cost. A pass-through junction (node_pass_) takes the degree-2
    // shortcut inside solveAlgebraicNode — an average of two surfaces — and a
    // storage node's relaxation is one pass over its faces; only a junction
    // that actually runs the bracketed root solve (~10 face fluxes, up to ~80
    // residuals) is worth a thread. Measured on TwinOaks (5084 pipes, 96 %
    // pass-through): forking all 5000 nodes per substep cost more than the
    // solves it distributed (+30 s at 8 threads on a 129 s run).
    // Solver members, NOT thread_local scratch: the heavy list is read by
    // every thread of the parallel loop below (a thread_local would hand each
    // worker its own, empty, copy).
    std::vector<int>& heavy = node_heavy_;
    std::vector<int>& light = node_light_;
    heavy.clear();
    light.clear();
    const bool have_pass = !node_pass_.empty();
    for (const int n : nodes) {
        const auto un = static_cast<std::size_t>(n);
        const bool fixed = forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un]);
        if (!fixed && algebraicActive(n) && !(have_pass && node_pass_[un]))
            heavy.push_back(n);
        else
            light.push_back(n);
    }
    for (const int n : light) {
        // The algebraic solve is not a relaxation. Storage nodes (and demoted
        // ponding junctions) get the semi-implicit correction.
        if (algebraicActive(n))
            solveAlgebraicNode(n, dt_of(n), forcing);
        else
            relaxOneNode(n, dt_of(n), forcing);
    }
    const int nh = static_cast<int>(heavy.size());
    // An explicit branch, not an `if` clause on the pragma: a parallel region
    // that the clause disables still enters the runtime, and this loop runs
    // once per tier firing — 13 M times on the 5-day East Boston deck, where
    // the clause form cost 30 % of the run at ONE thread.
#ifdef SWMM_USE_OPENMP
    if (nh >= kOmpMinNodes && omp_get_max_threads() > 1) {
        perf::CounterBatch counters;
#pragma omp parallel for schedule(dynamic, 2) private(counters)
        for (int i = 0; i < nh; ++i)
            solveAlgebraicNode(heavy[static_cast<std::size_t>(i)],
                               dt_of(heavy[static_cast<std::size_t>(i)]), forcing);
        return;
    }
#endif
    for (int i = 0; i < nh; ++i)
        solveAlgebraicNode(heavy[static_cast<std::size_t>(i)],
                           dt_of(heavy[static_cast<std::size_t>(i)]), forcing);
}

void ExplicitFvSolver::relaxOneNode(int n, double dt, const FvStepForcing& forcing) {
    const auto un = static_cast<std::size_t>(n);
    if (mesh_->node_kind[un] == kNodeVirtual)
        return;
    // A prescribed head has no continuity equation to damp — the stage is
    // imposed and the exchange is whatever the Riemann solver produced.
    if (forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un]))
        return;
    if (!(state_->node_surf_area[un] > 0.0))
        return;
    // A dummy-drain node has no head to relax toward: the pass-through removes
    // exactly what arrives, so its continuity residual — the numerator of the
    // correction below — is identically zero. Computing it anyway would only
    // add a spurious resistance at the incident faces and turn a free-drainage
    // boundary into a mild backwater.
    if (!mesh_->node_dummy_drain.empty() && mesh_->node_dummy_drain[un])
        return;

    const int b = mesh_->node_face_ptr[un];
    const int e = mesh_->node_face_ptr[un + 1];

    const double q_lat = nodeLateral(forcing, un) + node_qstruct_[un] + nodeQDummy(un);
    // ONE correction, with the characteristic resistance √(g·A·T), the node
    // surface area and the face fluxes all frozen at the head the substep
    // started from. Exact for the linearized problem — the residual after it
    // is identically zero. The real problem's nonlinearity is what a fine LTS
    // tier resolves; iterating this correction instead (FV_NODE_PICARD) was
    // retired with a recorded negative result (4987f552).
    const double h0 = state_->node_head[un];

    // Σ ∂F/∂H over the incident faces, from the characteristic relation
    // for a simple wave: |dQ/dH| = gA/c = √(g·A·T) at the ghost state.
    // Always a RESISTANCE — raising the head drives more out and lets
    // less in, on either side of the face — so the denominator below
    // can only grow, and the correction can only damp.
    double sum_f = 0.0, resist = 0.0;
    for (int p = b; p < e; ++p) {
        const auto up = static_cast<std::size_t>(p);
        const int f = mesh_->node_face_idx[up];
        const auto uf = static_cast<std::size_t>(f);
        sum_f += mesh_->node_face_sign[up] * f_mass_[uf];
        relax_beta_[uf] = 0.0;

        const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
        if (cell < 0)
            continue;
        const auto uc = static_cast<std::size_t>(cell);
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        const double hg = h0 - mesh_->face_zb[uf];
        if (hg <= k::kDryDepth)
            continue;
        perf::count(perf::n_fv_geom_area);
        perf::count(perf::n_fv_geom_width);
        const double ag = k::areaOfDepth(g, hg);
        const double tg = k::widthOfDepth(g, hg);
        if (ag <= k::kDryArea || tg <= 0.0)
            continue;
        // β = √(gAT) per face, kept for pass 2 — the same geometry used to be
        // evaluated a second time there to produce this same number.
        const double beta = std::sqrt(k::kGravity * ag * tg);
        relax_beta_[uf] = beta;
        resist += beta;
    }
    if (resist <= 0.0)
        return;

    const double as = state_->node_surf_area[un];
    double dh = dt * (sum_f + q_lat) / (as + dt * resist);
    // A node that cannot pond stops rising at its ceiling (applyNodeCapacity)
    // and spills the rest, so the faces must not see a head above it. An
    // uncapped rise pushed the surplus out through the faces instead, by a
    // share dt·resist / (as + dt·resist) that grows with the step: a small
    // storage flooding 1 cm above its outfall lost 14 % of its flood volume to
    // the step under global stepping and 43 % under LTS, whose coarse node tier
    // takes the longer step (Bellinge G71F320, 2026-12-20).
    const double full = mesh_->node_full_depth[un];
    if (dh > 0.0 && full > 0.0 && !mesh_->node_can_pond[un]) {
        const double ceiling = mesh_->node_invert[un] + full + mesh_->node_sur_depth[un];
        dh = std::min(dh, std::max(0.0, ceiling - h0));
    }
    if (dh == 0.0)
        return;

    // Write the correction into f_mass_ — the ONE array both the cell
    // update and the node update read. That is what keeps mass
    // conservation exact: whatever the correction does, the two sides
    // of every face see the same number.
    for (int p = b; p < e; ++p) {
        const auto up = static_cast<std::size_t>(p);
        const int f = mesh_->node_face_idx[up];
        const auto uf = static_cast<std::size_t>(f);
        // β = −sign·√(gAT): the node on a face's LEFT exports on a
        // positive flux, the node on its RIGHT imports, and raising the
        // head opposes the import in both cases. √(gAT) is the value pass 1
        // evaluated for this face (zero for every face it skipped).
        const double a = relax_beta_[uf];
        if (a <= 0.0)
            continue;
        f_mass_[uf] += -mesh_->node_face_sign[up] * a * dh;
    }
}

// ===========================================================================
// Unsteady friction (issue #156)
// ===========================================================================

// Precompute the convective UF term c·sgn(Vⁿ)·|∂V/∂x|ⁿ per cell from the
// CURRENT (pre-update) cell_u_/state snapshot, so the parallel update loops
// never read a mid-update neighbor. Stencil is same-conduit only: within one
// conduit every cell shares the conduit frame, while across virtual-junction
// splices and node faces the frames may oppose (face_dir_l/r flips), so the
// stencil degrades to one-sided/own there — slightly diffusive at splices,
// never sign-wrong. Wave celerity is regime-consistent by construction:
// kernels::celerity(A, T) delivers √(gA/T), which above the crown is the slot
// (acoustic) celerity because T = t_slot — exactly the paper's Eq. (12).
void ExplicitFvSolver::computeUfGradients(const std::vector<int>* cells) {
    const int nc = mesh_->n_cells();
    auto grad_for = [&](int c) {
        const auto uc = static_cast<std::size_t>(c);
        uf_grad_[uc] = 0.0;
        if (!cell_active_[uc])
            return;
        const double h = state_->cell_h[uc];
        if (h <= k::kDryDepth)
            return;
        const double u = cell_u_[uc];
        if (u == 0.0)
            return;

        const int cond = mesh_->cell_conduit[uc];
        const double dx_c = mesh_->cell_dx[uc];
        double uL = u, uR = u, dsum = 0.0;
        const int faces[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
        const int8_t sides[2] = {mesh_->cell_side0[uc], mesh_->cell_side1[uc]};
        for (int e = 0; e < 2; ++e) {
            const auto uf = static_cast<std::size_t>(faces[e]);
            // sides==0: this cell is the face's LEFT cell -> neighbor right.
            const int nb = (sides[e] == 0) ? mesh_->face_cr[uf] : mesh_->face_cl[uf];
            if (nb < 0)
                continue; // node face
            const auto unb = static_cast<std::size_t>(nb);
            if (mesh_->cell_conduit[unb] != cond)
                continue; // VJ splice
            const double d = 0.5 * (dx_c + mesh_->cell_dx[unb]);
            if (sides[e] == 0) {
                uR = cell_u_[unb];
                dsum += d;
            } else {
                uL = cell_u_[unb];
                dsum += d;
            }
        }
        if (dsum <= 0.0)
            return;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        // Regime-consistent wave speed (issue #156 P5b — same rule as the
        // dt census and the implicit storage width): a FLAGGED cell's h is
        // the SIGNED slot-line depth, and the free-surface table width is
        // wrong at every h off the slot band (at 0 < h < y_crown it is the
        // free width, ~1e5 × t_slot at study celerities, and the resulting
        // c_wave drives the Vitkovsky term unstable — e4 × TPA + UF NaN'd at
        // the reflected surge once the P5b refresh made regime-true h
        // reachable there). A flagged cell's celerity is the constant
        // acoustic value from the slot width at ANY h.
        const double c_wave = tpaCell(uc) ? k::celerity(state_->cell_a[uc], g.t_slot)
                                          : k::celerity(state_->cell_a[uc], k::widthOfDepth(g, h));
        const double sgn = (u > 0.0) ? 1.0 : -1.0;
        uf_grad_[uc] = c_wave * sgn * std::fabs((uR - uL) / dsum);
    };
    if (cells) {
        for (const int c : *cells)
            grad_for(c);
    } else {
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(dynamic, 64) if (nc >= kOmpMinCells)
#endif
        for (int c = 0; c < nc; ++c)
            grad_for(c);
    }
}

// ===========================================================================
// TPA regime flags (issue #156 Phase 4)
// ===========================================================================
// Once per substep, BEFORE reconstruction (TPA plan §A2 — not per RK stage,
// so both Heun stages see one operator). Entry (FS→P) is unconditional at
// A ≥ a_crown (the cell filled through the taper). Exit (P→FS) requires
// ΔA at/below the crown area (with an ε-hysteresis band, gate A-G2) AND
// atmosphere contact this step. Contact rule — air is not modeled, so any
// free surface is atmospheric (the paper's own assumption): an unsealed node
// face (SURCHARGE_DEPTH == 0; virtual junctions never reach the node set and
// are sealed splices by construction, plan §2.2(6)), or a face neighbor that
// was free-surface last step. Transitions read the PREVIOUS flags and levels via
// the tpa_scratch_ and tpa_eta_scratch_ snapshots, so the pass is
// order-independent and parallel-safe: a neighbor that changes regime in this
// pass rewrites its own level, which the vent test must not see (it did before
// 2026-12-04, so the serial order, and the thread split above kOmpMinCells,
// decided some vent tests at a pressurization front).
void ExplicitFvSolver::updateTpaFlags(const std::vector<int>* due) {
    const int nc = due ? static_cast<int>(due->size()) : mesh_->n_cells();
    tpa_scratch_ = state_->cell_tpa;
    tpa_eta_scratch_ = cell_eta_;
    using k::kEpsHead; // ft — FUDGE-scale hysteresis (FvKernels.hpp)
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(static) if (nc >= kOmpMinCells)
#endif
    for (int i = 0; i < nc; ++i) {
        const int c = due ? (*due)[static_cast<std::size_t>(i)] : i;
        const auto uc = static_cast<std::size_t>(c);
        // An inactive cell is SKIPPED, not mutated (issue #156 R4a): the old
        // `cell_tpa = 0` write here destroyed the seal of any flagged cell
        // the compaction predicate missed. With the rebuild seed keeping
        // flagged cells active, a flagged inactive cell no longer exists —
        // and if one ever does, silently unsealing it is the worst response.
        if (!cell_active_[uc])
            continue;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        if (g.is_open) {
            state_->cell_tpa[uc] = 0;
            continue;
        }
        const double a = state_->cell_a[uc];
        // Atmosphere contact of THIS cell (the exit rule's vent test): an
        // unsealed node face whose water level sits below the pipe crown at
        // that face, or a free-surface neighbor whose level sits below the
        // shared crown.
        auto ventedCell = [&]() -> bool {
            const int faces2[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
            for (const int f : faces2) {
                const auto uf = static_cast<std::size_t>(f);
                const double crown_elev = mesh_->face_zb[uf] + g.y_full;
                const int nd = mesh_->face_node[uf];
                if (nd >= 0) {
                    const auto und = static_cast<std::size_t>(nd);
                    if (mesh_->node_sur_depth[und] <= 0.0 && state_->node_head[und] < crown_elev)
                        return true;
                    continue;
                }
                const int nb = (mesh_->face_cl[uf] == c) ? mesh_->face_cr[uf] : mesh_->face_cl[uf];
                // Interface rule (P5b, measured both ways — the P4/P5
                // submergence-checked contact rule STANDS). The paper vents
                // the regime-transition interface unconditionally ("…or the
                // flow regime transition interface, hs is set to zero"), but
                // taken literally that unzips a submerged pressurized leg
                // through a chain of momentary exits (the open-apex gate
                // diverged), and a ±2 ft "weakly sub-atmospheric" band
                // variant failed the same gates — both REJECTED (see the P5b
                // handoff delta). An interface vents only when air actually
                // sits at the shared face: a free-surface neighbor whose
                // level is below the shared crown.
                if (nb >= 0 && tpa_scratch_[static_cast<std::size_t>(nb)] == 0 &&
                    tpa_eta_scratch_[static_cast<std::size_t>(nb)] < crown_elev)
                    return true;
            }
            return false;
        };
        // Regime-consistent state refresh on ANY transition (P5b, measured on
        // the e2 filling deck): the stored cell_h belongs to the OLD regime —
        // an exited cell otherwise carries its line-depth (−200 ft class)
        // through the whole substep's reconstruction, and the resulting eta
        // gradients pump mass until the run NaNs at the reflected surge
        // (~21.6 s, ERROR 14; traced: heads to 2485 ft with 5–15 flag flips
        // per substep).
        auto refresh = [&](uint8_t now) {
            state_->cell_tpa[uc] = now;
            const double h2 = now ? k::tpaDepthOfArea(g, a) : k::depthOfArea(g, a);
            state_->cell_h[uc] = h2;
            cell_eta_[uc] = mesh_->cell_zb[uc] + h2;
            cacheClosure(uc, g, h2);
        };
        if (tpa_scratch_[uc] == 0) {
            // Entry at the crown area is unconditional (Phase-4 rule,
            // unchanged). A P5b variant that ALSO forced entry for un-vented
            // essentially-full cells (A ≥ a_full islands) was measured and
            // REJECTED — it broke e4 and the open-apex gate (see the P5b
            // handoff delta); do not resurrect without new evidence.
            const uint8_t now = (a >= g.a_crown) ? uint8_t{1} : uint8_t{0};
            if (now != tpa_scratch_[uc])
                refresh(now);
            continue;
        }
        // Column separation floor (the paper's own two-phase boundary; the
        // kCavHead constant lives in FvKernels.hpp, shared with the R4d same-substep
        // check in takeSubstep).
        if (a < g.a_crown - g.t_slot * kCavHead) {
            refresh(0); // column separation: exit + regime-true h
            continue;
        }
        if (a > g.a_crown - g.t_slot * kEpsHead)
            continue; // stays P
        // Atmosphere contact requires an UNSUBMERGED opening: air cannot
        // enter through a vented node whose water level stands above the
        // pipe crown at that face (a submerged inlet holds the siphon), nor
        // from a free-surface neighbor whose surface is above the shared
        // crown. Without the submergence check every sealed reach unzips
        // from its vented ends (measured: the sealed-siphon fixture drained
        // and then diverged). A closed end (nb < 0, no node) is a sealed
        // wall, not a vent. Shares ventedCell with the entry rule above.
        if (ventedCell())
            refresh(0);
    }
}

// ===========================================================================
// Cell update
// ===========================================================================

void ExplicitFvSolver::updateCells(double dt, const FvStepForcing& forcing) {
    perf::GatedTimer _pt(perf::sec_fv_cellupdate);
    const int nc = mesh_->n_cells();
    const int nf = mesh_->n_faces();
    const int ns = state_->n_species;
    const bool crown_tier = opts_.lts && opts_.lts_crown_tier; // stamps up-crossings

    // Cell-local update: every write is indexed by this cell (state cell_a /
    // cell_h / cell_q / cell_phi, cell_eta_, cell_u_, cell_q_int_), the face
    // and mesh arrays are read-only here, and frictionFor / depthOfArea are
    // pure. No cross-cell dependence and no floating-point reduction, so the
    // result is bit-identical to the serial order at any thread count. The
    // only accumulator is the inversion COUNT, reduced as an integer (exact,
    // order-independent) and applied once after the loop.
    // Dynamic schedule, not static: inactive cells are skipped outright and
    // they arrive in spatial runs (a filling main leaves whole stretches
    // quiescent), so a contiguous static split hands some threads nothing to
    // do. Measured on TwinOaks-v2 (5086 cells, 2 h) against the same run at
    // one thread: static 2.05x, dynamic 2.92x.
    long n_inv = 0;
    perf::CounterBatch counters;
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(dynamic, 64)                                                     \
    reduction(+ : n_inv) if (nc >= kOmpMinCells) private(counters)
#endif
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (!cell_active_[uc])
            continue;

        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        const double dx = mesh_->cell_dx[uc];
        const double inv_dx = 1.0 / dx;

        const int faces[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
        const int8_t sides[2] = {mesh_->cell_side0[uc], mesh_->cell_side1[uc]};

        double dA = 0.0, dQ = 0.0, k_loss = 0.0, q_thru = 0.0;
        for (int e = 0; e < 2; ++e) {
            const auto uf = static_cast<std::size_t>(faces[e]);
            const double fa = f_mass_[uf];
            const double fq = f_mom_[uf];
            if (sides[e] == 0) {
                dA -= fa;
                dQ -= static_cast<double>(mesh_->face_dir_l[uf]) * (fq + f_corr_l_[uf]);
                q_thru += static_cast<double>(mesh_->face_dir_l[uf]) * fa;
            } else {
                dA += fa;
                dQ += static_cast<double>(mesh_->face_dir_r[uf]) * (fq + f_corr_r_[uf]);
                q_thru += static_cast<double>(mesh_->face_dir_r[uf]) * fa;
            }
            // Entrance/exit losses apply only where the cell meets a node.
            // Which coefficient is a question of which END of the conduit this
            // is: the node sitting on the face's LEFT means this is the
            // conduit's upstream end, hence the entrance loss.
            if (mesh_->face_node[uf] >= 0)
                k_loss += (mesh_->face_cl[uf] < 0)
                              ? mesh_->conduit_loss_inlet[static_cast<std::size_t>(
                                    mesh_->cell_conduit[uc])]
                              : mesh_->conduit_loss_outlet[static_cast<std::size_t>(
                                    mesh_->cell_conduit[uc])];
        }
        // Reported DISCHARGE is the mass actually moving through the cell —
        // the mean of its two face fluxes in the conduit frame — not the
        // momentum state q. The two agree in open channels, but in a
        // pressurized slot part of the steady throughput rides the Riemann
        // solver's pressure-difference term: a force main delivering 25 cfs
        // (confirmed by the outfall ledger) held cell q at 18.4, and the
        // report understated the flow it was simultaneously balancing.
        cell_q_int_[uc] += 0.5 * q_thru * dt;

        // Second-order centred bed source. At first order the two faces of a
        // cell see the same reconstructed depth and this is exactly zero; at
        // second order they do not, so the hydrostatic flux difference no
        // longer cancels at rest on its own and this term is what restores the
        // C-property (Audusse & Bristeau 2005). Assembled from I₁ at each
        // face's own-cell reconstructed depth, picking the face at the cell's
        // DOWNSTREAM end as the "+" side.
        if (opts_.order >= 2 && cell_ho2_[uc]) {
            // Centred bed source. At second order the two ends of a cell see
            // different reconstructed depths, so the hydrostatic flux
            // difference no longer cancels at rest by itself.
            //
            // The term is the BED's contribution alone: I₁ evaluated at the two
            // end beds holding the cell's OWN free surface fixed. That is what
            // makes it satisfy both requirements simultaneously —
            //   * flat bed  ⇒ z⁺ = z⁻ ⇒ exactly zero, so it cannot pollute a
            //     dam break (using the reconstructed depths instead adds a
            //     spurious source wherever the SURFACE has a slope, which
            //     measurably wrecked the Ritter profile: L1 0.030 → 0.401);
            //   * lake at rest ⇒ the reconstructed depths ARE η − z^±, so it
            //     cancels the flux difference exactly rather than to O(Δx³) as
            //     the conventional −g·Ā·Δz form does.
            const double half = 0.5 * mesh_->cell_dx[uc];
            const double zp = mesh_->cell_zb[uc] + mesh_->cell_dzdx[uc] * half;
            const double zm = mesh_->cell_zb[uc] - mesh_->cell_dzdx[uc] * half;
            const double eta_c = cell_eta_[uc];
            const double hp = std::max(0.0, eta_c - zp);
            const double hm = std::max(0.0, eta_c - zm);
            const double i1p = (hp > 0.0) ? k::i1OfDepth(g, hp, k::areaOfDepth(g, hp)) : 0.0;
            const double i1m = (hm > 0.0) ? k::i1OfDepth(g, hm, k::areaOfDepth(g, hm)) : 0.0;
            perf::count(perf::n_fv_geom_area, (hp > 0.0 ? 1L : 0L) + (hm > 0.0 ? 1L : 0L));
            perf::count(perf::n_fv_geom_i1, (hp > 0.0 ? 1L : 0L) + (hm > 0.0 ? 1L : 0L));
            dQ += k::kGravity * (i1p - i1m);
        }

        const double a_old = state_->cell_a[uc];
        double a_new = a_old + dt * dA * inv_dx;
        double q_new = state_->cell_q[uc] + dt * dQ * inv_dx;

        // Diverted junction lateral inflow (refreshStructFlows): mass only,
        // zero momentum, added BEFORE the scalar divide so clean inflow
        // dilutes the advected species. Capped at the junction rim; the
        // surplus is banked for the node update (face_a_rim_).
        if (!cell_qlat_.empty() && cell_qlat_[uc] != 0.0) {
            const double before_lateral = a_new;
            a_new = injectDivertedLateral(uc, a_new, dt, inv_dx);
            if (water_tracking_)
                water_.cell_lateral[uc] +=
                    (std::max(0.0, a_new) - std::max(0.0, before_lateral)) / inv_dx;
        }

        // ---- advected scalars, on the SAME divergence -----------------------
        // Updating m = A·φ with the same face MASS fluxes and dividing by the
        // hydrodynamic a_new is what makes a uniform field exactly invariant:
        // m_new = φ₀(A_old + Δt·divA) = φ₀·a_new. Computing the species flux
        // from a separately-evaluated velocity — the usual trap when transport
        // is bolted onto a hydraulic solver — breaks that identity and produces
        // spurious extrema (plan §3.2).
        if (ns > 0) {
            for (int s = 0; s < ns; ++s) {
                const auto cbase = static_cast<std::size_t>(s) * static_cast<std::size_t>(nc);
                const auto fbase = static_cast<std::size_t>(s) * static_cast<std::size_t>(nf);
                double dm = 0.0;
                for (int e = 0; e < 2; ++e) {
                    const auto uf = static_cast<std::size_t>(faces[e]);
                    const double fphi = f_phi_flux_[fbase + uf];
                    if (sides[e] == 0)
                        dm -= fphi;
                    else
                        dm += fphi;
                }
                const double m = a_old * state_->cell_phi[cbase + uc] + dt * dm * inv_dx;
                // A hydraulically thin cell still contains scalar inventory. The
                // hydraulic dry threshold must not discard that inventory before
                // the cell wets further on a later step.
                state_->cell_phi[cbase + uc] =
                    (a_new > 0.0) ? m / a_new : state_->cell_phi[cbase + uc];
            }
        }

        // ---- distributed conduit losses (evaporation / seepage) ------------
        // Applied AFTER the scalar divide so removing water at ambient
        // concentration leaves φ unchanged, which is the right closure for
        // seepage. (Evaporative concentration is a quality-module concern.)
        if (forcing.conduit_loss) {
            const int cr = mesh_->cell_conduit[uc];
            if (cr >= 0) {
                const double before_loss = a_new;
                a_new -= dt * forcing.conduit_loss[cr];
                if (water_tracking_)
                    water_.cell_loss[uc] +=
                        (std::max(0.0, before_loss) - std::max(0.0, a_new)) / inv_dx;
            }
        }
        if (a_new < 0.0)
            a_new = 0.0;

        // ---- friction + local losses, both semi-implicit --------------------
        ++n_inv;
        const bool tpa_cell = tpaCell(uc); // regime-consistent closure (#156)
        const double h_new = tpa_cell ? k::tpaDepthOfArea(g, a_new) : k::depthOfArea(g, a_new);
        if (!tpa_cell && !g.is_open && state_->cell_h[uc] < g.y_full && h_new >= g.y_full) {
            perf::count(perf::n_fv_crown_upcross);
            if (crown_tier) // FV_LTS_CROWN_TIER: crossed up into the slot
                cell_up_retier_[uc] = retier_count_;
        }
        state_->cell_a[uc] = a_new;
        state_->cell_h[uc] = h_new;
        cell_eta_[uc] = mesh_->cell_zb[uc] + h_new;
        double radius;
        cacheClosure(uc, g, h_new, &radius);
        // A flagged cell is FULL of water at (possibly sub-atmospheric)
        // piezometric head — the dry cutoff must not fire on h < kDryDepth.
        // A degenerate vacuum cell (area collapsed toward zero before the
        // column-separation exit fires next flag update) must not divide by
        // ~zero area.
        if ((!tpa_cell && h_new <= k::kDryDepth) || (tpa_cell && a_new <= k::kDryArea)) {
            state_->cell_q[uc] = 0.0;
            cell_u_[uc] = 0.0;
            continue;
        }
        const double u = q_new / a_new;
        // Friction for a flagged cell evaluates at full depth (R = r_full,
        // and a full FORCE_MAIN keeps its pressurized law).
        q_new = frictionFor(
            g, mesh_->conduit_roughness[static_cast<std::size_t>(mesh_->cell_conduit[uc])],
            mesh_->conduit_rough_factor[static_cast<std::size_t>(mesh_->cell_conduit[uc])], q_new,
            u, a_new, tpa_cell ? g.y_full : h_new, dt, radius,
            mesh_->conduit_ks.empty()
                ? 0.0
                : mesh_->conduit_ks[static_cast<std::size_t>(mesh_->cell_conduit[uc])],
            mesh_->conduit_bed_width.empty()
                ? 0.0
                : mesh_->conduit_bed_width[static_cast<std::size_t>(mesh_->cell_conduit[uc])],
            mesh_->conduit_bed_ks.empty()
                ? 0.0
                : mesh_->conduit_bed_ks[static_cast<std::size_t>(mesh_->cell_conduit[uc])]);
        if (k_loss > 0.0)
            q_new = k::localLossUpdate(q_new, u, k_loss, dx, dt);
        // Unsteady friction (issue #156): cell_u_[uc] still holds Vⁿ here —
        // it is overwritten only below, and only by this cell's own iteration.
        if (opts_.unsteady_friction != 0)
            q_new = k::ufUpdate(q_new, a_new, cell_u_[uc], opts_.uf_k3, uf_grad_[uc], dt);

        state_->cell_q[uc] = q_new;
        cell_u_[uc] = q_new / a_new;
    }
    perf::count(perf::n_fv_invert, n_inv);
    perf::count(perf::n_fv_invert_cellstep, n_inv);
}

// ===========================================================================
// Node update
// ===========================================================================

// ===========================================================================
// Algebraic junctions
// ===========================================================================

namespace {
/// Flux-balance residual below this is "at rest" — the head is left alone so
/// a bracketing probe cannot disturb lake-at-rest by the solve tolerance.
constexpr double kAlgQEps = 1.0e-12;
constexpr int kAlgMaxIters = 16;
/// |Δh| convergence floor of the root find and the bracket's seed step (ft).
/// Was FvOptions::node_picard_tol, which the retired Picard sweeps shared;
/// the value is load-bearing here and must stay 1.0e-6.
constexpr double kAlgHeadTol = 1.0e-6;
// The EXPANSION loop gets its own, larger budget: its first step is the
// quasi-Newton scale |R|/resist, which below a pipe crown (large open-channel
// resistance) can start near the tolerance floor — 16 doublings from 1e-6 ft
// reach only 0.07 ft and can never carry the bracket across the crown into
// the Preissmann slot, which is exactly how a force main got stuck passing
// 15.9 of 25 cfs. Doubling is geometric, so 64 steps reach any physical
// bracket; each step costs a handful of flux evaluations.
constexpr int kAlgMaxExpand = 64;
} // namespace

// A junction with no storage is an INTERFACE, not a state (mirrors legacy
// DYNWAVE, where node_getSurfArea is zero for non-storage nodes and all
// working area belongs to the conduits — here, the cells). The head is the
// root of the monotone-decreasing balance
//     R(h) = Σ sign·F(h) + q_lat + q_struct + carry/dt
// with the incident faces re-solved by the ghost-Riemann machinery at each
// trial head. Value-based iteration only — the FvKernels closure note (why
// Newton was rejected) applies: W and A are independent tabulations, so the
// characteristic √(gAT) serves as a STEP ESTIMATE, bracket-guarded, never as
// a trusted derivative. On exit the head is written permanently and f_mass_
// AND f_mom_ hold the fluxes of the balancing head — mass and momentum stay
// jointly consistent, which is precisely what a Δf_mass-only correction
// cannot offer.
//
// NOTE (2026-08-11): balancing ENERGY head here (ghost stage = E − u_f²/2g)
// was implemented and measured, and REVERTED: at a uniform pass-through the
// velocity heads cancel and the solve degenerates to this stage balance
// (macdonald unchanged), while where velocities differ across the junction
// the Bernoulli shift double-counts what the cells' momentum fluxes already
// carry (bumps regressed 3-8×). The macdonald backwater is split-Riemann
// dissipation at the interface — the two node faces do not exchange momentum
// (a virtual-junction splice of the same deck scores 0.0255 vs 0.2276) — not
// an energy-accounting defect.
void ExplicitFvSolver::solveAlgebraicNode(int n, double dt, const FvStepForcing& forcing) {
    const auto un = static_cast<std::size_t>(n);
    if (forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un]))
        return;
    perf::count(perf::n_fv_alg_visit);
    // A DUMMY's sole outlet is a free drain until its declared capacity
    // binds. Solving zero net face inflow here would close that drain before
    // refreshDummyFlows can transfer the arriving water.
    double dummy_capacity = 0.0;
    if (!mesh_->node_dummy_drain.empty() && mesh_->node_dummy_drain[un]) {
        dummy_capacity = std::numeric_limits<double>::infinity();
        for (std::size_t s = 0; s < mesh_->struct_link.size(); ++s) {
            if (!mesh_->struct_is_dummy[s] || mesh_->struct_n1[s] != n)
                continue;
            if (forcing.link_q_cap) {
                const double cap = forcing.link_q_cap[mesh_->struct_link[s]];
                if (cap >= 0)
                    dummy_capacity = std::min(dummy_capacity, cap);
            }
        }
        if (forcing.node_source_max && n < forcing.n_nodes)
            dummy_capacity = std::min(dummy_capacity, forcing.node_source_max[un]);
        if (!std::isfinite(dummy_capacity)) {
            state_->node_head[un] = mesh_->node_invert[un];
            return;
        }
    }
    // PASS-THROUGH junction: the fluxes present the neighbouring cells to
    // each other directly (faceSide/computeFaceFlux) and do not depend on the
    // node head at all, so there is no balance to solve — the head is purely
    // diagnostic. Report the mean adjacent stage; leaving it frozen instead
    // makes every link depth graded through node heads read dry.
    if (!node_pass_.empty() && node_pass_[un]) {
        const int b0 = mesh_->node_face_ptr[un];
        const int e0 = mesh_->node_face_ptr[un + 1];
        // Average the WET neighbours only. A dry cell's eta is not a free
        // surface — it is its bed — so averaging it in reports a stage that is
        // part water and part bare ground.
        //
        // It shows up wherever a pass-through node meets an OFFSET conduit,
        // which is exactly how the analytic decks seal an outlet: COUT runs
        // from InOffset 0.015 down to OutOffset 0, so its one cell's bed is the
        // midpoint 0.0075 and it is permanently dry. The old mean then reported
        // (0.001 + 0.0075)/2 = 0.00425 at the stoker dam break's last node
        // against a true 0.001, and (3.6e-5 + 0.0075)/2 = 0.00377 at ritter's
        // against a true zero — a 4x and 100x spike sitting on the end of every
        // dam-break profile, entirely manufactured by the dry side.
        //
        // Diagnostic only, by this branch's own contract: the neighbouring
        // cells see each other directly and no flux depends on this head. The
        // metrics barely moved (stoker L1 0.01420 vs 0.01422 with the station
        // dropped) because the affected station is a single point; the profile
        // and every figure drawn from it were wrong all the same.
        double s = 0.0, lowest = 0.0;
        int m = 0;
        bool any = false;
        for (int p = b0; p < e0; ++p) {
            const auto uf0 =
                static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
            const int c = (mesh_->face_cl[uf0] >= 0) ? mesh_->face_cl[uf0] : mesh_->face_cr[uf0];
            if (c < 0)
                continue;
            const auto uc = static_cast<std::size_t>(c);
            const double eta = cell_eta_[uc];
            if (!any || eta < lowest) {
                lowest = eta;
                any = true;
            }
            // A TPA-flagged cell is FULL of water at a (possibly negative)
            // gauge pressure — it is the wettest state there is, and its eta
            // is the piezometric level the node shares. The h > kDryDepth
            // test reads it as dry, which dropped the sealed column's own
            // vacuum out of the average and left the node on the fallback.
            if (!tpaCell(uc) && state_->cell_h[uc] <= k::kDryDepth)
                continue;
            s += eta;
            ++m;
        }
        if (m > 0)
            state_->node_head[un] = s / m;
        else if (any)
            state_->node_head[un] = lowest; // all dry: sit on the
                                            // lowest adjacent bed
                                            // rather than freeze
                                            // a stale wet head
        perf::count(perf::n_fv_alg_passthru);
        return;
    }
    perf::count(perf::n_fv_alg_solve);
    const long lts_solve = all_faces_live_ ? 0L : 1L; // fireFaces' due set, not the global path
    perf::count(perf::n_fv_lts_alg_solve, lts_solve);
    const int b = mesh_->node_face_ptr[un];
    const int e = mesh_->node_face_ptr[un + 1];
    const double invert = mesh_->node_invert[un];
    const double q_ext =
        nodeLateral(forcing, un) + node_qstruct_[un] + node_carry_[un] / dt - dummy_capacity;

    // Fallback for a degree-1 node whose head solve clamps at the ceiling
    // with inflow still unpassed: continuity fixes the answer — the one face
    // must carry exactly q_ext — so PRESCRIBE the discharge (same reasoning
    // as the culvert inlet-control treatment). This is the pressurized-main
    // pathology: past the crown dF/dh is the slot width, the residual is a
    // plateau, and the solve rides to the ceiling and floods the shortfall —
    // measured 15.9 of 25 cfs delivered on the force-main gate. It stays a
    // FALLBACK because the solve handles most slot flow fine (the interior
    // velocity carries the flux response as the pressure gradient
    // accelerates it — a culvert approach passes 120 cfs on the solve
    // alone), and prescribing pre-emptively backed those flows up. Mass
    // only, against the interior's own hydrostatic pressure: a lateral
    // inflow carries NO directed momentum in SWMM's convention (a manhole
    // pour, not a jet), and injecting q²/A drove a 66 ft/s filling bore.
    // Only while the interior stage is below the node rim — a genuine
    // overload lets the clamp stand and books flooding.
    auto prescribeDegree1 = [&]() -> bool {
        if (e - b != 1 || q_ext == 0.0)
            return false;
        const auto up0 = static_cast<std::size_t>(b);
        const int f0 = mesh_->node_face_idx[up0];
        const auto uf0 = static_cast<std::size_t>(f0);
        const int cell = (mesh_->face_cl[uf0] >= 0) ? mesh_->face_cl[uf0] : mesh_->face_cr[uf0];
        if (cell < 0 || !faceIsLive(f0) || !cell_active_[static_cast<std::size_t>(cell)] ||
            mesh_->face_culvert[uf0] >= 0 || mesh_->face_gate[uf0] != 0)
            return false;
        const double eta_c = cell_eta_[static_cast<std::size_t>(cell)];
        const double rim = invert + mesh_->node_full_depth[un] +
                           (mesh_->node_can_pond[un] ? 0.0 : mesh_->node_sur_depth[un]);
        if (mesh_->node_full_depth[un] > 0.0 && eta_c >= rim)
            return false;
        // A cell already standing in the slot cannot take a prescribed
        // discharge: its stage below the rim is a slot head, not a free
        // surface with room, and forcing q_ext into it lifts that head by
        // q_ext·dt/(t_slot·dx) per substep — measured on the 0.5 ft pipe fed
        // 10 cfs (8× capacity): the junction chattered between dry and
        // 40–80 ft while the clamp-and-flood path it displaced holds the rim.
        // The fallback keeps its force-main role for a FREE-SURFACE interior
        // (the pressurized-main plateau the solve under-delivers on) and
        // hands a slot interior back to the clamp (dev: OPENSWMM_FV_DEG1=1
        // restores the stage-only guard).
        if (deg1_guard_slot_) {
            const auto ucg = static_cast<std::size_t>(cell);
            const FvGeometry& gg = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[ucg])];
            if (!gg.is_open && state_->cell_h[ucg] >= gg.y_full)
                return false;
        }
        const double sgn = mesh_->node_face_sign[up0];
        const k::FaceState& in = (mesh_->face_cl[uf0] >= 0) ? f_state_l_[uf0] : f_state_r_[uf0];
        f_mass_[uf0] = -sgn * q_ext; // sign·F + q_ext = 0
        f_mom_[uf0] = (in.a > k::kDryArea) ? k::kGravity * in.i1 : 0.0;
        state_->node_head[un] = std::max(invert, eta_c);
        return true;
    };

    // Re-solve the LIVE incident faces at a trial head; held faces contribute
    // their held flux as a constant. Under the tier pinning in assignTiers
    // every incident face shares one tier, so whenever this runs they are all
    // live and the balance is complete.
    double h_best = 0.0, r_best = std::numeric_limits<double>::infinity();
    double h_last = std::numeric_limits<double>::quiet_NaN();
    // The first trial resolves each one-cell incident face's cell side; the later trials and
    // finalize() reuse it (NodeFaceMemo). Faces past the first kMemoFaces go without.
    constexpr int kMemoFaces = 8;
    std::array<NodeFaceMemo, kMemoFaces> memo;
    auto memoFor = [&](int p, std::size_t uf) -> NodeFaceMemo* {
        if (p - b >= kMemoFaces || (mesh_->face_cl[uf] >= 0) == (mesh_->face_cr[uf] >= 0))
            return nullptr;
        return &memo[static_cast<std::size_t>(p - b)];
    };
    auto residual = [&](double h) -> double {
        perf::count(perf::n_fv_alg_resid);
        perf::count(perf::n_fv_lts_alg_resid, lts_solve);
        state_->node_head[un] = h;
        h_last = h;
        double r = q_ext;
        for (int p = b; p < e; ++p) {
            const auto up = static_cast<std::size_t>(p);
            const int f = mesh_->node_face_idx[up];
            const auto uf = static_cast<std::size_t>(f);
            if (faceIsLive(f)) {
                const int cl = mesh_->face_cl[uf];
                const int cr = mesh_->face_cr[uf];
                const bool la = (cl >= 0) && cell_active_[static_cast<std::size_t>(cl)];
                const bool ra = (cr >= 0) && cell_active_[static_cast<std::size_t>(cr)];
                // Every trial head reads back one scalar, f_mass_: the trial
                // flux is MASS-ONLY (plan Phase 1c); finalize() below runs the
                // full flux once at the accepted head. Counted separately from
                // the residual count so the multiplier is measured, not assumed.
                if (la || ra) {
                    perf::count(perf::n_fv_alg_flux);
                    perf::count(perf::n_fv_lts_alg_flux, lts_solve);
                    computeFaceFlux(f, true, memoFor(p, uf));
                }
            }
            r += mesh_->node_face_sign[up] * f_mass_[uf];
        }
        if (std::fabs(r) < std::fabs(r_best)) {
            h_best = h;
            r_best = r;
        }
        return r;
    };
    // The full flux (momentum, corrections, face states) at the head the last
    // trial evaluated — exactly what the last full-flux residual used to leave
    // behind, so every exit below calls this first. The head itself is
    // restored to whatever the exit chose (the balanced exit keeps h0).
    auto finalize = [&]() {
        if (!(h_last == h_last))
            return; // no trial ran
        const double keep = state_->node_head[un];
        state_->node_head[un] = h_last;
        for (int p = b; p < e; ++p) {
            const auto up = static_cast<std::size_t>(p);
            const int f = mesh_->node_face_idx[up];
            const auto uf = static_cast<std::size_t>(f);
            if (!faceIsLive(f))
                continue;
            const int cl = mesh_->face_cl[uf];
            const int cr = mesh_->face_cr[uf];
            const bool la = (cl >= 0) && cell_active_[static_cast<std::size_t>(cl)];
            const bool ra = (cr >= 0) && cell_active_[static_cast<std::size_t>(cr)];
            if (la || ra)
                computeFaceFlux(f, false, memoFor(p, uf));
        }
        state_->node_head[un] = keep;
    };
    // Σ|dQ/dH| at the ghost states — the quasi-Newton step estimate.
    auto resistAt = [&](double h) -> double {
        double resist = 0.0;
        for (int p = b; p < e; ++p) {
            const auto up = static_cast<std::size_t>(p);
            const auto uf = static_cast<std::size_t>(mesh_->node_face_idx[up]);
            const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (cell < 0)
                continue;
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(
                mesh_->cell_geom[static_cast<std::size_t>(cell)])];
            const double hg = h - mesh_->face_zb[uf];
            if (hg <= k::kDryDepth)
                continue;
            perf::count(perf::n_fv_geom_area);
            perf::count(perf::n_fv_geom_width);
            const double ag = k::areaOfDepth(g, hg);
            const double tg = k::widthOfDepth(g, hg);
            if (ag <= k::kDryArea || tg <= 0.0)
                continue;
            resist += std::sqrt(k::kGravity * ag * tg);
        }
        return resist;
    };

    // Bracket: invert (all node-side ghosts dry) up to the sealed ceiling
    // y_max — or the rim when the node can pond, since above the rim it holds
    // real water on its ponded area and updateNodes demotes it to the bucket
    // path. A junction with no rim on record gets a generous ceiling from its
    // incident conduits' crowns.
    const double full = mesh_->node_full_depth[un];
    double top;
    if (full > 0.0) {
        top = mesh_->node_can_pond[un] ? full : full + mesh_->node_sur_depth[un];
    } else {
        top = 1.0;
        for (int p = b; p < e; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
            const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (cell < 0)
                continue;
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(
                mesh_->cell_geom[static_cast<std::size_t>(cell)])];
            top = std::max(top, (mesh_->face_zb[uf] - invert) + 2.0 * g.y_full);
        }
    }
    double lo = invert;
    double hi = invert + top;
    // TPA (issue #156 Phase 4): a SEALED node inside a pressurized column
    // carries sub-atmospheric head — the floor extends below the invert by
    // the column-separation bound, matching the flag update's kCavHead. Only
    // when at least one incident cell is flagged: an all-free sealed node is
    // an ordinary junction and keeps the ordinary floor.
    if (tpa_ && mesh_->node_sur_depth[un] > 0.0) {
        bool any_flagged = false;
        for (int p = b; p < e; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
            const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (cell >= 0 && tpaCell(static_cast<std::size_t>(cell))) {
                any_flagged = true;
                break;
            }
        }
        if (any_flagged)
            lo = invert - 35.0;
    }

    const double h0 = state_->node_head[un];
    double h = std::min(std::max(h0, lo), hi);
    double r = (h == h0) ? residual(h0) : residual(h);
    // Already balanced (a lake at rest is the load-bearing case): leave the
    // head exactly where it is.
    if (std::fabs(r) <= kAlgQEps) {
        state_->node_head[un] = h0;
        finalize();
        return;
    }

    // Expanding bracket from the CURRENT head, never a probe of the domain
    // ends: the ceiling can be arbitrarily high (a junction with no rim gets
    // an open-ended full depth), and a bisection budget spent walking back
    // from it leaves the head — and the ghost fluxes — stranded far from the
    // root. Geometric expansion bounds the work by the distance to the root
    // instead: start at TWICE the quasi-Newton scale |R|/resist, double until
    // the residual changes sign. Twice, because resist is an estimate: a first
    // trial aimed at the estimated root falls short wherever the estimate is
    // high (a pressurized ghost) and costs a doubling, while one aimed past it
    // brackets the root at once and the secant below closes in from there
    // (3.6 residual evaluations per solve against 4.4 on a surcharged network).
    // Hitting the floor or ceiling with no sign change IS the clamp case (dry
    // junction / flooding), with the fluxes already evaluated at the clamped
    // head.
    const double dir = (r > 0.0) ? 1.0 : -1.0;
    const double res0 = resistAt(h);
    double step = 2.0 * std::max(kAlgHeadTol, (res0 > 0.0) ? std::fabs(r) / res0 : kAlgHeadTol);
    double h_a = h, r_a = r;
    bool bracketed = false;
    for (int it = 0; it < kAlgMaxExpand; ++it) {
        double h_b = h_a + dir * step;
        if (h_b <= lo)
            h_b = lo;
        if (h_b >= hi)
            h_b = hi;
        const double r_b = residual(h_b);
        if (std::fabs(r_b) <= kAlgQEps) {
            finalize();
            return;
        } // landed on the root
        if ((r_a > 0.0) != (r_b > 0.0)) { // sign change: bracketed by (h_a, r_a) and (h, r)
            h = h_b;
            r = r_b;
            bracketed = true;
            break;
        }
        if (h_b == lo || h_b == hi) { // clamped at an end
            // Ceiling with inflow still unpassed = the slot plateau; hand
            // the face to the prescribed-discharge fallback if it applies.
            finalize(); // the fallback reads the face STATE at this head
            if (h_b == hi && r_b > 0.0 && prescribeDegree1())
                return;
            return;
        }
        h_a = h_b;
        r_a = r_b;
        step *= 2.0;
    }
    if (!bracketed) {
        // Budget spent walking: settle on the best head seen.
        if (h_best != h_a)
            residual(h_best);
        finalize();
        return;
    }

    // Bracketed root find on the residuals already evaluated: Illinois regula
    // falsi between the far end of the bracket (h_a, r_a) and the latest trial
    // (h, r). R is monotone decreasing, so sign(R) picks the sub-bracket
    // unambiguously. A step on the estimated slope `resistAt` converged only
    // linearly wherever that estimate is off by a constant factor — about 2x at
    // a pressurized ghost, 8 to 13 residual evaluations per solve on a
    // surcharged network; the secant through two evaluated points needs no
    // slope. Halving the retained end's residual when the same end survives (the
    // Illinois rule) keeps a kink in R — a crown, a ghost going dry — from
    // pinning that end; a secant point outside the bracket falls to bisection.
    const int root_budget = conservative_node_balance_ ? 64 : kAlgMaxIters;
    const double head_stop =
        conservative_node_balance_
            ? 16 * std::numeric_limits<double>::epsilon() * std::max(1.0, std::abs(h))
            : kAlgHeadTol;
    for (int it = 0; it < root_budget; ++it) {
        double h_new = (r != r_a) ? h - r * (h - h_a) / (r - r_a) : 0.5 * (h_a + h);
        if (!(h_new > std::min(h_a, h) && h_new < std::max(h_a, h)))
            h_new = 0.5 * (h_a + h);
        const double r_new = residual(h_new);
        const double dh = h_new - h;
        if ((r_new > 0.0) != (r > 0.0)) {
            h_a = h;
            r_a = r;
        } else {
            r_a *= 0.5;
        }
        h = h_new;
        r = r_new;
        if (std::fabs(dh) <= head_stop || std::fabs(r) <= kAlgQEps)
            break;
    }
    // Finish at the BEST head evaluated, not merely the last probe: when the
    // root sits within roundoff of the starting head, the |Δh| ≤ tol exit
    // would otherwise park the head a full tolerance away and bleed
    // tolerance-scale noise into a system at rest.
    if (std::fabs(r_best) < std::fabs(r))
        residual(h_best);
    // The final residual() evaluation left the head at the accepted root and
    // finalize() the incident fluxes — the solve owns the head; updateNodes
    // will not overwrite it for this node.
    finalize();
}

// Structure links contribute a source/sink pair. They are held constant
// across the substeps of one routing step (D-FV3): re-evaluating the
// structure equations per substep would need the engine's HydStructures code,
// which the plugin boundary deliberately excludes, and would chatter
// controls tuned for DW-scale steps. Scattered once per forcing refresh.
void ExplicitFvSolver::refreshStructFlows(const FvStepForcing& forcing) {
    perf::GatedTimer _pt(perf::sec_fv_structref);
    perf::count(perf::n_fv_structref);
    const auto nn = static_cast<std::size_t>(mesh_->n_nodes());
    node_pass_changed_ = false;
    node_qstruct_.assign(nn, 0.0);
    if (forcing.structure_flow) {
        const int nstruct = static_cast<int>(mesh_->struct_link.size());
        for (int s = 0; s < nstruct; ++s) {
            const auto us = static_cast<std::size_t>(s);
            // A DUMMY entry's forcing slot holds nothing meaningful: its
            // discharge is derived per substep by refreshDummyFlows and lands
            // in node_qdummy_, not here. Reading it would double-count against
            // whatever the engine-side pass-through last happened to compute.
            if (!mesh_->struct_is_dummy.empty() && mesh_->struct_is_dummy[us])
                continue;
            const double q = forcing.structure_flow[mesh_->struct_link[us]];
            if (q == 0.0)
                continue;
            node_qstruct_[static_cast<std::size_t>(mesh_->struct_n1[us])] -= q;
            node_qstruct_[static_cast<std::size_t>(mesh_->struct_n2[us])] += q;
        }
    }
    // Dynamic half of the pass-through test, refreshed with the forcing: a
    // degree-2 junction is a pure interface only while nothing is injected at
    // it. A structure flow (or unbled carry) needs a head the fluxes respond
    // to, so the node falls back to the flux-balance solve for that step.
    //
    // A LATERAL inflow does not: it carries no directed momentum (a manhole
    // pour), so a clean degree-2 junction keeps the pass-through splice and
    // the inflow is DIVERTED into the two incident cells, half each, as a
    // zero-momentum area source integrated by updateCells/fireCells.
    // Dropping to the head solve instead costs the split-Riemann ~1 mm of
    // head per junction (see faceSide) — with rain on every junction of a
    // 400-conduit channel that integrated into an 18-25% deep bias with
    // exact q (SWASHES §3.3 benchmark finding, 2026-08-12).
    if (cell_qlat_.size() != static_cast<std::size_t>(mesh_->n_cells()))
        cell_qlat_.assign(static_cast<std::size_t>(mesh_->n_cells()), 0.0);
    else
        std::fill(cell_qlat_.begin(), cell_qlat_.end(), 0.0);
    if (node_lat_div_.size() != nn)
        node_lat_div_.assign(nn, 0);
    else
        std::fill(node_lat_div_.begin(), node_lat_div_.end(), 0);
    for (std::size_t un = 0; un < nn; ++un) {
        // A dummy-drain node is never a clean splice, however few faces it has:
        // the pass-through removes water at it, so its two neighbours are not
        // presenting anything to each other.
        const bool drains = !mesh_->node_dummy_drain.empty() && mesh_->node_dummy_drain[un];
        // A SURCHARGED degree-2 junction can need the solved path too. The splice
        // has no head state and so no rim: the water an overloaded pipe cannot
        // pass has nowhere to go but the Preissmann slot, and its ~1e-3 m² of
        // storage per pipe turns a tenth of a m³ of excess into a hundred
        // metres of head (Bellinge, 2026-09-05 — ERROR 14 within a routing
        // step of the first overload). Capping the injection alone
        // (face_a_rim_) bounds the mass but leaves an on/off relief valve on a
        // stiff acoustic line, which chatters and still diverged on chains of
        // small pipes. The solved path is the boundary condition DW provides:
        // a ghost head clamped at the rim, the surplus booked as flooding or
        // ponding. It is not free: its ghost head costs about 0.2 v²/2g at
        // every junction of a pressurized pipe chain (issue #224: 1.34 m too
        // much head over 400 m of a filled 1 m pipe), so a junction between
        // two cells of one section keeps the splice until a cell reaches the
        // rim (pressurizedNeedsHead). Evaluated here, at the top of a cycle
        // with the ledger settled, like every other forcing change; the
        // injection cap covers the cycle in between. Sticky in practice — a
        // solved node banks a tolerance-scale residual carry every substep,
        // which the carry test below reads as "not clean" — exactly as a
        // structure flow has always revoked the splice for good. A prescribed
        // head revokes it too: the splice would bypass it. The engine pins
        // only outfalls, which are never pass-through; a caller that pins a
        // junction (the implicit operator's comparison test) relied on the
        // pressurized rule for this before #224.
        const bool extracting = forcing.node_withdrawal && forcing.node_withdrawal[un] > 0 &&
                                forcing.node_lateral && forcing.node_lateral[un] < 0.0;
        const bool pinned = forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un]);
        // A solved junction the solve holds at its ceiling is flooding, which the
        // splice cannot do: it has no head. Booking the surplus as flooding also
        // clears the carry that keeps a solved junction solved, so the next refresh
        // spliced it again, the injection cap refilled its cells to the rim and
        // pressurizedNeedsHead revoked the splice once more: a flip every substep,
        // during which the pipe from a dead end behind it drained straight into the
        // outlet pipe (looped-fm junction 50, 2026-12-21). It stays solved until its
        // head falls below the ceiling (settleAlgebraicNode's flooding test).
        const double full = mesh_->node_full_depth[un];
        const bool flooding = !node_pass_[un] && full > 0.0 && !mesh_->node_can_pond[un] &&
                              state_->node_head[un] - mesh_->node_invert[un] >=
                                  full + mesh_->node_sur_depth[un] - 1.0e-9;
        const bool clean = node_pass_static_[un] && !drains && !pinned &&
                           node_qstruct_[un] == 0.0 && node_carry_[un] == 0.0 &&
                           !pressurizedNeedsHead(un) && !extracting && !flooding;
        const double lat = forcing.node_lateral ? forcing.node_lateral[un] : 0.0;
        if (clean && lat != 0.0) {
            bool credited = false;
            for (int p = mesh_->node_face_ptr[un]; p < mesh_->node_face_ptr[un + 1]; ++p) {
                const auto uf =
                    static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
                const int c = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
                if (c >= 0) {
                    cell_qlat_[static_cast<std::size_t>(c)] += 0.5 * lat;
                    credited = true;
                    // A dry receiving cell is inactive under compaction; the
                    // rebuild (see rebuildActiveLists) activates it.
                    if (!cell_active_.empty() && !cell_active_[static_cast<std::size_t>(c)])
                        lists_valid_ = false;
                }
            }
            // Flag only once a cell actually took the water: nodeLateral()
            // reads the flag as "already delivered", so flagging a node whose
            // faces credited nothing would make the inflow vanish. (A clean
            // node always has two boundary faces, so this is a no-op today.)
            if (credited)
                node_lat_div_[un] = 1;
        } else if (lat != 0.0 && mesh_->node_kind[un] == kNodeVirtual &&
                   !mesh_->node_vj_face.empty() && mesh_->node_vj_face[un] >= 0) {
            // A virtual junction owns no faces — its two conduits were spliced
            // into one interior face — so the same half/half zero-momentum
            // split goes to the two cells adjoining that face. Without this
            // the lateral was booked by the mass balance and routed nowhere
            // (plans/VJ_LATERAL_INFLOW_PLAN_2026-09-04.md §E3).
            const auto uf = static_cast<std::size_t>(mesh_->node_vj_face[un]);
            const int cl = mesh_->face_cl[uf];
            const int cr = mesh_->face_cr[uf];
            if (cl >= 0 && cr >= 0) {
                cell_qlat_[static_cast<std::size_t>(cl)] += 0.5 * lat;
                cell_qlat_[static_cast<std::size_t>(cr)] += 0.5 * lat;
                node_lat_div_[un] = 1;
                if (!cell_active_.empty() && (!cell_active_[static_cast<std::size_t>(cl)] ||
                                              !cell_active_[static_cast<std::size_t>(cr)]))
                    lists_valid_ = false;
            }
        }
        const std::uint8_t pass = (clean && (lat == 0.0 || node_lat_div_[un])) ? 1 : 0;
        if (node_pass_[un] != pass)
            node_pass_changed_ = true;
        node_pass_[un] = pass;
        // PUBLISH eligibility at any degree. A structure flow means the node
        // head carries information the incident conduit cells do not, so it
        // must be reported as solved.
        //
        // Carry deliberately does NOT disqualify, unlike the pass-through
        // test above. A SOLVED algebraic junction banks a root-solve residual
        // every substep by construction, so `carry == 0` is false for
        // essentially every node in this class and testing it would exclude
        // exactly the nodes this reconstruction exists for. The carry is a
        // tolerance-scale volume bled back into the next solve, not a
        // headwater the cells fail to see.
        //
        // Lateral inflow does not disqualify either: it changes what the node
        // head is, not whether the incident wet cells describe the stage the
        // profile should draw. Confirmed by measurement — the published
        // excess survives on nodes with no lateral inflow at all.
        node_pub_[un] = (node_pub_static_[un] && node_qstruct_[un] == 0.0 && !drains) ? 1 : 0;
    }
}

// A DUMMY conduit has no section to march, so it cannot be a control volume;
// but it is not a wall either. It declares that whatever reaches its upstream
// node leaves immediately for its downstream node, with no storage and no head
// loss — legacy findNonConduitFlow (dynwave.c:418-449) sets Q = inflow +
// overflow and updateNodeFlows books it as outflow, so the upstream node's
// continuity reduces to dV/dt = 0. It is a free-drainage boundary.
//
// That is what this reproduces, and it is why the discharge cannot come from
// the forcing array the way a weir's does: the answer is not a head relation,
// it is the arrival rate at the upstream node — a quantity only the solver
// knows, and only at the moment the node update is about to consume it.
// Calling this immediately before each node update, with the SAME arrival
// volume that update will integrate, makes the drain exact rather than lagged
// by a substep.
template <class ArrivedFn>
void ExplicitFvSolver::refreshDummyFlows(double dt, const FvStepForcing& forcing,
                                         ArrivedFn&& arrived, bool book_receipts) {
    if (mesh_->struct_is_dummy.empty() || dt <= 0.0)
        return;
    std::fill(node_qdummy_.begin(), node_qdummy_.end(), 0.0);

    const int nstruct = static_cast<int>(mesh_->struct_link.size());
    for (int s = 0; s < nstruct; ++s) {
        const auto us = static_cast<std::size_t>(s);
        if (!mesh_->struct_is_dummy[us])
            continue;
        const auto u1 = static_cast<std::size_t>(mesh_->struct_n1[us]);
        const auto u2 = static_cast<std::size_t>(mesh_->struct_n2[us]);

        // Everything arriving at the upstream node over this window: the net
        // face volume, plus its lateral and structure forcing. node_qdummy_ is
        // deliberately NOT in the sum — checkDummyLinks guarantees a dummy is
        // the only outlet of its upstream node, so there is no second dummy
        // here to chase, and a node cannot be the upstream end of one dummy
        // and the downstream end of another.
        double q = arrived(u1) / dt + nodeLateral(forcing, u1) + node_qstruct_[u1];

        // Never reverses: a dummy is a one-way declaration of connectivity,
        // and legacy's Q = inflow + overflow is a magnitude sum that cannot go
        // negative. A node running dry simply passes nothing.
        if (q < 0.0)
            q = 0.0;

        // Control setting, then FLOW_LIMIT — the same order and the same
        // meaning as computeNonConduitFlowOne's DUMMY branch. A closed dummy
        // is a wall, and the upstream node then fills on its own continuity,
        // exactly as it does under DW.
        if (forcing.link_q_cap) {
            const double cap = forcing.link_q_cap[static_cast<std::size_t>(mesh_->struct_link[us])];
            if (cap >= 0.0 && q > cap)
                q = cap;
        }

        if (forcing.node_source_max && u1 < static_cast<std::size_t>(forcing.n_nodes))
            q = std::min(q, forcing.node_source_max[u1]);

        node_qdummy_[u1] -= q;
        node_qdummy_[u2] += q;
        if (book_receipts) {
            dummy_vol_[us] += q * dt;
            if (water_tracking_)
                water_.structure(us, q * dt);
        }
    }
}

double ExplicitFvSolver::capWithdrawal(std::size_t node, double balance, double dt,
                                       const FvStepForcing& forcing) {
    if (balance < 0 && forcing.node_withdrawal) {
        const double refused =
            std::min(-balance, std::max(0.0, forcing.node_withdrawal[node]) * dt);
        unmet_withdrawal_[node] += refused;
        balance += refused;
    }
    return balance;
}

double ExplicitFvSolver::debitNode(int n, double volume) {
    const auto un = static_cast<std::size_t>(n);
    if (!(volume > 0.0))
        return 0.0;
    if (!node_alg_.empty() && algebraicActive(n)) {
        // The carry is the junction's whole water account (settleAlgebraicNode);
        // its next solve draws a negative carry from the incident cells.
        node_carry_[un] -= volume;
        state_->node_volume[un] = std::max(0.0, node_carry_[un]);
        return volume;
    }
    const double paid = std::min(volume, std::max(0.0, state_->node_volume[un] - pondBase(un)));
    const double vol = state_->node_volume[un] - paid;
    // Head from volume, the pair advance()'s reseed round-trips exactly.
    state_->node_volume[un] = vol;
    state_->node_head[un] = mesh_->node_invert[un] + nodeDepthFromVolume(n, vol);
    return paid;
}

void ExplicitFvSolver::bookFaceWater(int f, double dt) {
    const auto uf = static_cast<std::size_t>(f);
    water_.face(uf, f_mass_[uf] * dt);
    int node = mesh_->face_node[uf];
    if (node < 0)
        node = mesh_->face_vj_node[uf];
    if (node < 0 || !node_lat_div_[node] || !forcing_ || !forcing_->node_lateral)
        return;
    const double volume = 0.5 * forcing_->node_lateral[node] * dt;
    if (mesh_->face_cl[uf] >= 0)
        water_.face_lateral_left[uf] += volume;
    if (mesh_->face_cr[uf] >= 0)
        water_.face_lateral_right[uf] += volume;
}

void ExplicitFvSolver::bookSpliceReceipt(std::size_t vj, double flux, double dt) {
    // A diverted lateral enters both spliced cells, so a forward face flux
    // already carries the upstream half. Book the conduit ends instead:
    // Q_left = F - h toward the node, Q_right = -(F + h). Without a lateral
    // both are |F|. The router adds the lateral itself to the totals.
    double h = 0.0;
    if (node_lat_div_[vj] && forcing_ && forcing_->node_lateral)
        h = 0.5 * forcing_->node_lateral[vj];
    const double left = flux - h, right = -(flux + h);
    node_in_[vj] += (std::max(left, 0.0) + std::max(right, 0.0)) * dt;
    node_out_[vj] += (std::max(-left, 0.0) + std::max(-right, 0.0)) * dt;
}

template <class ArrivedFn>
void ExplicitFvSolver::limitStructureFlows(double dt, const FvStepForcing& forcing,
                                           ArrivedFn&& arrived) {
    if (!forcing.structure_flow || dt <= 0.0)
        return;
    // A bucket donor can pay out only the water it holds after this window's
    // face exchange and lateral inflow. limitPositivity scales its face outflow
    // against node_volume alone, so a frozen structure draw on top drove the
    // volume negative and the floor in the node update created the difference:
    // with Bellinge's CSO chambers on the bucket path, -36.6 % routing
    // continuity and 289 ML flooded at one junction (2026-11-03). Incoming
    // structure flow is not counted: it may itself be scaled, and leaving it out
    // keeps the bound independent of structure order.
    const int nstruct = static_cast<int>(mesh_->struct_link.size());
    auto skip = [&](std::size_t us) {
        return !mesh_->struct_is_dummy.empty() && mesh_->struct_is_dummy[us];
    };
    auto bucket = [&](std::size_t un) {
        return mesh_->node_kind[un] != kNodeVirtual && !algebraicActive(static_cast<int>(un)) &&
               !(forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un]));
    };
    auto donor = [&](std::size_t us, double q) {
        return static_cast<std::size_t>((q > 0.0) ? mesh_->struct_n1[us] : mesh_->struct_n2[us]);
    };
    std::fill(node_struct_scale_.begin(), node_struct_scale_.end(), 0.0);
    for (int s = 0; s < nstruct; ++s) {
        const auto us = static_cast<std::size_t>(s);
        const double q = forcing.structure_flow[mesh_->struct_link[us]];
        if (skip(us) || q == 0.0)
            continue;
        node_struct_scale_[donor(us, q)] += std::fabs(q) * dt;
    }
    for (std::size_t un = 0; un < node_struct_scale_.size(); ++un) {
        const double demand = node_struct_scale_[un];
        if (demand <= 0.0 || !bucket(un)) {
            node_struct_scale_[un] = 1.0;
            continue;
        }
        const double held =
            state_->node_volume[un] + arrived(un) + dt * std::max(0.0, nodeLateral(forcing, un));
        node_struct_scale_[un] = (held >= demand) ? 1.0 : std::max(0.0, held) / demand;
    }

    // Same order and arithmetic as refreshStructFlows, so an unscaled step
    // reproduces its sums bit for bit.
    std::fill(node_qstruct_.begin(), node_qstruct_.end(), 0.0);
    for (int s = 0; s < nstruct; ++s) {
        const auto us = static_cast<std::size_t>(s);
        if (skip(us))
            continue;
        double q = forcing.structure_flow[mesh_->struct_link[us]];
        if (q == 0.0)
            continue;
        const double scale = node_struct_scale_[donor(us, q)];
        if (scale < 1.0)
            q *= scale;
        node_qstruct_[static_cast<std::size_t>(mesh_->struct_n1[us])] -= q;
        node_qstruct_[static_cast<std::size_t>(mesh_->struct_n2[us])] += q;
        struct_applied_vol_[us] += q * dt;
        if (water_tracking_)
            water_.structure(us, q * dt);
    }
}

void ExplicitFvSolver::updateNodes(double dt, const FvStepForcing& forcing) {
    if (water_tracking_) {
        for (int f : active_faces_)
            bookFaceWater(f, dt);
    }

    perf::GatedTimer _pt(perf::sec_fv_nodeupdate);
    const int nn = mesh_->n_nodes();

    // Net face volume arriving at a node over this substep, which is exactly
    // what the loop below is about to add to its storage.
    auto arrived = [&](std::size_t un) {
        double sum = 0.0;
        for (int p = mesh_->node_face_ptr[un]; p < mesh_->node_face_ptr[un + 1]; ++p) {
            const auto up = static_cast<std::size_t>(p);
            sum += mesh_->node_face_sign[up] *
                   f_mass_[static_cast<std::size_t>(mesh_->node_face_idx[up])];
        }
        return sum * dt;
    };
    limitStructureFlows(dt, forcing, arrived);
    refreshDummyFlows(dt, forcing, arrived);

    // Lateral the incident cells refused at their rim this substep
    // (injectDivertedLateral) — booked before the ledger loop so a pondable
    // node demoted by it integrates the bucket path in this same substep.
    bookLateralSpills(nullptr);

    // Snapshot rule (settle_snapshot_ in the header): what settleAlgebraicNode
    // asks about a pass-through junction's cells is answered from the cells as
    // they stand here, before any junction of this loop has written to one.
    if (settle_snapshot_) {
        settle_press_.resize(static_cast<std::size_t>(nn));
        for (int n = 0; n < nn; ++n) {
            const auto un = static_cast<std::size_t>(n);
            settle_press_[un] = (node_pass_[un] && incidentPressurized(un)) ? 1 : 0;
        }
        settle_snapshot_live_ = true;
    }

    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (mesh_->node_kind[un] == kNodeVirtual) {
            const int face = mesh_->node_vj_face[un];
            if (face >= 0) {
                // A splice has no storage: the same accepted face volume
                // arrives and departs, including during flow reversal.
                bookSpliceReceipt(un, f_mass_[static_cast<std::size_t>(face)], dt);
            }
            continue;
        }

        double sum_faces = 0.0;
        const int b = mesh_->node_face_ptr[un];
        const int e = mesh_->node_face_ptr[un + 1];
        for (int p = b; p < e; ++p) {
            const auto up = static_cast<std::size_t>(p);
            sum_faces += mesh_->node_face_sign[up] *
                         f_mass_[static_cast<std::size_t>(mesh_->node_face_idx[up])];
        }
        node_exch_[un] += sum_faces * dt;
        for (int p2 = b; p2 < e; ++p2) {
            const auto up2 = static_cast<std::size_t>(p2);
            const double q = mesh_->node_face_sign[up2] *
                             f_mass_[static_cast<std::size_t>(mesh_->node_face_idx[up2])];
            if (q > 0.0)
                node_in_[un] += q * dt;
            else
                node_out_[un] -= q * dt;
        }
        bookDivertedLateral(un, dt, forcing);

        if (forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un])) {
            // Stage boundary (outfalls, tide/time-series). The head is imposed;
            // the conduit exchange is whatever the Riemann solver produced
            // against the ghost, and the volume ledger is not ours to keep.
            state_->node_head[un] = forcing.node_fixed_head[un];
            continue;
        }

        const double q_lat = nodeLateral(forcing, un) + node_qstruct_[un] + nodeQDummy(un);

        if (algebraicActive(n)) {
            settleAlgebraicNode(
                n, capWithdrawal(un, node_carry_[un] + dt * (sum_faces + q_lat), dt, forcing));
            continue;
        }

        const double v_prev = state_->node_volume[un];
        double vol = capWithdrawal(un, v_prev + dt * (sum_faces + q_lat), dt, forcing);
        // A demoted pondable junction floors at its phantom base, not at zero:
        // the base is not water, so drawing it would create the difference.
        const double v_floor = pondBase(un);
        if (vol < v_floor) {
            if (water_tracking_)
                water_.node_deficit[un] += v_floor - vol;
            vol = v_floor;
        }
        // A SPENT pond: its faces asked for more than the pond and everything
        // that arrived with it (vol less what the limiter refused them ends
        // below the base), so the rim no longer binds. Hand what stands above
        // the base back to the algebraic path as carry, with any carry the
        // junction kept beside the pond (bookLateralSpills); the junction solve
        // then sets the head, and settleAlgebraicNode re-ponds the node if the
        // rim binds again. The bucket could not do this on its own: its faces
        // may draw only the pond, so an inflow that refilled the pond every
        // substep held the head on the rim for as long as it ran (Bellinge,
        // 2026-12-18: some 290 junctions on their rims for hours after the
        // first burst, carrying the flow DW carried below them).
        //
        // A pond its faces could not empty against what arrived stays a pond:
        // returned, a junction surcharged at its rim alternated between the two
        // paths and its 2D exchange reversed with it. So does an account above
        // v_full: algebraicActive reads such a volume as a pond, whose base is
        // not water, and the next spent pond counted the carry a second time
        // (-0.30 % routing continuity on the coupled Bellinge window).
        if (pond_refused_[un] > 0.0) {
            const double refused = pond_refused_[un];
            pond_refused_[un] = 0.0;
            const double carry = node_carry_[un] + vol - v_floor;
            if (vol - refused < v_floor && carry <= node_vfull_[un]) {
                node_carry_[un] = carry;
                state_->node_volume[un] = std::max(0.0, carry);
                continue;
            }
        }

        double depth = nodeDepthFromVolume(n, vol);
        applyNodeCapacity(n, v_prev, vol, depth);
        state_->node_volume[un] = vol;
        state_->node_head[un] = mesh_->node_invert[un] + depth;
    }
    settle_snapshot_live_ = false;
}

// Dispose of an algebraic junction's window residual — the balance the root
// solve did not close exactly (solve tolerance, cell-side limiter scaling).
// The head was set by the solve and is NOT recomputed here; volume is a
// derived diagnostic. Three destinations, in order:
//   flooding  — head clamped at the sealed ceiling and still net inflow;
//   ponding   — head at the rim of a pondable node: the surplus becomes REAL
//               water on the ponded area, and algebraicActive() demotes the
//               node to the bucket path until it drains back below v_full;
//   carry     — everything else (positive or negative), bled into the next
//               solve's forcing. Exact conservation, no storage timescale.
void ExplicitFvSolver::settleAlgebraicNode(int n, double carry) {
    const auto un = static_cast<std::size_t>(n);
    const double invert = mesh_->node_invert[un];
    const double depth = std::max(0.0, state_->node_head[un] - invert);
    const double full = mesh_->node_full_depth[un];
    // A node re-promoting from a demoted (ponded) spell arrives with its
    // bucket volume still published; fold the WATER in it — what stands above
    // the phantom v_full base — into the carry so the transition cannot
    // orphan it. Folding the base too re-ponded 1.17 m3 that never existed
    // every time a pond drained back to the rim (1D pond fixture: +168 m3 on
    // a 73 m3 inflow, 2026-11-07). In normal operation the published volume
    // IS the carry and this is a no-op.
    const double published = std::max(0.0, state_->node_volume[un] - pondBase(un));
    const double ledger = std::max(0.0, node_carry_[un]);
    if (published > ledger)
        carry += published - ledger;
    if (carry > 0.0 && full > 0.0) {
        const double eps = 1.0e-9;
        if (mesh_->node_can_pond[un]) {
            if (depth >= full - eps) {
                state_->node_volume[un] = node_vfull_[un] + carry;
                state_->node_head[un] = invert + nodeDepthFromVolume(n, state_->node_volume[un]);
                node_carry_[un] = 0.0;
                return;
            }
        } else if (depth >= full + mesh_->node_sur_depth[un] - eps) {
            flood_vol_[un] += carry;
            node_carry_[un] = 0.0;
            state_->node_volume[un] = 0.0;
            return;
        }
    }
    // PASS-THROUGH node: no solve will ever bleed this carry back, and a
    // nonzero carry REVOKES the splice at the next forcing refresh (the
    // clean test) — which is exactly how every width-varying junction
    // silently fell back to the lossy head solve at steady state (the two
    // prismatic views of a spliced non-prismatic face legitimately disagree
    // by O(ΔB) in mass flux each step; SWASHES §3.5 finding, 2026-08-13).
    // Dispose the residual as VOLUME in the incident cells instead — they
    // are where an interface junction's water physically stands — split
    // evenly, zero momentum. Anything a near-dry cell cannot absorb stays
    // in the carry and demotes the node next step (conservative fallback).
    //
    // Never into a PRESSURIZED cell. Above the crown a cell's storage is the
    // Preissmann slot, t_slot·dx, so the O(ΔB) window residual that is
    // harmless as free-surface volume lands as hundreds of metres of head
    // (Bellinge 2026-09-05: single-step spikes to 0.7–1.8 km at width-step
    // junctions, recovering within the next step). Bank it instead — the
    // banked carry is also what hands the junction to the solved path at
    // the next refresh (refreshStructFlows), where the solve absorbs the
    // residual as forcing.
    const bool pass_pressurized =
        settle_snapshot_live_ ? settle_press_[un] != 0 : incidentPressurized(un);
    if (!node_pass_.empty() && node_pass_[un] && carry != 0.0 && !pass_pressurized) {
        double left = carry;
        const int b = mesh_->node_face_ptr[un];
        const int e = mesh_->node_face_ptr[un + 1];
        const int deg = (e > b) ? (e - b) : 1;
        for (int p = b; p < e; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
            const int c = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (c < 0)
                continue;
            const auto uc = static_cast<std::size_t>(c);
            const double dx = mesh_->cell_dx[uc];
            double a_new = state_->cell_a[uc] + (carry / static_cast<double>(deg)) / dx;
            if (a_new < 0.0)
                a_new = 0.0;
            if (water_tracking_) {
                auto& port =
                    mesh_->face_cl[uf] == c ? water_.face_lateral_left : water_.face_lateral_right;
                port[uf] += (a_new - state_->cell_a[uc]) * dx;
            }
            left -= (a_new - state_->cell_a[uc]) * dx;
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
            perf::count(perf::n_fv_invert);
            const double h_new = k::depthOfArea(g, a_new);
            state_->cell_a[uc] = a_new;
            state_->cell_h[uc] = h_new;
            cell_eta_[uc] = mesh_->cell_zb[uc] + h_new;
            cacheClosure(uc, g, h_new);
            if (h_new <= k::kDryDepth) {
                state_->cell_q[uc] = 0.0;
                cell_u_[uc] = 0.0;
            } else {
                cell_u_[uc] = state_->cell_q[uc] / a_new;
            }
        }
        node_carry_[un] = (std::fabs(left) > 1.0e-12) ? left : 0.0;
        state_->node_volume[un] = std::max(0.0, node_carry_[un]);
        return;
    }
    // Published volume is the REAL water the node holds — the carry ledger
    // and nothing else. An algebraic junction is an interface: the water at
    // its head stands in the incident cells, and publishing V(depth) on top
    // books the same water twice. Measured: a 120-junction chain read a
    // -0.6 % routing continuity error purely from that phantom storage
    // (legacy DW keeps the same convention — junction storage is excluded
    // from its balance).
    node_carry_[un] = carry;
    state_->node_volume[un] = std::max(0.0, carry);
}

// ===========================================================================
// Diverted lateral: rim cap and spill booking (face_a_rim_ in the header)
// ===========================================================================

double ExplicitFvSolver::injectDivertedLateral(std::size_t uc, double a_new, double dt,
                                               double inv_dx) {
    const double add = dt * cell_qlat_[uc] * inv_dx;
    // Withdrawals are not capped (the a_new >= 0 clamp that follows handles
    // them), and a cell with no rimmed face takes the whole inflow as before.
    if (add <= 0.0 || face_a_rim_.empty()) {
        if (water_tracking_ && a_new + add < 0.0 && add < 0.0) {
            double requested = 0;
            const int faces[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
            for (int f : faces) {
                int n = mesh_->face_node[f];
                if (n < 0)
                    n = mesh_->face_vj_node[f];
                if (n >= 0 && node_lat_div_[n] && forcing_ && forcing_->node_lateral)
                    requested += std::max(0.0, -0.5 * forcing_->node_lateral[n] * dt);
            }
            const double refused = std::min(requested, -(a_new + add) / inv_dx);
            if (requested > 0)
                for (int f : faces) {
                    int n = mesh_->face_node[f];
                    if (n < 0)
                        n = mesh_->face_vj_node[f];
                    if (n < 0 || !node_lat_div_[n] || !forcing_ || !forcing_->node_lateral)
                        continue;
                    const double share =
                        std::max(0.0, -0.5 * forcing_->node_lateral[n] * dt) / requested;
                    auto& row = mesh_->face_cl[f] == static_cast<int>(uc)
                                    ? water_.face_lateral_left
                                    : water_.face_lateral_right;
                    row[f] += refused * share;
                }
        }
        return a_new + add;
    }
    const int faces[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
    int f_rim = -1;
    double a_rim = std::numeric_limits<double>::infinity();
    for (const int f : faces) {
        const auto uf = static_cast<std::size_t>(f);
        if (face_a_rim_[uf] < a_rim) {
            a_rim = face_a_rim_[uf];
            f_rim = f;
        }
    }
    if (f_rim < 0 || a_new + add <= a_rim)
        return a_new + add;
    // The lowest rim binds first, as it would for two manholes on one pipe.
    // Nothing already in the cell is removed — water its neighbours pushed
    // above the rim stays and drains through the fluxes; only the INJECTION
    // is refused, and the refused volume is banked for the node update.
    const double room = std::max(0.0, a_rim - a_new);
    face_lat_spill_[static_cast<std::size_t>(f_rim)] += (add - room) / inv_dx;
    if (water_tracking_)
        water_.face_spill[static_cast<std::size_t>(f_rim)] += (add - room) / inv_dx;
    return a_new + room;
}

void ExplicitFvSolver::bookLateralSpills(const std::vector<int>* nodes) {
    if (face_lat_spill_.empty())
        return;
    auto book = [&](int n) {
        const auto un = static_cast<std::size_t>(n);
        if (!node_pass_static_[un])
            return; // only their faces carry a rim
        double spill = 0.0;
        for (int p = mesh_->node_face_ptr[un]; p < mesh_->node_face_ptr[un + 1]; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
            spill += face_lat_spill_[uf];
            face_lat_spill_[uf] = 0.0;
        }
        if (spill <= 0.0)
            return;
        if (mesh_->node_can_pond[un]) {
            // Same destination as settleAlgebraicNode's ponding branch: real
            // water on the ponded area. algebraicActive() then reads the node
            // as demoted and the ledger loop that follows integrates it on the
            // bucket path, head from volume, until it drains below v_full.
            state_->node_volume[un] = std::max(state_->node_volume[un], node_vfull_[un]) + spill;
        } else {
            flood_vol_[un] += spill;
        }
    };
    if (nodes) {
        for (const int n : *nodes)
            book(n);
    } else {
        const int nn = mesh_->n_nodes();
        for (int n = 0; n < nn; ++n)
            book(n);
    }
}

// ===========================================================================
// frictionFor — Manning, or the force main's own pressurized law
// ===========================================================================

// A FORCE_MAIN carries a Hazen-Williams C or a Darcy-Weisbach roughness height,
// not a Manning n. PostParseResolver substitutes an equivalent n so the free-
// surface reaches of the same model still march (and it applies that
// substitution to FV already), but once the main is FULL the equivalent n is
// the wrong law: DW switches to forcemain::getFricSlope_HW/_DW there, and
// without this FV kept using Manning at all depths and got the surcharge head
// loss wrong.
//
// Both forms are the same semi-implicit update — Manning's
// 1 + Δt·g·(n/φ)²·|u|/R^(4/3) IS 1 + Δt·g·S_f/|u| — so only S_f differs.
// HW vs DW is chosen exactly as DW chooses it (DynamicWave.cpp:2134): a
// Darcy-Weisbach roughness height is a small length, a Hazen-Williams C is
// order 100.
//
// The friction laws come from HydClosureKernels.hpp — the same bodies
// ForceMain.cpp's public entry points forward to — so this compiles unchanged
// for the device backend (plan §5.1).
double ExplicitFvSolver::frictionFor(const FvGeometry& g, double roughness, double rough_factor,
                                     double q, double u, double a, double h, double dt, double r,
                                     double ks, double bed_width, double bed_ks) const {
    perf::count(perf::n_fv_geom_hydrad);
    // Above a closed conduit's crown the slot stores water but carries none: Sf is the conveyance
    // velocity's, q / a_crown, and acts over the whole area, as the pressure gradient does, so a
    // pressurized reach falls at Sf(q / a_crown) whatever the slot width (benchmarks issue #2).
    const bool slot = !g.is_open && a > g.a_crown;
    const double uc = slot ? q / g.a_crown : u;
    if (g.xs.type == static_cast<int>(XSectShape::FORCE_MAIN) && h >= g.y_full) {
        const double absu = std::fabs(u);
        if (absu <= 0.0)
            return q;
        const double sf = (roughness < 1.0) ? hydkernels::fricSlopeDW(uc, r, roughness)
                                            : hydkernels::fricSlopeHW(uc, r, roughness);
        return q / (1.0 + dt * k::kGravity * sf / absu);
    }
    // A conduit with a flat bed ([REACTION_BED]): wall and bed share the perimeter.
    if (bed_width > 0.0)
        return q / (1.0 + dt *
                              k::frictionGammaBed(std::fabs(uc), r,
                                                  (slot ? g.a_crown : a) / g.barrel_scale,
                                                  rough_factor, ks, bed_width, bed_ks) *
                              (slot ? a / g.a_crown : 1.0));
    // FV_FRICTION DARCY_WEISBACH: the sink g*a*Sf(uc) over q, with Sf = f uc^2 / (8 g R).
    if (ks > 0.0)
        return q /
               (1.0 + dt * k::frictionGammaDW(std::fabs(uc), r, ks) * (slot ? a / g.a_crown : 1.0));
    // frictionUpdate's sink is rf*|u|*q/R^(4/3); g*a*Sf(uc) is u = uc * a / a_crown.
    return k::frictionUpdate(q, slot ? uc * (a / g.a_crown) : u, r, dt, rough_factor);
}

// ===========================================================================
// applyNodeCapacity — ponding, surcharge depth, flooding (DW parity)
// ===========================================================================

void ExplicitFvSolver::applyNodeCapacity(int node, double v_prev, double& vol, double& depth) {
    const auto un = static_cast<std::size_t>(node);
    const double full = mesh_->node_full_depth[un];
    if (full <= 0.0 || depth <= full)
        return;

    const double v_full = nodeVolumeFromDepth(node, full);

    if (mesh_->node_can_pond[un]) {
        // Ponded: the water is not lost — the depth already carries the ponded
        // tail, because the volume/depth conversions know about it. What is
        // missing is the REPORT: the rate crossing the rim is still a flooding
        // rate under DW, and the routing mass balance leaves it out on its own
        // (it books flooding only while volume <= full_volume). Skipping it
        // here left the Node Flooding Summary empty however deep the pond got.
        flood_vol_[un] += std::max(vol - std::max(v_prev, v_full), 0.0);
        return;
    }

    // Sealed: the head may rise SURCHARGE_DEPTH above the rim before the node
    // spills, exactly as a bolted cover holds pressure under DW. Capping at the
    // rim instead made every surcharged junction flood early — and left the
    // Node Surcharge Summary permanently empty.
    const double y_max = full + mesh_->node_sur_depth[un];
    if (depth <= y_max)
        return;

    const double v_max = nodeVolumeFromDepth(node, y_max);
    flood_vol_[un] += vol - v_max;
    vol = v_max;
    depth = y_max;
}

// ===========================================================================
// Implicit dispersion (D-FV1) — forwarder (phase E0, body in
// transport/fvkernels/SpeciesTransportKernels.cpp)
// ===========================================================================

void ExplicitFvSolver::dispersionSolve(double dt) {
    transport::fvkernels::dispersionSolve(speciesKernelView(), dt);
}

// ===========================================================================
// Step-rejection snapshot
// ===========================================================================

void ExplicitFvSolver::saveState() {
    perf::GatedTimer _pt(perf::sec_fv_savestate);
    perf::count(perf::n_fv_savestate);
    save_cell_a_ = state_->cell_a;
    save_cell_q_ = state_->cell_q;
    save_cell_phi_ = state_->cell_phi;
    save_node_vol_ = state_->node_volume;
    save_node_head_ = state_->node_head;
    save_exch_ = node_exch_;
    save_in_ = node_in_;
    save_out_ = node_out_;
    save_flood_ = flood_vol_;
    save_qint_ = cell_q_int_;
    save_carry_ = node_carry_;
    save_dummy_ = dummy_vol_;
    save_applied_ = struct_applied_vol_;
    save_unmet_ = unmet_withdrawal_;
    if (water_tracking_)
        save_water_ = water_;
    if (tpa_)
        save_tpa_ = state_->cell_tpa; // regime flags roll back with
                                      // the state that set them (#156)
}

void ExplicitFvSolver::restoreState() {
    perf::GatedTimer _pt(perf::sec_fv_restore);
    perf::count(perf::n_fv_restore);
    state_->cell_a = save_cell_a_;
    state_->cell_q = save_cell_q_;
    state_->cell_phi = save_cell_phi_;
    state_->node_volume = save_node_vol_;
    state_->node_head = save_node_head_;
    node_exch_ = save_exch_;
    node_in_ = save_in_;
    node_out_ = save_out_;
    flood_vol_ = save_flood_;
    cell_q_int_ = save_qint_;
    node_carry_ = save_carry_;
    dummy_vol_ = save_dummy_;
    struct_applied_vol_ = save_applied_;
    unmet_withdrawal_ = save_unmet_;
    if (water_tracking_)
        water_ = save_water_;
    // Spill banked by the cells is drained by the node update of the same
    // substep, so nothing should be pending here; a rolled-back step must not
    // leave any to be booked against the restored state.
    std::fill(face_lat_spill_.begin(), face_lat_spill_.end(), 0.0);
    std::fill(pond_refused_.begin(), pond_refused_.end(), 0.0);
    perf::count(perf::n_fv_invert_restore, static_cast<long>(mesh_->n_cells()));
    if (tpa_)
        state_->cell_tpa = save_tpa_; // BEFORE refreshDepths: h(A)
                                      // is regime-dependent (#156)
    refreshDepths();                  // cell_h / eta / u are derived
}

// ===========================================================================
// Substep and time integration
// ===========================================================================

bool ExplicitFvSolver::anyPressurizedCell() const {
    if (!opts_.pressurized_implicit)
        return false;
    const int nc = mesh_->n_cells();
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (!cell_active_[uc])
            continue;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        if (!g.is_open && state_->cell_h[uc] >= g.y_crown)
            return true;
    }
    return false;
}

bool ExplicitFvSolver::nodePressFolded(int n) const {
    const auto un = static_cast<std::size_t>(n);
    if (!algebraicActive(n))
        return false;
    if (forcing_ && forcing_->node_fixed_head && std::isfinite(forcing_->node_fixed_head[un]))
        return false;
    const int b = mesh_->node_face_ptr[un];
    const int e = mesh_->node_face_ptr[un + 1];
    if (e <= b)
        return false;
    for (int p = b; p < e; ++p) {
        const int f = mesh_->node_face_idx[static_cast<std::size_t>(p)];
        if (PressurizedHeadSolver::faceModeOf(*mesh_, *state_, f) != PressurizedHeadSolver::kFull)
            return false;
    }
    return true;
}

PressurizedView ExplicitFvSolver::pressView(const FvStepForcing& forcing) {
    PressurizedView pv;
    pv.mesh = mesh_;
    pv.state = state_;
    pv.opts = &opts_;
    pv.forcing = &forcing;
    pv.f_mass = f_mass_.data();
    pv.f_sstar = f_sstar_.data();
    pv.f_state_l = f_state_l_.data();
    pv.f_state_r = f_state_r_.data();
    pv.f_flux = f_flux_.data();
    pv.cell_eta = cell_eta_.data();
    pv.cell_u = cell_u_.data();
    pv.active_faces = &active_faces_;
    pv.cell_active = &cell_active_;
    pv.node_qstruct = &node_qstruct_;
    pv.node_carry = &node_carry_;
    pv.node_alg = &node_alg_;
    pv.node_pass = &node_pass_;
    pv.node_vfull = &node_vfull_;
    pv.node_lat_div = &node_lat_div_;
    pv.cell_qlat = &cell_qlat_;
    pv.uf_grad = &uf_grad_; // empty unless unsteady_friction (issue #156)
    return pv;
}

bool ExplicitFvSolver::takeSubstep(double dt, const FvStepForcing& forcing) {
    perf::GatedTimer _pt(perf::sec_fv_substep_other);
    if (tpa_)
        updateTpaFlags(); // once per substep, before reconstruction;
                          // rolled back with the state on rejection
    reconstructState();
    computeFluxes();
    // R2a: derive the pressurized subset BEFORE the node pass, so the node
    // pass can leave the folded junctions to the implicit solve.
    press_step_ = false;
    if (opts_.pressurized_implicit) {
        PressurizedView pv = pressView(forcing);
        press_step_ = press_.classify(pv);
    }
    relaxNodeFluxes(dt, forcing); // BEFORE limiting: the limiter must bound
                                  // the flux that is actually applied
    if (opts_.unsteady_friction != 0)
        computeUfGradients(nullptr); // old-state snapshot (issue #156);
                                     // BEFORE the implicit solve, whose
                                     // face fold consumes the same snapshot
                                     // (nothing between here and updateCells
                                     // writes cell_u_ or the cell state)
    if (press_step_) {
        // The implicit acoustic solve: overwrites the implicit faces'
        // entries in f_mass_ (the single flux ledger), so everything
        // downstream — limiter, transport, cell and node updates —
        // integrates the solved discharges with no further branching.
        PressurizedView pv = pressView(forcing);
        if (pressure_candidate_) {
            pressure_result_ = press_.solveCandidate(pv, dt, pressure_controls_);
            if (!pressure_result_.converged())
                return false;
        } else
            press_.solve(pv, dt);
    }
    limitPositivity(dt);
    reconstructScalars(dt); // AFTER limiting: the species must ride on the
                            // same water the hydrodynamics moved
    updateCells(dt, forcing);
    updateNodes(dt, forcing);
    if (press_step_) {
        // Slave the pressurized cells' momentum to the solved face
        // discharges — the collocated Q must carry no explicit acoustic
        // residue, or the instability re-enters through the predictor.
        PressurizedView pv = pressView(forcing);
        press_.finalizeCells(pv);
        if (pressure_candidate_ && !press_.verifyCandidateEndpoint(pv, dt, pressure_controls_)) {
            pressure_result_.status = NonlinearPressureStorage::Status::EndpointResidualFailure;
            return false;
        }
    }
    // Same-substep column-separation floor (issue #156 R4d). The entry/exit
    // rule at the TOP of this function applies the floor to the state the
    // substep STARTED from, so a single substep could overshoot it and carry
    // the overshoot through the post-step census and the next reconstruction
    // (measured −35 ft at the crest on the diverged e3 RK2 run, against the
    // −30 ft physical limit). Apply the exit in the substep that crosses the
    // floor — same action as updateTpaFlags' refresh(0): regime change with
    // regime-true h, no mass touched.
    if (tpa_) {
        const int nc2 = mesh_->n_cells();
        for (int c = 0; c < nc2; ++c) {
            const auto uc = static_cast<std::size_t>(c);
            if (!cell_active_[uc] || state_->cell_tpa[uc] == 0)
                continue;
            const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
            const double a = state_->cell_a[uc];
            if (a >= g.a_crown - g.t_slot * kCavHead)
                continue;
            state_->cell_tpa[uc] = 0;
            const double h2 = k::depthOfArea(g, a);
            state_->cell_h[uc] = h2;
            cell_eta_[uc] = mesh_->cell_zb[uc] + h2;
            cacheClosure(uc, g, h2);
        }
    }
    dispersionSolve(dt);
    return true;
}

void ExplicitFvSolver::rkSave() {
    rk_cell_a_ = state_->cell_a;
    rk_cell_q_ = state_->cell_q;
    rk_cell_phi_ = state_->cell_phi;
    rk_node_vol_ = state_->node_volume;
    rk_node_head_ = state_->node_head;
    rk_exch_ = node_exch_;
    rk_in_ = node_in_;
    rk_out_ = node_out_;
    rk_flood_ = flood_vol_;
    rk_qint_ = cell_q_int_;
    rk_carry_ = node_carry_;
    rk_dummy_ = dummy_vol_;
    rk_applied_ = struct_applied_vol_;
    rk_unmet_ = unmet_withdrawal_;
    if (water_tracking_)
        rk_water_ = water_;
    if (tpa_)
        rk_tpa_ = state_->cell_tpa;
}

void ExplicitFvSolver::rkAverage(const FvStepForcing& forcing) {
    auto avg = [](std::vector<double>& cur, const std::vector<double>& old) {
        for (std::size_t i = 0; i < cur.size(); ++i)
            cur[i] = 0.5 * (old[i] + cur[i]);
    };
    // Average scalar inventory before overwriting either stage area.
    const auto nc = state_->cell_a.size();
    for (int s = 0; s < state_->n_species; ++s) {
        const auto base = static_cast<std::size_t>(s) * nc;
        for (std::size_t i = 0; i < nc; ++i) {
            const double final_area = state_->cell_a[i];
            const double sum_area = rk_cell_a_[i] + final_area;
            state_->cell_phi[base + i] = (sum_area > 0.0)
                                             ? (rk_cell_a_[i] * rk_cell_phi_[base + i] +
                                                final_area * state_->cell_phi[base + i]) /
                                                   sum_area
                                             : rk_cell_phi_[base + i];
        }
    }
    avg(state_->cell_a, rk_cell_a_);
    avg(state_->cell_q, rk_cell_q_);

    // Node depth is averaged through the VOLUME, not the head: volume is the
    // conserved variable, and averaging head instead would move water in and
    // out of a storage node's non-linear curve. Fixed-head nodes are unaffected
    // — both stages imposed the same head.
    rk_crossed_.clear();
    for (int n = 0; n < mesh_->n_nodes(); ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (mesh_->node_kind[un] == kNodeVirtual)
            continue;
        if (forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un])) {
            state_->node_head[un] = 0.5 * (rk_node_head_[un] + state_->node_head[un]);
            continue;
        }
        // A pondable junction holds its water as a pond above the v_full base
        // (which is not water) while it ponds, and as the carry ledger while it
        // is algebraic. One that crossed its rim between Uⁿ and the second
        // stage cannot average either form alone: the volume average mixes the
        // base with water and the carry average misses the pond. Average the
        // water and settle it after the carry average below.
        if (const double base = pondBase(un);
            base > 0.0 && (rk_node_vol_[un] > base) != (state_->node_volume[un] > base)) {
            const double w0 = rk_carry_[un] + std::max(0.0, rk_node_vol_[un] - base);
            const double w2 = node_carry_[un] + std::max(0.0, state_->node_volume[un] - base);
            rk_crossed_.emplace_back(un, 0.5 * (w0 + w2));
            state_->node_head[un] = 0.5 * (rk_node_head_[un] + state_->node_head[un]);
            continue;
        }
        if (algebraicActive(n)) {
            // Head is the solved variable here; the published volume is the
            // carry ledger (the node's only real water), which avg_delta below
            // averages on its own.
            state_->node_head[un] = 0.5 * (rk_node_head_[un] + state_->node_head[un]);
            state_->node_volume[un] = std::max(0.0, node_carry_[un]);
            continue;
        }
        const double vol = 0.5 * (rk_node_vol_[un] + state_->node_volume[un]);
        state_->node_volume[un] = vol;
        state_->node_head[un] = mesh_->node_invert[un] + nodeDepthFromVolume(n, vol);
    }

    // Ledger DELTAS, not totals: the two stages each booked a full Δt of flux,
    // and the step transported the average of the two.
    auto avg_delta = [](std::vector<double>& cur, const std::vector<double>& base) {
        for (std::size_t i = 0; i < cur.size(); ++i)
            cur[i] = base[i] + 0.5 * (cur[i] - base[i]);
    };
    avg_delta(node_exch_, rk_exch_);
    avg_delta(node_in_, rk_in_);
    avg_delta(node_out_, rk_out_);
    avg_delta(flood_vol_, rk_flood_);
    avg_delta(cell_q_int_, rk_qint_);
    avg_delta(node_carry_, rk_carry_);
    avg_delta(dummy_vol_, rk_dummy_);
    avg_delta(struct_applied_vol_, rk_applied_);
    avg_delta(unmet_withdrawal_, rk_unmet_);
    if (water_tracking_)
        water_.averageDelta(rk_water_);
    // A junction that crossed its rim keeps the second stage's form when the
    // averaged water allows it: a pond of what the averaged carry leaves, or a
    // carry of all of it. A carry above v_full would read as a pond whose base
    // is water (updateNodes), so that water ponds instead.
    for (const auto& [un, water] : rk_crossed_) {
        const int n = static_cast<int>(un);
        const double base = pondBase(un);
        const double pond = water - node_carry_[un];
        if (pond > 0.0 && (state_->node_volume[un] > base || water > base)) {
            state_->node_volume[un] = base + pond;
            state_->node_head[un] =
                mesh_->node_invert[un] + nodeDepthFromVolume(n, state_->node_volume[un]);
        } else {
            node_carry_[un] = water;
            state_->node_volume[un] = std::max(0.0, water);
        }
    }
    // Publish the accepted carry, not the unaveraged second-stage balance.
    // settleAlgebraicNode treats any excess published volume as real water
    // returning from ponding; a stale value would create it on the next step.
    for (int n = 0; n < mesh_->n_nodes(); ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (algebraicActive(n) &&
            !(forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un])))
            state_->node_volume[un] = std::max(0.0, node_carry_[un]);
    }

    // The regime latch travels with the state (issue #156 R4c) — the same
    // invariant saveState/restoreState carry for step rejection: h(A) must be
    // read in the regime that produced A. The averaged area anchors on Uⁿ,
    // exactly as a rollback does; leaving stage 2's flags here made the
    // refresh below read the average on whatever regime the SECOND stage
    // happened to end in. Anchoring is not a stability fix (measured: it does
    // not touch the RK2 x TPA amplification, which the divergence guard now
    // catches) — it is the file's own documented invariant, restored. The
    // next substep's updateTpaFlags re-derives transitions on the averaged
    // state as usual.
    if (tpa_)
        state_->cell_tpa = rk_tpa_;

    refreshDepths();
}

// ===========================================================================
// Local time stepping (plan §3.3)
// ===========================================================================

double ExplicitFvSolver::cellStableDt(int c) const {
    const auto uc = static_cast<std::size_t>(c);
    const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
    const double dx = mesh_->cell_dx[uc];

    double speed = 0.0;
    const double h = state_->cell_h[uc];
    // TPA (issue #156): a FLAGGED cell's fluxes run at the acoustic slot
    // celerity at ANY h — the signed slot line has no free-surface width, and
    // a sub-crown (or sub-invert, h < 0) sealed cell tiered on the table
    // width lands in a coarse tier its own acoustic exchange then detonates.
    // Same predicate the global census (censusDt::consider_cell) uses; the
    // LTS bounds were the one place the regime was missed (measured on E3:
    // the at-rest pressurized sloped column NaN'd inside the first report
    // step — P5 task-3 finding).
    const bool tpa_c = tpaCell(uc);
    if (tpa_c || h > k::kDryDepth) {
        speed = std::fabs(cell_u_[uc]) +
                k::celerity(state_->cell_a[uc],
                            tpa_c ? g.t_slot : cell_t_[uc]); // cached T(cell_h)
    }

    // The ghost a boundary face presents counts against THIS cell's step, for
    // the same reason the global census is face-based: a surcharged manhole
    // hands a part-full pipe a pressurized ghost running at the slot celerity,
    // and tiering the cell on its own free-surface speed would place it in a
    // coarse tier that cannot resolve what its own boundary is doing.
    const int faces[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
    for (const int f : faces) {
        const auto uf = static_cast<std::size_t>(f);
        const int nd = mesh_->face_node[uf];
        if (nd < 0)
            continue;
        // Pass-through junction (plan Phase 1e): bound the far cell's state,
        // which is what the face actually fluxes (see censusDt).
        const int far = census_pass_far_ ? passThroughFarCell(f, nd) : -1;
        if (far >= 0) {
            const auto ufar = static_cast<std::size_t>(far);
            const bool tpa_f = tpaCell(ufar);
            if (tpa_f || state_->cell_h[ufar] > k::kDryDepth) {
                const FvGeometry& gfar =
                    mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[ufar])];
                speed = std::max(speed, std::fabs(cell_u_[ufar]) +
                                            k::celerity(state_->cell_a[ufar],
                                                        tpa_f ? gfar.t_slot : cell_t_[ufar]));
            }
            continue;
        }
        const double hg = state_->node_head[static_cast<std::size_t>(nd)] - mesh_->face_zb[uf];
        if (hg <= k::kDryDepth)
            continue;
        perf::count(perf::n_fv_geom_area);
        perf::count(perf::n_fv_geom_width);
        speed = std::max(speed, std::fabs(cell_u_[uc]) +
                                    k::celerity(k::areaOfDepth(g, hg), k::widthOfDepth(g, hg)));
    }

    return (speed > 1.0e-12) ? opts_.cfl * dx / speed : 1.0e30;
}

double ExplicitFvSolver::algebraicNodeStableDt(int n) const noexcept {
    const auto un = static_cast<std::size_t>(n);
    const int b = mesh_->node_face_ptr[un];
    const int e = mesh_->node_face_ptr[un + 1];

    double store_min = std::numeric_limits<double>::max(); // min 0.5*dx*T
    double admit_sum = 0.0;                                // sum T*c

    for (int p = b; p < e; ++p) {
        const int f = mesh_->node_face_idx[static_cast<std::size_t>(p)];
        const auto uf = static_cast<std::size_t>(f);
        const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
        if (cell < 0)
            continue;
        const auto uc = static_cast<std::size_t>(cell);
        // Not gated on cell_active_, for the same reason nodeStableDt is not:
        // the tier schedule must not depend on whether compaction is on.
        const double h = state_->cell_h[uc];
        const bool tpa_c = tpaCell(uc); // full of water at any h (#156)
        if (!tpa_c && h <= k::kDryDepth)
            continue;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        const double t = tpa_c ? g.t_slot : cell_t_[uc]; // cached T(cell_h)
        if (t <= 0.0)
            continue;

        // Every live face contributes flux the junction has to balance.
        admit_sum += t * k::celerity(state_->cell_a[uc], t);

        // Only a PRESSURIZED face contributes the stiff storage. Below the
        // crown the slot has not engaged and the response is soft. A FLAGGED
        // cell is pressurized at any h (#156).
        if (tpa_c || h >= g.y_crown) {
            const double store = 0.5 * mesh_->cell_dx[uc] * t;
            if (store < store_min)
                store_min = store;
        }
    }

    if (store_min >= std::numeric_limits<double>::max() * 0.5)
        return 1.0e30;
    if (!(admit_sum > 0.0))
        return 1.0e30;
    const double tau = store_min / admit_sum;
    return (tau > 0.0) ? opts_.cfl * tau : 1.0e30;
}

double ExplicitFvSolver::nodeStableDt(int n) const {
    const auto un = static_cast<std::size_t>(n);
    if (mesh_->node_kind[un] == kNodeVirtual)
        return 1.0e30;
    // An algebraic junction has no volume state to bound, and its tier is
    // pinned to its finest incident cell in assignTiers so its faces fire
    // together. Its ghost-feedback limit is real (algebraicNodeStableDt) but
    // it must NOT be routed through dt_node: the pin discards the resulting
    // tier while dt_node still drags dt0 down, which desynchronises the
    // schedule. assignTiers applies it to the incident CELLS instead, which
    // is where the feedback actually destabilises the solution and what the
    // pin then follows.
    if (!node_alg_.empty() && node_alg_[un])
        return 1.0e30;
    // An outfall's head is IMPOSED (forcing.node_fixed_head) and its volume
    // ledger is never integrated — there is nothing for a bound to protect.
    // Legacy DW's node criterion skips outfalls for the same reason. Without
    // this skip the outfall's MIN_SURFAREA bucket sets a millisecond dt for
    // the whole network exactly as the junction buckets did.
    if (mesh_->node_kind[un] == kNodeOutfall)
        return 1.0e30;
    const double as = state_->node_surf_area[un];
    if (!(as > 0.0))
        return 1.0e30;

    double dt = 1.0e30;
    const int b = mesh_->node_face_ptr[un];
    const int e = mesh_->node_face_ptr[un + 1];
    for (int p = b; p < e; ++p) {
        const int f = mesh_->node_face_idx[static_cast<std::size_t>(p)];
        const auto uf = static_cast<std::size_t>(f);
        const int cell = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
        if (cell < 0)
            continue;
        const auto uc = static_cast<std::size_t>(cell);
        // Deliberately NOT gated on cell_active_: the tier schedule has to be
        // the same whether or not compaction is on (§6.10), and a dry cell is
        // excluded by its own depth test in either case.
        const double h = state_->cell_h[uc];
        const bool tpa_c = tpaCell(uc); // full of water at any h (#156)
        if (!tpa_c && h <= k::kDryDepth)
            continue;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        const double t = tpa_c ? g.t_slot : cell_t_[uc]; // cached T(cell_h)
        if (t <= 0.0)
            continue;
        dt = std::min(
            dt, k::faceCflDt(opts_.cfl, as / t, cell_u_[uc], k::celerity(state_->cell_a[uc], t)));
    }
    return dt;
}

int ExplicitFvSolver::assignTiers(double& dt0, int k_cap_override) {
    perf::GatedTimer _pt(perf::sec_fv_tier);
    const int nc = mesh_->n_cells();
    const int nf = mesh_->n_faces();
    const int nn = mesh_->n_nodes();

    // Transport stays on the global path. The Zalesak limiter (§6.11b) bounds
    // a cell's update against the extrema of its whole neighbourhood in one
    // synchronous sweep; under tiering the neighbours are at different times
    // and the antidiffusive correction has no single state to be bounded
    // against, so a tiered FCT would be a new scheme, not a scheduling change.
    if (state_->n_species > 0)
        return 1;

    static thread_local std::vector<double> dt_cell, dt_node;
    dt_cell.assign(static_cast<std::size_t>(nc), 1.0e30);
    dt_node.assign(static_cast<std::size_t>(nn), 1.0e30);

    // Every cell is tiered, active or not. Restricting this to the active set
    // would make the macro-cycle length depend on which cells compaction chose
    // to skip, and the schedule is what every volume's Δt is derived from —
    // the compacted run would then not merely skip work but integrate on a
    // different clock, breaking the §6.10 transparency contract outright.
    double dt_min = 1.0e30;
    int dt_argmin_cell = -1; // slot program R0: attribution
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        dt_cell[uc] = cellStableDt(c);
        if (tier_cap_hold_ > 0)
            dt_cell[uc] = std::min(dt_cell[uc], cell_dt_cap_[uc]);
        if (dt_cell[uc] < dt_min) {
            dt_min = dt_cell[uc];
            dt_argmin_cell = c;
        }
    }
    // The node's term is an EXPLICIT stability bound on an unconditionally
    // stable semi-implicit update; it stays in dt0 for ACCURACY (censusDt's
    // rationale). nodeStableDt() exempts algebraic junctions and outfalls, so
    // only storage-like nodes ever set the base step; every node is still
    // TIERED (dt_node feeds tier_of below).
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        dt_node[un] = nodeStableDt(n);
        if (dt_node[un] < dt_min) {
            dt_min = dt_node[un];
            dt_argmin_cell = -2; // node bound owns dt0
        }
    }
    // An ALGEBRAIC junction's ghost-feedback bound (algebraicNodeStableDt) is a
    // CFL constraint like any other, and CFL constraints are local -- so it
    // belongs on the entity that actually integrates state. A plain junction
    // does not: it has no volume, its head is the instantaneous solution of
    // sum Q_i(H) = 0, and assignTiers pins it to its finest incident cell so
    // every incident face is live when that solve happens. Routing the bound
    // through dt_node therefore buys nothing (the pin discards the tier) while
    // still dragging dt0 down -- all of the cost, none of the locality.
    //
    // Its incident CELLS are what integrate against the solved head, and they
    // are where the feedback shows up as oscillation, so the constraint lands
    // on them. Tier grading then spreads it outward one level at a time and
    // coarse cells keep advancing at 2^k*dt0, which is exactly the locality
    // tiering exists to provide.
    //
    // This MUST run before `dt0 = dt_min`: tightening dt_cell alone only moves
    // tier indices, while the base step the tiers are measured against stays
    // put -- an inconsistent schedule that changes answers without enforcing
    // anything.
    if (opts_.node_feedback_dt) {
        for (int n = 0; n < nn; ++n) {
            const auto un = static_cast<std::size_t>(n);
            if (node_alg_.empty() || !node_alg_[un])
                continue;
            const double dtn = algebraicNodeStableDt(n);
            if (dtn >= 1.0e29)
                continue;
            const int b = mesh_->node_face_ptr[un], e = mesh_->node_face_ptr[un + 1];
            for (int q = b; q < e; ++q) {
                const auto uf =
                    static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(q)]);
                const int cl = mesh_->face_cl[uf], cr = mesh_->face_cr[uf];
                if (cl >= 0)
                    dt_cell[static_cast<std::size_t>(cl)] =
                        std::min(dt_cell[static_cast<std::size_t>(cl)], dtn);
                if (cr >= 0)
                    dt_cell[static_cast<std::size_t>(cr)] =
                        std::min(dt_cell[static_cast<std::size_t>(cr)], dtn);
            }
            if (dtn < dt_min) {
                dt_min = dtn;
                dt_argmin_cell = -2;
            }
        }
    }

    if (!(dt_min > 0.0) || dt_min >= 1.0e29)
        return 1;
    dt0 = dt_min;

    // dt-argmin attribution (slot program R0), LTS path: counted once per
    // re-tier — coarser sampling than the global path's per-census count,
    // which is fine for a "who owns the step" ratio.
    if (dt_argmin_cell == -2) {
        ++dt_argmin_node_;
    } else if (dt_argmin_cell >= 0) {
        const auto uc = static_cast<std::size_t>(dt_argmin_cell);
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        const double h = state_->cell_h[uc];
        if (h >= g.y_full)
            ++dt_argmin_pressurized_;
        else if (h >= g.y_crown)
            ++dt_argmin_band_;
        else
            ++dt_argmin_free_;
    }

    int k_cap = std::min(std::max(opts_.lts_max_tiers, 1), kMaxLtsTiers);
    if (k_cap_override > 0)
        k_cap = std::min(k_cap, k_cap_override);
    auto tier_of = [&](double dt) -> int {
        if (dt >= 1.0e29)
            return k_cap - 1;
        const int k = static_cast<int>(std::floor(std::log2(dt / dt_min)));
        return std::min(std::max(k, 0), k_cap - 1);
    };

    cell_tier_.assign(static_cast<std::size_t>(nc), 0);
    node_tier_.assign(static_cast<std::size_t>(nn), 0);
    face_tier_.assign(static_cast<std::size_t>(nf), 0);

    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        cell_tier_[uc] = static_cast<std::uint8_t>(tier_of(dt_cell[uc]));
    }
    // FV_LTS_CROWN_TIER: a closed cell that crossed up into the slot within the last
    // kCrownTierHoldRetiers re-tiers steps at dt0, the global path's step. Each crossing overshoots
    // the slot in proportion to the cell's step, and the cell that just crossed is the one that
    // rings across its crown (FV_LTS_SPIKE_MECHANISM_2026-11-29: 99 % of the Bellinge jumps came
    // from cells that had up-crossed within 8 re-tiers). The grading below then brings the
    // neighbors to within one level, as for any fine cell.
    ++retier_count_;
    perf::count(perf::n_fv_lts_retier);
    if (opts_.lts_crown_tier) {
        long held = 0;
        for (int c = 0; c < nc; ++c) {
            const auto uc = static_cast<std::size_t>(c);
            if (cell_tier_[uc] == 0 || retier_count_ - cell_up_retier_[uc] > kCrownTierHoldRetiers)
                continue;
            if (tpaCell(uc) || mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])].is_open)
                continue;
            cell_tier_[uc] = 0;
            ++held;
        }
        perf::count(perf::n_fv_crown_tier, held);
    }
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        node_tier_[un] = static_cast<std::uint8_t>(tier_of(dt_node[un]));
    }

    // A structure link is a single flow applied as a source at one node and a
    // sink at the other. Let the two ends sit in different tiers and the same
    // discharge is integrated over different durations at each — the link
    // would create or destroy water in proportion to the tier gap. Pinning
    // both ends to tier 0 costs nothing (structures are a handful of links)
    // and keeps the pair exact.
    const int nstruct = static_cast<int>(mesh_->struct_link.size());
    for (int s = 0; s < nstruct; ++s) {
        const auto us = static_cast<std::size_t>(s);
        node_tier_[static_cast<std::size_t>(mesh_->struct_n1[us])] = 0;
        node_tier_[static_cast<std::size_t>(mesh_->struct_n2[us])] = 0;
    }

    // Grade the tiers: no face may span more than one level. Without this the
    // assignment is stable cell-by-cell but not as a scheme — a coarse cell
    // sitting directly against a much finer one holds a frozen state for its
    // whole window while the neighbour resolves a front trying to cross into
    // it, and the flux booked against that frozen state over 2^k substeps
    // overshoots. Measured on the pressurize/depressurize cycling gate: a 3 ft
    // pipe filling from both ends settled cleanly at a 2×, 4× and 8× spread
    // and not at all at 32×, because the open-channel cells ahead of the
    // filling bore sat five tiers above the pressurized cells behind it.
    // One-level grading is the standard admissibility condition for LTS on an
    // unstructured mesh, and it is cheap: the sweep converges in at most K
    // passes because every pass either lowers a tier or terminates.
    //
    // TPA takes no level at all where a flagged cell meets a part-full one, or at a
    // junction a flagged cell touches. The part-full cell takes the bore's inflow
    // and its crossing overshoots in proportion to its step; the flagged cell's
    // vent test reads its level. One tier coarser, it peaked a force main 40 %
    // over global stepping (small-pump-fm, 2026-12-20). FV_LTS_CROWN_TIER does not
    // reach it: that hold is for cells that HAVE crossed, and skips flagged ones.
    // Equal tiers can chain along alternating cells, so the sweep runs until
    // nothing changes; a pass only lowers tiers, and without TPA it still ends
    // within K passes.
    static thread_local std::vector<char> node_tpa;
    node_tpa.assign(static_cast<std::size_t>(nn), 0);
    if (tpa_) {
        for (int f = 0; f < nf; ++f) {
            const auto uf = static_cast<std::size_t>(f);
            const int c = (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
            if (mesh_->face_node[uf] >= 0 && c >= 0 && tpaCell(static_cast<std::size_t>(c)))
                node_tpa[static_cast<std::size_t>(mesh_->face_node[uf])] = 1;
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int f = 0; f < nf; ++f) {
            const auto uf = static_cast<std::size_t>(f);
            const int cl = mesh_->face_cl[uf];
            const int cr = mesh_->face_cr[uf];
            const int nd = mesh_->face_node[uf];
            std::uint8_t* a = (cl >= 0) ? &cell_tier_[static_cast<std::size_t>(cl)] : nullptr;
            std::uint8_t* b = (cr >= 0) ? &cell_tier_[static_cast<std::size_t>(cr)] : nullptr;
            if (!a && nd >= 0)
                a = &node_tier_[static_cast<std::size_t>(nd)];
            if (!b && nd >= 0)
                b = &node_tier_[static_cast<std::size_t>(nd)];
            if (!a || !b)
                continue;
            const bool same =
                (cl >= 0 && cr >= 0)
                    ? tpaCell(static_cast<std::size_t>(cl)) != tpaCell(static_cast<std::size_t>(cr))
                    : node_tpa[static_cast<std::size_t>(nd)] != 0;
            const int span = same ? 0 : 1;
            if (*a > *b + span) {
                *a = static_cast<std::uint8_t>(*b + span);
                changed = true;
            }
            if (*b > *a + span) {
                *b = static_cast<std::uint8_t>(*a + span);
                changed = true;
            }
        }
    }

    // A volume with no wave speed at all — dry and still — carries the cap
    // tier so grading cannot use it to drag a wet neighbour down, but it must
    // not SET the cycle length either: one dry pipe in a 10,000-pipe model
    // would otherwise pin every run to the maximum tier count.
    int k_max = 0;
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (dt_cell[uc] < 1.0e29)
            k_max = std::max<int>(k_max, cell_tier_[uc]);
    }
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (dt_node[un] < 1.0e29)
            k_max = std::max<int>(k_max, node_tier_[un]);
    }
    const int K = k_max + 1;
    if (K <= 1)
        return 1;

    // Dry volumes sit above k_max by construction; bring them into range so
    // the per-tier lists are addressable. They carry no flux either way.
    for (auto& t : cell_tier_)
        t = std::min<std::uint8_t>(t, static_cast<std::uint8_t>(K - 1));
    for (auto& t : node_tier_)
        t = std::min<std::uint8_t>(t, static_cast<std::uint8_t>(K - 1));

    // Algebraic junctions: pin the node to its FINEST incident cell so that
    // (via the face-tier min below) every incident face fires in one tier and
    // the flux-balance solve at firing time always sees all of them live. The
    // node itself is re-solved at every firing, so it never advances a frozen
    // state — the one-level-grading overshoot argument does not apply to it.
    {
        for (int n = 0; n < nn; ++n) {
            const auto un = static_cast<std::size_t>(n);
            if (!node_alg_[un])
                continue;
            std::uint8_t t = static_cast<std::uint8_t>(K - 1);
            const int nb = mesh_->node_face_ptr[un];
            const int ne = mesh_->node_face_ptr[un + 1];
            for (int p = nb; p < ne; ++p) {
                const auto uf =
                    static_cast<std::size_t>(mesh_->node_face_idx[static_cast<std::size_t>(p)]);
                const int cell =
                    (mesh_->face_cl[uf] >= 0) ? mesh_->face_cl[uf] : mesh_->face_cr[uf];
                if (cell >= 0)
                    t = std::min(t, cell_tier_[static_cast<std::size_t>(cell)]);
            }
            node_tier_[un] = t;
        }
    }

    // A face fires at the FINER of its two sides. That is what makes the
    // interface well defined: the coarse side never advances past a flux it
    // has not been handed, and the fine side never waits on one.
    for (int f = 0; f < nf; ++f) {
        const auto uf = static_cast<std::size_t>(f);
        int k = k_cap - 1;
        const int cl = mesh_->face_cl[uf];
        const int cr = mesh_->face_cr[uf];
        const int nd = mesh_->face_node[uf];
        if (cl >= 0)
            k = std::min<int>(k, cell_tier_[static_cast<std::size_t>(cl)]);
        if (cr >= 0)
            k = std::min<int>(k, cell_tier_[static_cast<std::size_t>(cr)]);
        if (nd >= 0)
            k = std::min<int>(k, node_tier_[static_cast<std::size_t>(nd)]);
        face_tier_[uf] = static_cast<std::uint8_t>(k);
    }

    cells_by_tier_.assign(static_cast<std::size_t>(K), {});
    faces_by_tier_.assign(static_cast<std::size_t>(K), {});
    nodes_by_tier_.assign(static_cast<std::size_t>(K), {});
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (!cell_active_[uc])
            continue;
        cells_by_tier_[cell_tier_[uc]].push_back(c);
        ++tier_occupancy_[cell_tier_[uc]];
    }
    for (const int f : active_faces_)
        faces_by_tier_[face_tier_[static_cast<std::size_t>(f)]].push_back(f);
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (mesh_->node_kind[un] == kNodeVirtual)
            continue;
        nodes_by_tier_[node_tier_[un]].push_back(n);
    }

    // Nested due-sets, built once here rather than per substep.
    due_f_upto_.assign(static_cast<std::size_t>(K), {});
    due_c_upto_.assign(static_cast<std::size_t>(K), {});
    due_n_upto_.assign(static_cast<std::size_t>(K), {});
    for (int j = 0; j < K; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (j > 0) {
            due_f_upto_[uj] = due_f_upto_[uj - 1];
            due_c_upto_[uj] = due_c_upto_[uj - 1];
            due_n_upto_[uj] = due_n_upto_[uj - 1];
        }
        due_f_upto_[uj].insert(due_f_upto_[uj].end(), faces_by_tier_[uj].begin(),
                               faces_by_tier_[uj].end());
        due_c_upto_[uj].insert(due_c_upto_[uj].end(), cells_by_tier_[uj].begin(),
                               cells_by_tier_[uj].end());
        due_n_upto_[uj].insert(due_n_upto_[uj].end(), nodes_by_tier_[uj].begin(),
                               nodes_by_tier_[uj].end());
    }

    acc_a_.assign(static_cast<std::size_t>(nc), 0.0);
    acc_q_.assign(static_cast<std::size_t>(nc), 0.0);
    acc_nvol_.assign(static_cast<std::size_t>(nn), 0.0);
    return K;
}

void ExplicitFvSolver::fireFaces(const std::vector<int>& faces, double dt0) {
    perf::GatedTimer _pt(perf::sec_fv_ltsfire);
    const int n = static_cast<int>(faces.size());
    if (n == 0)
        return;

    // Mark this base step's due set live, so the node relaxation below knows
    // which incident fluxes it may re-solve and which belong to another tier's
    // window (see faceIsLive).
    if (live_stamp_.size() != static_cast<std::size_t>(mesh_->n_faces()))
        live_stamp_.assign(static_cast<std::size_t>(mesh_->n_faces()), 0);
    all_faces_live_ = false; // only the due set is live
    ++live_gen_;
    if (live_gen_ == 0) { // wrapped: no stale match
        std::fill(live_stamp_.begin(), live_stamp_.end(), 0);
        live_gen_ = 1;
    }
    for (int i = 0; i < n; ++i)
        live_stamp_[static_cast<std::size_t>(faces[static_cast<std::size_t>(i)])] = live_gen_;

    perf::CounterBatch counters;
    // Phase timers of this pass. All but the node-solve timer stay open to the
    // end of the function, so a later one nests inside an earlier one and self
    // time leaves each phase its own part.
    perf::GatedTimer _pt_flux(perf::sec_fv_lts_flux);
    perf::count(perf::n_fv_lts_face_gate, (n >= kOmpMinFaces) ? 1L : 0L);
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(static) if (n >= kOmpMinFaces) private(counters)
#endif
    for (int i = 0; i < n; ++i)
        computeFaceFlux(faces[static_cast<std::size_t>(i)]);
    total_flux_ += n;

    // Same semi-implicit node coupling as the global path, applied at each
    // node's OWN tier step. Conservation is untouched for the same reason: the
    // correction lands in f_mass_, which is what gets booked into both incident
    // accumulators below.
    if (forcing_) {
        perf::GatedTimer _pt_nodes(perf::sec_fv_lts_nodes);
        static thread_local std::vector<char> touched;
        static thread_local std::vector<int> touched_nodes;
        // Clear only the previous discovery set; capacities can be shared by
        // successive solver instances on this thread, including smaller meshes.
        for (const int node : touched_nodes)
            touched[static_cast<std::size_t>(node)] = 0;
        touched.resize(acc_nvol_.size(), 0);
        touched_nodes.clear();
        for (const int f : faces) {
            const int nd = mesh_->face_node[static_cast<std::size_t>(f)];
            if (nd >= 0 && !touched[static_cast<std::size_t>(nd)]) {
                touched[static_cast<std::size_t>(nd)] = 1;
                touched_nodes.push_back(nd);
            }
        }
        perf::count(perf::n_fv_lts_touched, static_cast<long>(touched_nodes.size()));
        // Face order, deduplicated by the bitmap: the node solves are
        // independent, so the visiting order does not affect the result.
        // Algebraic junctions share one tier across their incident faces
        // (assignTiers pinning), so a touched node's faces are all in this
        // due set and the flux-balance solve is complete.
        solveNodes(
            touched_nodes,
            [&](int n) {
                return static_cast<double>(1 << node_tier_[static_cast<std::size_t>(n)]) * dt0;
            },
            *forcing_);
    }

    // Positivity, in VOLUME rather than rate: the faces in this set fire with
    // different Δt, so the draws are only commensurable once each is
    // multiplied by its own step. The volume a control volume can supply is
    // what it has published PLUS what has already accumulated for it — the
    // published value alone is stale by up to one coarse step.
    perf::GatedTimer _pt_positivity(perf::sec_fv_lts_positivity);
    static thread_local std::vector<double> out_cell, out_node;
    static thread_local std::vector<std::size_t> exporting_cells, exporting_nodes;
    static thread_local bool previous_sparse = false;
    // Dense firings retain the streaming implementation. Sparse firings only
    // reset exporters from the preceding call, in the old array dimensions.
    const bool sparse = faces.size() < acc_a_.size() / 4;
    if (sparse && previous_sparse) {
        for (const auto c : exporting_cells)
            out_cell[c] = 0.0;
        for (const auto node : exporting_nodes)
            out_node[node] = 0.0;
        out_cell.resize(acc_a_.size(), 0.0);
        out_node.resize(acc_nvol_.size(), 0.0);
    } else {
        out_cell.assign(acc_a_.size(), 0.0);
        out_node.assign(acc_nvol_.size(), 0.0);
    }
    exporting_cells.clear();
    exporting_nodes.clear();
    previous_sparse = sparse;
    const auto record_export = [&](auto& amounts, auto& exporters, int id, double volume) {
        const auto index = static_cast<std::size_t>(id);
        if (sparse && amounts[index] == 0.0 && volume != 0.0)
            exporters.push_back(index);
    };

    for (const int f : faces) {
        const auto uf = static_cast<std::size_t>(f);
        const double fa = f_mass_[uf];
        if (fa == 0.0)
            continue;
        const double vol = fa * (static_cast<double>(1 << face_tier_[uf]) * dt0);
        if (vol > 0.0) { // exporting side is L
            if (mesh_->face_cl[uf] >= 0) {
                record_export(out_cell, exporting_cells, mesh_->face_cl[uf], vol);
                out_cell[static_cast<std::size_t>(mesh_->face_cl[uf])] += vol;
            } else if (mesh_->face_node[uf] >= 0) {
                record_export(out_node, exporting_nodes, mesh_->face_node[uf], vol);
                out_node[static_cast<std::size_t>(mesh_->face_node[uf])] += vol;
            }
        } else { // exporting side is R
            if (mesh_->face_cr[uf] >= 0) {
                record_export(out_cell, exporting_cells, mesh_->face_cr[uf], vol);
                out_cell[static_cast<std::size_t>(mesh_->face_cr[uf])] -= vol;
            } else if (mesh_->face_node[uf] >= 0) {
                record_export(out_node, exporting_nodes, mesh_->face_node[uf], vol);
                out_node[static_cast<std::size_t>(mesh_->face_node[uf])] -= vol;
            }
        }
    }
    for (std::size_t i = 0; i < (sparse ? exporting_cells.size() : out_cell.size()); ++i) {
        const auto c = sparse ? exporting_cells[i] : i;
        if (out_cell[c] <= 0.0) {
            out_cell[c] = 1.0;
            continue;
        }
        out_cell[c] =
            k::positivityScale(state_->cell_a[c] * mesh_->cell_dx[c] + acc_a_[c], out_cell[c], 1.0);
    }
    if (forcing_ && std::any_of(mesh_->struct_is_dummy.begin(), mesh_->struct_is_dummy.end(),
                                [](auto v) { return v != 0; }))
        refreshDummyFlows(
            dt0, *forcing_,
            [&](std::size_t node) {
                double volume = 0;
                for (int p = mesh_->node_face_ptr[node]; p < mesh_->node_face_ptr[node + 1]; ++p) {
                    int f = mesh_->node_face_idx[p],
                        c = mesh_->face_cl[f] >= 0 ? mesh_->face_cl[f] : mesh_->face_cr[f];
                    double q = mesh_->node_face_sign[p] * f_mass_[f];
                    volume += q * dt0 * (q > 0 && c >= 0 ? out_cell[c] : 1.0);
                }
                return volume;
            },
            false);
    for (std::size_t i = 0; i < (sparse ? exporting_nodes.size() : out_node.size()); ++i) {
        const auto nn = sparse ? exporting_nodes[i] : i;
        if (out_node[nn] <= 0.0) {
            out_node[nn] = 1.0;
            continue;
        }
        if (forcing_ && forcing_->node_fixed_head && std::isfinite(forcing_->node_fixed_head[nn])) {
            out_node[nn] = 1.0;
            continue;
        }
        // Interface, not bucket — see limitPositivity.
        if (algebraicActive(static_cast<int>(nn))) {
            const double span = static_cast<double>(1 << node_tier_[nn]) * dt0;
            out_node[nn] =
                conservative_node_balance_
                    ? k::positivityScale(algebraicAvailableWater(nn, span, acc_nvol_[nn], out_cell),
                                         out_node[nn], 1.0)
                    : 1.0;
            continue;
        }
        const double scale = k::positivityScale(
            state_->node_volume[nn] + acc_nvol_[nn] - pondBase(nn), out_node[nn], 1.0);
        if (scale < 1.0 && pondBase(nn) > 0.0)
            pond_refused_[nn] += (1.0 - scale) * out_node[nn]; // see updateNodes
        out_node[nn] = scale;
    }

    // Book. The IDENTICAL scaled flux enters both incident accumulators, which
    // is what makes the tier interface conserve exactly.
    perf::GatedTimer _pt_book(perf::sec_fv_lts_book);
    for (const int f : faces) {
        const auto uf = static_cast<std::size_t>(f);
        const int cl = mesh_->face_cl[uf];
        const int cr = mesh_->face_cr[uf];
        const int nd = mesh_->face_node[uf];
        const double dt = static_cast<double>(1 << face_tier_[uf]) * dt0;

        double fa = f_mass_[uf];
        if (fa != 0.0 && (!sparse || fa * dt != 0.0)) {
            const double s =
                (fa > 0.0)
                    ? ((cl >= 0) ? out_cell[static_cast<std::size_t>(cl)]
                                 : ((nd >= 0) ? out_node[static_cast<std::size_t>(nd)] : 1.0))
                    : ((cr >= 0) ? out_cell[static_cast<std::size_t>(cr)]
                                 : ((nd >= 0) ? out_node[static_cast<std::size_t>(nd)] : 1.0));
            if (s < 1.0) {
                f_mass_[uf] *= s;
                f_mom_[uf] *= s;
                fa = f_mass_[uf];
            }
        }
        const double fq = f_mom_[uf];

        if (water_tracking_)
            bookFaceWater(f, dt);
        acc_dirty_ = true; // flux booked; settleAccumulators has work again
        if (cl >= 0) {
            const auto ul = static_cast<std::size_t>(cl);
            acc_a_[ul] -= fa * dt;
            acc_q_[ul] -= static_cast<double>(mesh_->face_dir_l[uf]) * (fq + f_corr_l_[uf]) * dt;
            // Same face-flux discharge integral as the global path, booked at
            // face-firing time where the flux and its window are known.
            cell_q_int_[ul] += 0.5 * static_cast<double>(mesh_->face_dir_l[uf]) * fa * dt;
        }
        if (cr >= 0) {
            const auto ur = static_cast<std::size_t>(cr);
            acc_a_[ur] += fa * dt;
            acc_q_[ur] += static_cast<double>(mesh_->face_dir_r[uf]) * (fq + f_corr_r_[uf]) * dt;
            cell_q_int_[ur] += 0.5 * static_cast<double>(mesh_->face_dir_r[uf]) * fa * dt;
        }
        const int vj = mesh_->face_vj_node[uf];
        if (vj >= 0)
            bookSpliceReceipt(static_cast<std::size_t>(vj), fa, dt);
        if (nd >= 0) {
            // Sign convention from the mesh builder: the node on a face's LEFT
            // exports on a positive flux, the node on its RIGHT imports.
            const double sign = (cl < 0) ? -1.0 : 1.0;
            const auto un = static_cast<std::size_t>(nd);
            const double v = sign * fa * dt;
            acc_nvol_[un] += v;
            node_exch_[un] += v;
            if (v > 0.0)
                node_in_[un] += v;
            else
                node_out_[un] -= v;
        }
    }
}

void ExplicitFvSolver::fireCells(const std::vector<int>& cells, double dt0,
                                 const FvStepForcing& forcing) {
    perf::GatedTimer _pt(perf::sec_fv_lts_cells);
    const bool crown_tier = opts_.lts_crown_tier; // stamps up-crossings (FV_LTS_CROWN_TIER)
    // Each due cell appears once and owns its state, closure and accumulator
    // writes. A finite spill rim exists only on a node face with one incident
    // cell; spills are gathered later by fireNodes in the original order.
    auto update_cell = [&](int c) {
        const auto uc = static_cast<std::size_t>(c);
        const double dt = static_cast<double>(1 << cell_tier_[uc]) * dt0;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        const double dx = mesh_->cell_dx[uc];
        const double inv_dx = 1.0 / dx;

        double dQ_src = 0.0;
        if (opts_.order >= 2 && cell_ho2_[uc]) {
            // Same centred bed source as the global path — a CELL term, so it
            // is applied at the cell's own cadence, not the faces'.
            const double half = 0.5 * dx;
            const double zp = mesh_->cell_zb[uc] + mesh_->cell_dzdx[uc] * half;
            const double zm = mesh_->cell_zb[uc] - mesh_->cell_dzdx[uc] * half;
            const double eta_c = cell_eta_[uc];
            const double hp = std::max(0.0, eta_c - zp);
            const double hm = std::max(0.0, eta_c - zm);
            const double i1p = (hp > 0.0) ? k::i1OfDepth(g, hp, k::areaOfDepth(g, hp)) : 0.0;
            const double i1m = (hm > 0.0) ? k::i1OfDepth(g, hm, k::areaOfDepth(g, hm)) : 0.0;
            perf::count(perf::n_fv_geom_area, (hp > 0.0 ? 1L : 0L) + (hm > 0.0 ? 1L : 0L));
            perf::count(perf::n_fv_geom_i1, (hp > 0.0 ? 1L : 0L) + (hm > 0.0 ? 1L : 0L));
            dQ_src = k::kGravity * (i1p - i1m) * dt;
        }

        double k_loss = 0.0;
        const int faces[2] = {mesh_->cell_face0[uc], mesh_->cell_face1[uc]};
        for (const int f : faces) {
            const auto uf = static_cast<std::size_t>(f);
            if (mesh_->face_node[uf] >= 0)
                k_loss += (mesh_->face_cl[uf] < 0)
                              ? mesh_->conduit_loss_inlet[static_cast<std::size_t>(
                                    mesh_->cell_conduit[uc])]
                              : mesh_->conduit_loss_outlet[static_cast<std::size_t>(
                                    mesh_->cell_conduit[uc])];
        }

        // Drain. Zeroing here — not at the top of the cycle — is what makes the
        // accumulator a ledger rather than a buffer: every flux booked since
        // this cell last fired is applied exactly once.
        double a_new = state_->cell_a[uc] + acc_a_[uc] * inv_dx;
        double q_new = state_->cell_q[uc] + (acc_q_[uc] + dQ_src) * inv_dx;
        acc_a_[uc] = 0.0;
        acc_q_[uc] = 0.0;

        // Diverted junction lateral inflow over this cell's LTS window
        // (mirrors updateCells; dt here is the tier window span), capped at
        // the junction rim exactly as on the global path.
        if (!cell_qlat_.empty() && cell_qlat_[uc] != 0.0) {
            const double before_lateral = a_new;
            a_new = injectDivertedLateral(uc, a_new, dt, inv_dx);
            if (water_tracking_)
                water_.cell_lateral[uc] +=
                    (std::max(0.0, a_new) - std::max(0.0, before_lateral)) / inv_dx;
        }

        if (forcing.conduit_loss) {
            const int cr = mesh_->cell_conduit[uc];
            if (cr >= 0) {
                const double before_loss = a_new;
                a_new -= dt * forcing.conduit_loss[cr];
                if (water_tracking_)
                    water_.cell_loss[uc] +=
                        (std::max(0.0, before_loss) - std::max(0.0, a_new)) / inv_dx;
            }
        }
        if (a_new < 0.0)
            a_new = 0.0;

        perf::count(perf::n_fv_invert);
        const bool tpa_cell = tpaCell(uc); // regime-consistent closure (#156)
        const double h_new = tpa_cell ? k::tpaDepthOfArea(g, a_new) : k::depthOfArea(g, a_new);
        if (!tpa_cell && !g.is_open && state_->cell_h[uc] < g.y_full && h_new >= g.y_full) {
            perf::count(perf::n_fv_crown_upcross);
            if (crown_tier) // FV_LTS_CROWN_TIER: crossed up into the slot
                cell_up_retier_[uc] = retier_count_;
        }
        state_->cell_a[uc] = a_new;
        state_->cell_h[uc] = h_new;
        cell_eta_[uc] = mesh_->cell_zb[uc] + h_new;
        double radius;
        cacheClosure(uc, g, h_new, &radius);
        // Column-separation floor in the window that crosses it, as takeSubstep
        // applies it per substep (#156 R4d). The flag is otherwise held to the
        // next macro cycle, and the cell goes on draining against a line depth
        // far below the floor (a copy of Bellinge's G75F65Y_G75S541_l1 throttle:
        // -285 ft, then zero area). Same action: regime change with regime-true
        // h, no mass touched.
        if (tpa_cell && a_new < g.a_crown - g.t_slot * kCavHead) {
            state_->cell_tpa[uc] = 0;
            const double h2 = k::depthOfArea(g, a_new);
            state_->cell_h[uc] = h2;
            cell_eta_[uc] = mesh_->cell_zb[uc] + h2;
            cacheClosure(uc, g, h2);
        }
        // Same cutoff as updateCells: a flagged cell whose area collapsed
        // before its column-separation exit must not divide by ~zero area.
        if ((!tpa_cell && h_new <= k::kDryDepth) || (tpa_cell && a_new <= k::kDryArea)) {
            state_->cell_q[uc] = 0.0;
            cell_u_[uc] = 0.0;
            return;
        }
        const double u = q_new / a_new;
        q_new = frictionFor(
            g, mesh_->conduit_roughness[static_cast<std::size_t>(mesh_->cell_conduit[uc])],
            mesh_->conduit_rough_factor[static_cast<std::size_t>(mesh_->cell_conduit[uc])], q_new,
            u, a_new, tpa_cell ? g.y_full : h_new, dt, radius,
            mesh_->conduit_ks.empty()
                ? 0.0
                : mesh_->conduit_ks[static_cast<std::size_t>(mesh_->cell_conduit[uc])],
            mesh_->conduit_bed_width.empty()
                ? 0.0
                : mesh_->conduit_bed_width[static_cast<std::size_t>(mesh_->cell_conduit[uc])],
            mesh_->conduit_bed_ks.empty()
                ? 0.0
                : mesh_->conduit_bed_ks[static_cast<std::size_t>(mesh_->cell_conduit[uc])]);
        if (k_loss > 0.0)
            q_new = k::localLossUpdate(q_new, u, k_loss, dx, dt);
        // Unsteady friction (issue #156): dt here is the tier window span,
        // matching the local-acceleration difference (Vⁿ over the same span).
        if (opts_.unsteady_friction != 0)
            q_new = k::ufUpdate(q_new, a_new, cell_u_[uc], opts_.uf_k3, uf_grad_[uc], dt);

        state_->cell_q[uc] = q_new;
        cell_u_[uc] = q_new / a_new;
    };
    const int n = static_cast<int>(cells.size());
    perf::count(perf::n_fv_invert_ltscell, static_cast<long>(n)); // one inversion per due cell
    perf::count(perf::n_fv_lts_cell_gate, (n >= kOmpMinCells) ? 1L : 0L);
    perf::CounterBatch counters;
#ifdef SWMM_USE_OPENMP
    // Avoid entering a serialized OpenMP region for small due sets.
    if (n >= kOmpMinCells && omp_get_max_threads() > 1) {
#pragma omp parallel for schedule(static) private(counters)
        for (int i = 0; i < n; ++i)
            update_cell(cells[static_cast<std::size_t>(i)]);
        return;
    }
#endif
    for (const int c : cells)
        update_cell(c);
}

void ExplicitFvSolver::fireNodes(const std::vector<int>& nodes, double dt0,
                                 const FvStepForcing& forcing) {
    perf::GatedTimer _pt(perf::sec_fv_lts_nodeupdate);
    // Both ends of a structure link are pinned to tier 0 (assignTiers), so a
    // dummy's two nodes always fire in the same window with the same dt — the
    // source and the sink integrate the identical discharge over the identical
    // span, which is what keeps the pair exactly conservative. acc_nvol_ is the
    // window's arrival volume and is zeroed below, so the drain has to be
    // computed from it BEFORE the loop consumes it.
    limitStructureFlows(dt0, forcing, [&](std::size_t un) { return acc_nvol_[un]; });
    refreshDummyFlows(dt0, forcing, [&](std::size_t un) { return acc_nvol_[un]; });

    // A pass-through node is pinned to its finest incident cell (assignTiers),
    // so it is due whenever either cell fired: everything the cells refused at
    // their rim in this window is booked here, in the same window.
    bookLateralSpills(&nodes);

    for (const int n : nodes) {
        const auto un = static_cast<std::size_t>(n);
        const double dt = static_cast<double>(1 << node_tier_[un]) * dt0;

        const double drained = acc_nvol_[un];
        acc_nvol_[un] = 0.0;
        bookDivertedLateral(un, dt, forcing);

        if (forcing.node_fixed_head && std::isfinite(forcing.node_fixed_head[un])) {
            state_->node_head[un] = forcing.node_fixed_head[un];
            continue;
        }

        const double q_lat = nodeLateral(forcing, un) + node_qstruct_[un] + nodeQDummy(un);

        if (algebraicActive(n)) {
            // Head was set by the flux-balance solve at face-firing time; the
            // drained window volume is the residual the solve did not close.
            settleAlgebraicNode(
                n, capWithdrawal(un, node_carry_[un] + drained + dt * q_lat, dt, forcing));
            continue;
        }

        const double v_prev = state_->node_volume[un];
        double vol = capWithdrawal(un, v_prev + drained + dt * q_lat, dt, forcing);
        const double v_floor = pondBase(un); // see updateNodes
        if (vol < v_floor) {
            if (water_tracking_)
                water_.node_deficit[un] += v_floor - vol;
            vol = v_floor;
        }
        if (pond_refused_[un] > 0.0) { // see updateNodes
            const double refused = pond_refused_[un];
            pond_refused_[un] = 0.0;
            const double carry = node_carry_[un] + vol - v_floor;
            if (vol - refused < v_floor && carry <= node_vfull_[un]) {
                node_carry_[un] = carry;
                state_->node_volume[un] = std::max(0.0, carry);
                continue;
            }
        }

        double depth = nodeDepthFromVolume(n, vol);
        applyNodeCapacity(n, v_prev, vol, depth);
        state_->node_volume[un] = vol;
        state_->node_head[un] = mesh_->node_invert[un] + depth;
    }
}

void ExplicitFvSolver::emitConduitSteps(double dt0, double dur, bool tiered) const {
    const NetworkMeshData& m = *mesh_;
    for (int r = 0; r < m.n_conduits(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        double dt = dt0;
        if (tiered) {
            const int begin = m.conduit_cell_begin[ur];
            const int end = begin + m.conduit_cell_count[ur];
            int tmin = 255;
            for (int c = begin; c < end; ++c)
                tmin = std::min(tmin, static_cast<int>(cell_tier_[static_cast<std::size_t>(c)]));
            if (tmin < 255)
                dt = static_cast<double>(1 << tmin) * dt0;
        }
        step_sink_(step_sink_user_, r, dt, dur);
    }
}

bool ExplicitFvSolver::macroCycleCellsAdmissible(double dt0) {
    // Only the crown crossing is tested. Free-surface speed drift and wetting
    // are what tier grading absorbs; holding every cell to its taken step
    // rejected nearly every cycle of a dry-weather sewer (Bellinge, 2026-11-02).
    perf::GatedTimer _pt(perf::sec_fv_lts_admissible);
    const int nc = mesh_->n_cells();
    bool ok = true;
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const int k = cell_tier_[uc];
        if (k == 0)
            continue;
        const FvGeometry& g = mesh_->geom[static_cast<std::size_t>(mesh_->cell_geom[uc])];
        if (!tpaCell(uc) && (g.is_open || state_->cell_h[uc] < g.y_crown))
            continue;
        perf::count(perf::n_fv_lts_adm_cell);
        const double dt_post = cellStableDt(c);
        if (stepAdmissible(dt_post, static_cast<double>(1 << k) * dt0))
            continue;
        if (cell_dt_cap_.size() != static_cast<std::size_t>(nc))
            cell_dt_cap_.assign(static_cast<std::size_t>(nc), 1.0e30);
        cell_dt_cap_[uc] = std::min(cell_dt_cap_[uc], dt_post);
        ok = false;
    }
    if (!ok)
        tier_cap_hold_ = kTierCapHoldCycles;
    return ok;
}

void ExplicitFvSolver::runMacroCycle(double dt0, int nsub, const FvStepForcing& forcing,
                                     double t_elapsed) {
    perf::GatedTimer _pt(perf::sec_fv_lts_cycle);
    if (tpa_)
        updateTpaFlags(); // every cell at the cycle's start (#156), then each
                          // cell after it fires; the caller's saveState
                          // precedes this, so rejection restores the
                          // pre-cycle flags
    const int K = static_cast<int>(cells_by_tier_.size());

    // A tier-k FACE opens its window at s ≡ 0 (mod 2^k); a tier-k VOLUME closes
    // its window at s ≡ 2^k−1. The offset is the whole point: by the time a
    // volume fires, every face bounding it has booked exactly 2^k·dt₀ worth of
    // flux, so the flux it drains and the sources it integrates cover the SAME
    // span. Firing volumes at the window's start instead — the obvious first
    // guess — hands a tier-3 node eight base-steps of lateral inflow against
    // one base-step of drained outflow, and the resulting sawtooth in a small
    // manhole volume drove the boundary ghost hard enough to vary energy head
    // by 3.5 ft across a 2 ft deep channel.
    auto trailing_zeros = [](int v) {
        int j = 0;
        while (((v >> j) & 1) == 0)
            ++j;
        return j;
    };

    // Structure end nodes are pinned to tier 0 and fire every base step, and
    // limitStructureFlows re-reads structure_flow at each firing. Held for the
    // whole cycle instead, a weir into a 1.2 m² chamber overfilled it within
    // one cycle and reversed at the next, every cycle (Bellinge G80F66X,
    // 2026-11-03). Only the structures are refreshed: faces keep the forcing
    // their windows opened with, and the solver books what it applies.
    const bool refresh_structures = forcing.refresh_structures && !mesh_->struct_link.empty() &&
                                    opts_.structure_coupling == StructureCoupling::SUBSTEP;
    for (int s = 0; s < nsub; ++s) {
        if (refresh_structures && s > 0) {
            perf::GatedTimer _pt_cb(perf::sec_fv_bndcallback);
            forcing.refresh_structures(forcing.refresh_user,
                                       t_elapsed + static_cast<double>(s) * dt0);
        }
        const auto jf =
            static_cast<std::size_t>(std::min((s == 0) ? K - 1 : trailing_zeros(s), K - 1));
        const auto jv = static_cast<std::size_t>(std::min(trailing_zeros(s + 1), K - 1));
        perf::count_lts_firing(jf, static_cast<long>(due_f_upto_[jf].size()), jv,
                               static_cast<long>(due_c_upto_[jv].size()),
                               static_cast<long>(due_n_upto_[jv].size()));

        // A cell that fired at the end of the last base step enters or leaves the
        // TPA regime here, as it does before each global substep (takeSubstep).
        // Held to the next cycle, a cell past its crown kept the free-surface
        // closure and a vented one its seal for up to 2^(K-1) base steps.
        if (tpa_ && s > 0)
            updateTpaFlags(
                &due_c_upto_[static_cast<std::size_t>(std::min(trailing_zeros(s), K - 1))]);
        if (opts_.order >= 2)
            reconstructState();
        fireFaces(due_f_upto_[jf], dt0);
        if (opts_.unsteady_friction != 0)
            computeUfGradients(&due_c_upto_[jv]); // pre-tier snapshot (#156)
        fireCells(due_c_upto_[jv], dt0, forcing);
        fireNodes(due_n_upto_[jv], dt0, forcing);
    }

    // Nothing is left pending: the final substep closes EVERY tier's window
    // (nsub = 2^(K−1) is divisible by every 2^k in play), so each accumulator
    // is drained by the volume that owns it. settleAccumulators() at the cycle
    // boundary is therefore a no-op in the normal case, and exists for the one
    // that is not — a rejected cycle, or a tail that lands mid-window.
}

void ExplicitFvSolver::settleAccumulators() {
    perf::GatedTimer _pt(perf::sec_fv_settle);
    if (acc_a_.empty())
        return;
    // Nothing pending: fireFaces has not run since the last settle, so every
    // accumulator is exactly zero, the transfer below is a no-op, and the
    // full-mesh refreshDepths() it ends with would recompute the state that
    // is already there. On the 2026-09-11 baseline LTS never fired a cycle on
    // any deck, so this was every call — at two full-mesh inversions each.
    // TPA keeps the unconditional path: its regime latch is re-run here on
    // purpose before depths are derived (see below).
    if (!acc_dirty_ && !tpa_)
        return;
    const int nc = mesh_->n_cells();
    const int nn = mesh_->n_nodes();

    // A pure transfer: volume and momentum already booked are moved into the
    // state with NO time advance — no friction, no source, no contribution to
    // the flow integral. Re-tiering after this is safe because nothing is owed.
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        if (acc_a_[uc] == 0.0 && acc_q_[uc] == 0.0)
            continue;
        const double inv_dx = 1.0 / mesh_->cell_dx[uc];
        double a = state_->cell_a[uc] + acc_a_[uc] * inv_dx;
        if (a < 0.0)
            a = 0.0;
        state_->cell_a[uc] = a;
        state_->cell_q[uc] += acc_q_[uc] * inv_dx;
        acc_a_[uc] = 0.0;
        acc_q_[uc] = 0.0;
    }
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (acc_nvol_[un] == 0.0)
            continue;
        if (algebraicActive(n)) {
            // No volume to settle into — the mid-window residual joins the
            // carry and is bled back through the next flux-balance solve.
            node_carry_[un] += acc_nvol_[un];
            acc_nvol_[un] = 0.0;
            continue;
        }
        double vol = state_->node_volume[un] + acc_nvol_[un];
        if (vol < pondBase(un)) // see updateNodes
            vol = pondBase(un);
        acc_nvol_[un] = 0.0;
        state_->node_volume[un] = vol;
        state_->node_head[un] = mesh_->node_invert[un] + nodeDepthFromVolume(n, vol);
    }
    // A draw refused in a window its node did not close is dropped: the next
    // window tests the pond against the volume settled here (see updateNodes).
    std::fill(pond_refused_.begin(), pond_refused_.end(), 0.0);
    acc_dirty_ = false; // everything booked has now been drained
    // TPA (#156): re-evaluate the regime BEFORE deriving depths, so the state
    // this cycle exports is regime-consistent. updateTpaFlags otherwise runs
    // only at substep/cycle ENTRY, and a cell whose area collapses DURING the
    // cycle keeps the flag until the next entry — long enough for the exported
    // depth to come off the TPA line far past the column-separation floor the
    // flag update itself enforces. Measured on the vented sealed-apex fixture
    // (t_slot 2.5e-3 ft, so 0.25 ft^2 of lost area is ~98 ft of head): the
    // published apex head reached -95.06 ft on a deck whose apex is OPEN to
    // atmosphere and can hold no vacuum at all. It was invisible until node
    // heads stopped being overwritten by invert+depth (Routing.cpp).
    if (tpa_)
        updateTpaFlags();
    perf::count(perf::n_fv_invert_settle, static_cast<long>(nc));
    refreshDepths();
}

// ===========================================================================
// Advance
// ===========================================================================

double ExplicitFvSolver::advance(double t_current, double t_target, const FvStepForcing& forcing) {
    if (!pressure_candidate_ || !mesh_ || t_target <= t_current)
        return advanceImpl(t_current, t_target, forcing);
    validatePressureCandidate(forcing);
    pressure_rejections_ = 0;
    // Routing-window transaction in the restricted water-only experiment.
    // Rejected work remains in work counters; physical state and accepted
    // receipts are restored even if earlier substeps in this window succeeded.
    const auto state = *state_;
    const auto water = water_;
    const auto unmet = unmet_withdrawal_;
    const auto carry = node_carry_, exchange = node_exch_, incoming = node_in_,
               outgoing = node_out_;
    const auto flood = flood_vol_, qint = cell_q_int_, dummy = dummy_vol_,
               applied = struct_applied_vol_;
    const auto inlet = inlet_control_, published = node_pub_;
    const double last = last_h_, minimum = min_h_, cached = dt_cache_;
    const double simulated = sim_time_, suggested = suggested_h_;
    const long total = total_steps_, previous_steps = last_nsteps_;
    try {
        const double reached = advanceImpl(t_current, t_target, forcing);
        if (reached != t_target)
            throw std::runtime_error(
                "Nonlinear pressure-storage candidate did not finish its routing window.");
        return reached;
    } catch (...) {
        *state_ = state;
        water_ = water;
        unmet_withdrawal_ = unmet;
        node_carry_ = carry;
        node_exch_ = exchange;
        node_in_ = incoming;
        node_out_ = outgoing;
        flood_vol_ = flood;
        cell_q_int_ = qint;
        dummy_vol_ = dummy;
        struct_applied_vol_ = applied;
        inlet_control_ = inlet;
        node_pub_ = published;
        last_h_ = last;
        min_h_ = minimum;
        dt_cache_ = cached;
        sim_time_ = simulated;
        suggested_h_ = suggested;
        total_steps_ = total;
        last_nsteps_ = previous_steps;
        std::fill(face_lat_spill_.begin(), face_lat_spill_.end(), 0.0);
        refreshDepths();
        *state_ = state; // preserve caller-visible derived fields as well
        state_clean_ = false;
        lists_valid_ = false;
        census_count_ = 0;
        throw;
    }
}

void ExplicitFvSolver::validatePressureCandidate(const FvStepForcing& forcing) const {
    bool supported = opts_.pressurized_implicit && !tpa_ && state_->n_species == 0 &&
                     opts_.time_integration == TimeIntegration::EULER && opts_.order == 1 &&
                     !opts_.lts && !opts_.compaction && opts_.unsteady_friction == 0 &&
                     mesh_->struct_link.empty() && !forcing.refresh && !step_sink_;
    for (const auto& geometry : mesh_->geom)
        supported = supported && !geometry.is_open;
    for (int face = 0; face < mesh_->n_faces(); ++face)
        supported = supported && mesh_->face_gate[face] == 0 && mesh_->face_culvert[face] < 0;
    for (int node = 0; node < mesh_->n_nodes(); ++node)
        supported = supported && mesh_->node_kind[node] != kNodeStorage &&
                    !mesh_->node_can_pond[node] &&
                    (!forcing.node_source_max || !std::isfinite(forcing.node_source_max[node]));
    for (int conduit = 0; conduit < mesh_->n_conduits(); ++conduit)
        supported = supported && (!forcing.conduit_loss || forcing.conduit_loss[conduit] == 0.0);
    if (!supported)
        throw std::invalid_argument(
            "Nonlinear pressure-storage candidate supports only closed SLOT, global first-order Euler, "
            "water-only routing without structures, gates/culverts, storage/ponding, UF, losses, compaction or callbacks.");
}

double ExplicitFvSolver::advanceImpl(double t_current, double t_target,
                                     const FvStepForcing& forcing) {
    if (!mesh_ || t_target <= t_current)
        return t_target;
    perf::GatedTimer _pt(perf::sec_fv_advance);
    forcing_ = &forcing;

    // Per-routing-step bookkeeping.
    std::fill(unmet_withdrawal_.begin(), unmet_withdrawal_.end(), 0.0);
    if (water_tracking_)
        water_.clear();
    std::fill(node_exch_.begin(), node_exch_.end(), 0.0);
    std::fill(node_in_.begin(), node_in_.end(), 0.0);
    std::fill(node_out_.begin(), node_out_.end(), 0.0);
    std::fill(flood_vol_.begin(), flood_vol_.end(), 0.0);
    std::fill(inlet_control_.begin(), inlet_control_.end(), uint8_t{0});
    std::fill(cell_q_int_.begin(), cell_q_int_.end(), 0.0);
    // The pass-through ledger is per routing step, like cell_q_int_: the Router
    // divides it by dt to publish a step-mean discharge.
    std::fill(dummy_vol_.begin(), dummy_vol_.end(), 0.0);
    std::fill(struct_applied_vol_.begin(), struct_applied_vol_.end(), 0.0);

    // A full-mesh inversion, needed only when someone other than this solver
    // wrote cell_a since the last advance() (see state_clean_). The solver's
    // own last update left cell_h/cell_eta_/cell_u_ as exactly what this call
    // would recompute, so skipping it is bit-identical.
    if (!state_clean_) {
        perf::count(perf::n_fv_invert_entry, static_cast<long>(mesh_->n_cells()));
        // Plan N3: cells that live on the device are refreshed there, before its first substep.
        // Pulling them here would also bring back the device's flow integral after the fill
        // above zeroed the host's, and the device would then keep the old step's integral.
        if (cells_on_device_)
            device_refresh_pending_ = true;
        else
            refreshDepths();
    }
    // Re-seed the node volume ledger from the head the engine currently holds,
    // so external edits (API writes, hot start, an outfall stage) take effect.
    // With the junction area fixed at init this is EXACT — it reproduces the
    // volume the previous step ended with rather than perturbing it.
    for (int n = 0; n < mesh_->n_nodes(); ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (mesh_->node_kind[un] == kNodeVirtual)
            continue;
        // Algebraic junctions hold no derived storage: their published volume
        // is the carry ledger alone (settleAlgebraicNode), and reseeding
        // V(head) here would re-book the incident cells' water as node
        // storage every routing step. A demoted ponding junction is REAL
        // storage and reseeds like any other node.
        if (!node_alg_.empty() && algebraicActive(n))
            continue;
        state_->node_volume[un] =
            nodeVolumeFromDepth(n, std::max(0.0, state_->node_head[un] - mesh_->node_invert[un]));
    }
    refreshStructFlows(forcing);

    double t = t_current;
    long steps = 0;
    lists_valid_ = false;
    census_count_ = 0;
    // The post-step census of an accepted substep or macro cycle is the
    // census of the state the next one starts from, unless something in
    // between moves what censusDt() reads: a forcing refresh that changes a
    // pass-through flag, a rebuild of the active lists, a settle or re-tier,
    // a rollback. `reached_valid` says the bound in `dt_reached` survived to
    // the top of the loop; each of those sites withdraws it for the pass.
    // Only bounds taken without the pressurized edit are carried.
    double dt_reached = 0.0;
    bool reached_valid = false;
    bool reached_tiered = false; // dt_reached bounds a macro cycle (no node term)

    // With a device marcher attached the whole substep loop of this routing
    // step runs there; the CPU loop below is then skipped.
    const bool on_device = advanceOnDevice(t_current, t_target, forcing, t, steps);
    if (!on_device) {
        // Plan N3: the CPU loop starts from the device's state. The pull brings the previous
        // device step's flow integral with it; this step's integral starts at zero (the fill above
        // ran before the pull, and the alternating gate published two steps' flow without this).
        ensureHostCells();
        std::fill(cell_q_int_.begin(), cell_q_int_.end(), 0.0);
        if (device_refresh_pending_) {
            device_refresh_pending_ = false;
            refreshDepths();
        }
    }

    while (!on_device && t < t_target) {
        bool reuse_census = reached_valid;
        reached_valid = false;
        // The same bound and the same argmin count a census here would give,
        // when the cached one is of the same kind (cycle or global substep).
        auto census = [&](bool press_edit, bool tiered) {
            if (!reuse_census || reached_tiered != tiered)
                return censusDt(press_edit, tiered);
            recountCensusArgmin();
            return dt_reached;
        };

        // FV_STRUCTURE_COUPLING SUBSTEP: let the caller re-evaluate the
        // head-dependent boundary flows against where the solver has actually
        // got to. A routing step spans many substeps, across which a pump's
        // wet-well depth and a weir's head difference move while a frozen
        // discharge does not — the same reason the outfall stage is refreshed.
        //
        // At the TOP of a cycle, never inside one: the accumulators are
        // settled here and a mid-cycle change would leave a face's booked flux
        // and the volume that drains it describing different forcing. The
        // first pass is skipped because the caller has just computed them.
        if (steps > 0 && forcing.refresh &&
            opts_.structure_coupling == StructureCoupling::SUBSTEP) {
            {
                // Timed apart from refreshStructFlows below because Phase 1a
                // has to attack them separately: this is the ENGINE side
                // (Router::refreshFvBoundaryFlows — 2x O(n_nodes) + 2x
                // O(n_links) + the structure equations), the call below is the
                // SOLVER side (three O(n) fills + an O(n_nodes) CSR walk).
                perf::GatedTimer _pt_cb(perf::sec_fv_bndcallback);
                forcing.refresh(forcing.refresh_user, t - t_current);
            }
            refreshStructFlows(forcing);
            if (node_pass_changed_)
                reuse_census = false;
        }

        if (!lists_valid_ || since_rebuild_ >= kRebuildInterval) {
            rebuildActiveLists();
            reuse_census = false;
            // A rebuild rewrites active_faces_ and cell_active_, which are
            // exactly what censusDt() iterates. A cached Courant bound from
            // the old list makes no promise about the new one, so the
            // countdown restarts. No-op at the default interval of 1, where
            // the counter is already spent by this point.
            census_count_ = 0;
        }

        // ---- implicit pressurized head update (slot program R2a) ----------
        // With FV_PRESSURIZED_IMPLICIT on and any cell at/above band entry,
        // the substep runs the implicit pass on the GLOBAL path: the census
        // takes the R2 edit (pressurized sides advection-bound), and the LTS
        // macro cycle — whose face/volume cadences the synchronized solve
        // cannot honour yet (R2b) — stands down for this iteration. A run
        // that never pressurizes takes none of these branches and stays
        // bit-identical, option on or off.
        const bool press = anyPressurizedCell();
        if (press)
            reuse_census = false;
        if (press && lts_valid_) {
            // The macro cycle may hold booked-but-undrained flux; settle it
            // before stepping globally or that water is double-timed.
            settleAccumulators();
            lts_valid_ = false;
        }

        // ---- local time stepping (plan §3.3) -------------------------------
        // Tiers are reassigned only HERE, at a macro-cycle boundary with the
        // ledger settled — never mid-cycle, where a re-tiered volume would
        // either skip a flux it is owed or drain one at the wrong Δt.
        // RK2 is a property of the STEP; tiering means different volumes take
        // different steps, so the two stages would be averaging states that
        // never shared a Δt. They are mutually exclusive, and the integrator
        // wins because it is the more specific request.
        if (!press && ltsEligible()) {
            // Re-tiering costs a pass over every cell, face and node plus the
            // grading sweep. Doing it every cycle is what made tiering SLOWER
            // than global stepping on the reference model — the assignment is
            // stable over many cycles, so it is cached and refreshed on a
            // countdown, on a rejected cycle, or when the active list changes.
            //
            // Between re-tiers dt₀ may only SHRINK. A cached tier k promises
            // that 2^k·dt₀ is admissible for its volume; letting dt₀ grow under
            // it would silently break that promise, which is exactly why the
            // plan puts re-tiering at synchronisation points only.
            // The countdown is the floor, not the whole rule. A cycle also
            // re-tiers when the model's stiffness has MOVED: a pipe crossing
            // the crown takes its celerity up twenty-fold, and a cached tier
            // that was admissible before is not after. Letting dt₀ recover
            // matters just as much — pinning it at an old small value for the
            // whole countdown was measurably slower than not tiering at all.
            // The census is already needed to bound dt₀, so the test is free.
            const double now = (lts_valid_ && lts_tiers_ > 1) ? census(false, true) : 0.0;
            const bool stiffness_moved =
                lts_valid_ && lts_tiers_ > 1 && (now < 0.9 * lts_dt0_ || now > 2.0 * lts_dt0_);
            if (!lts_valid_ || lts_countdown_ <= 0 || stiffness_moved) {
                reuse_census = false;
                settleAccumulators();
                lts_tiers_ = assignTiers(lts_dt0_);
                lts_valid_ = true;
                lts_countdown_ = kRetierEveryCycles;
                // settleAccumulators() drains pending flux into cells and
                // nodes — it MOVES the state the census reads. If this cycle
                // then falls through to the global path (K == 1, or the span
                // does not fit), a cached bound would describe the pre-settle
                // state. Same no-op at the default interval of 1.
                census_count_ = 0;
            }
            const int K = lts_tiers_;
            double dt0 = lts_dt0_;
            --lts_countdown_;
            const int nsub = 1 << (K - 1);
            const double span = static_cast<double>(nsub) * dt0;
            if (K > 1 && span <= t_target - t) {
                if (opts_.order < 2)
                    reconstructState();
                saveState();
                runMacroCycle(dt0, nsub, forcing, t - t_current);

                // A cell can cross the crown inside a cycle exactly as it can
                // inside a global substep (D-FV6), and the cycle is longer, so
                // the same post-step rejection applies — with the accumulators
                // cleared on rollback, since the fluxes that produced them are
                // being discarded with the state that produced them.
                const double dt_cycle = censusDt(false, true);
                if (!stepAdmissible(dt_cycle, dt0) || !macroCycleCellsAdmissible(dt0)) {
                    ++n_macro_rejected_;
                    perf::count(perf::n_fv_macro_rejected);
                    restoreState();
                    reuse_census = false;
                    lts_valid_ = false; // the state that produced these
                                        // tiers is being discarded
                    std::fill(acc_a_.begin(), acc_a_.end(), 0.0);
                    std::fill(acc_q_.begin(), acc_q_.end(), 0.0);
                    std::fill(acc_nvol_.begin(), acc_nvol_.end(), 0.0);
                    acc_dirty_ = false;
                    census_count_ = 0;
                    // Fall through to the global path, which carries the
                    // shrink-and-retry loop — and which censuses immediately,
                    // on this same state, because the countdown is zero. A
                    // census here would be that identical call made twice.
                } else {
                    ++n_macro_cycles_;
                    perf::count(perf::n_fv_macro_cycles);
                    if (tier_cap_hold_ > 0 && --tier_cap_hold_ == 0)
                        std::fill(cell_dt_cap_.begin(), cell_dt_cap_.end(), 1.0e30);
                    if (step_sink_)
                        emitConduitSteps(dt0, span, true);
                    t += span;
                    steps += nsub;
                    since_rebuild_ += nsub;
                    last_h_ = dt0;
                    min_h_ = (min_h_ <= 0.0) ? dt0 : std::min(min_h_, dt0);
                    dt_cache_ = dt0;
                    census_count_ = 0;
                    dt_reached = dt_cycle;
                    reached_valid = true;
                    reached_tiered = true;
                    continue;
                }
            } else if (K > 1 && lts_fit_ && (t_target - t) >= 2.0 * dt0) {
                // Phase 4c experiment: the full cycle does not fit the rest of
                // the routing step, which today hands the remainder to GLOBAL
                // stepping at dt₀ — every face and cell at the finest step.
                // Cut a cycle that fits instead: re-tier with the tier count
                // capped so 2^(K_f−1)·dt₀ ≤ remaining, run it, and invalidate
                // the cache so the next cycle re-tiers at the full cap.
                const double remaining = t_target - t;
                int kf = 1 + static_cast<int>(std::floor(std::log2(remaining / dt0)));
                kf = std::min(kf, K);
                if (kf >= 2) {
                    reuse_census = false;
                    settleAccumulators();
                    double dt0f = lts_dt0_;
                    const int Kf = assignTiers(dt0f, kf);
                    lts_valid_ = false;
                    lts_countdown_ = 0;
                    census_count_ = 0;
                    const int nsubf = 1 << (Kf - 1);
                    const double spanf = static_cast<double>(nsubf) * dt0f;
                    if (Kf > 1 && spanf <= remaining) {
                        if (opts_.order < 2)
                            reconstructState();
                        saveState();
                        runMacroCycle(dt0f, nsubf, forcing, t - t_current);
                        if (!stepAdmissible(censusDt(false, true), dt0f) ||
                            !macroCycleCellsAdmissible(dt0f)) {
                            ++n_macro_rejected_;
                            perf::count(perf::n_fv_macro_rejected);
                            restoreState();
                            std::fill(acc_a_.begin(), acc_a_.end(), 0.0);
                            std::fill(acc_q_.begin(), acc_q_.end(), 0.0);
                            std::fill(acc_nvol_.begin(), acc_nvol_.end(), 0.0);
                            acc_dirty_ = false;
                        } else {
                            ++n_macro_cycles_;
                            perf::count(perf::n_fv_macro_cycles);
                            if (tier_cap_hold_ > 0 && --tier_cap_hold_ == 0)
                                std::fill(cell_dt_cap_.begin(), cell_dt_cap_.end(), 1.0e30);
                            if (step_sink_)
                                emitConduitSteps(dt0f, spanf, true);
                            t += spanf;
                            steps += nsubf;
                            since_rebuild_ += nsubf;
                            last_h_ = dt0f;
                            min_h_ = (min_h_ <= 0.0) ? dt0f : std::min(min_h_, dt0f);
                            dt_cache_ = dt0f;
                            continue;
                        }
                    }
                }
            }
            // Fell through to the global path. The census taken above for the
            // stiffness test bounds a cycle and leaves the nodes out, so it is
            // not this substep's bound: the global census below is taken.
        }

        if (census_count_ <= 0) {
            dt_census_ = census(press, false);
            census_count_ = std::max(1, opts_.cfl_census_interval);
        }
        --census_count_;

        const double remaining = t_target - t;
        double dt = std::min(dt_census_, remaining);
        if (!(dt > 0.0))
            dt = remaining;
        // The floor is a LOOP GUARD, not a granularity (issue #156 R2 root
        // cause). constants::MIN_TIMESTEP (0.001 s) is legacy DYNWAVE routing
        // granularity — sane for an iterated implicit scheme, fatal for an
        // explicit one: clamping the census UP past the CFL limit detonated
        // every deck whose stiffest cell demanded dt < 1 ms. That single
        // clamp was the whole "high-celerity TPA instability" class, measured:
        // the a = 25 vs 150 m/s filling threshold IS the clamp boundary
        // (stable dt 1.4e-3 vs 2.4e-4 s on 0.04 m cells); e3's 0.23 m stub at
        // a = 300 was clamped ~7x over CFL and blew up bit-identically at
        // every FV_CFL because the census was discarded either way; e4's
        // non-monotone k3 "knife edge" was cells wandering across the clamp;
        // and the RK2-vs-Euler asymmetry was never the integrator — RK2
        // disables LTS, whose tier-0 dt is unclamped, so only RK2 was forced
        // through the clamped global path. kMinSubstep below exists solely so
        // a pathological collapse cannot loop forever (the 2M-step backstop
        // is the second line).
        if (dt < kMinSubstep)
            dt = std::min(kMinSubstep, remaining);

        // Take the substep, then re-census the state it produced. If a cell
        // crossed the crown (or wetted, or pressurized a node) the stable step
        // collapses, and the step just taken was not admissible — roll back and
        // retry. Every input to the decision is the solver state, so the retry
        // sequence is deterministic and identical on every backend, which is
        // what keeps compaction transparency (§6.10) intact.
        for (int attempt = 0;; ++attempt) {
            saveState();
            bool pressure_ok = true;
            if (opts_.time_integration == TimeIntegration::RK2) {
                // Heun / SSP-RK2 applied to the WHOLE operator, friction
                // included. Two forward steps at the same Δt, averaged:
                //   U⁽¹⁾ = S(Uⁿ),  U⁽²⁾ = S(U⁽¹⁾),  Uⁿ⁺¹ = ½(Uⁿ + U⁽²⁾).
                // Averaging the operator rather than splitting it keeps the
                // semi-implicit friction and the positivity limiter inside each
                // stage, where their stability arguments hold; a classical
                // two-stage form that applied them once would be neither.
                rkSave();
                takeSubstep(dt, forcing);
                takeSubstep(dt, forcing);
                rkAverage(forcing);
            } else {
                pressure_ok = takeSubstep(dt, forcing);
            }

            if (pressure_candidate_) {
                const double post = pressure_ok ? censusDt(anyPressurizedCell()) : 0.0;
                if (pressure_ok && stepAdmissible(post, dt))
                    break;
                restoreState();
                ++pressure_rejections_;
                if (attempt >= kMaxStepRetries || dt <= kMinSubstep)
                    throw std::runtime_error(
                        "Nonlinear pressure-storage step rejected after bounded retries; "
                        "status=" +
                        std::to_string(static_cast<int>(pressure_result_.status)) +
                        ", reached=" + std::to_string(t));
                dt = pressure_ok ? std::max(std::min(0.5 * dt, 0.9 * post), kMinSubstep)
                                 : std::max(0.5 * dt, kMinSubstep);
                dt = std::min(dt, remaining);
                continue;
            }
            if (attempt >= kMaxStepRetries || dt <= kMinSubstep)
                break;
            // Post-step census on the state actually reached — membership is
            // memoryless, so re-derive it (a cell may have crossed the crown
            // inside the step, in EITHER direction).
            const bool press_post = anyPressurizedCell();
            const double dt_post = censusDt(press_post);
            if (stepAdmissible(dt_post, dt)) {
                dt_reached = dt_post;
                reached_valid = !press_post;
                reached_tiered = false;
                break; // admissible
            }
            restoreState();
            dt = std::max(0.9 * dt_post, kMinSubstep);
            if (dt > remaining)
                dt = remaining;
        }
        dt_cache_ = dt; // what suggested_step() reports

        // The Courant bound, unlike the step taken, may legitimately survive
        // into a skipped census — that is the whole point of
        // FV_CFL_CENSUS_INTERVAL. Everything that can invalidate it resets the
        // countdown at its own site: a rebuild of the active lists and a
        // re-tier's settleAccumulators() above, an accepted or rejected macro
        // cycle, and — here — a RETRY, which is the post-step census having
        // proved the bound inadmissible for the state actually reached.
        //
        // A clamp to `remaining` proves nothing about the bound: the routing
        // step is simply ending, so it must NOT be written back. Writing the
        // clamped step into the cache is what the old `dt_cache_ = dt` did, and
        // the unconditional `census_count_ = 0` beside it existed to undo the
        // damage on the next substep. Both are gone; the countdown now counts,
        // which is what makes the option mean anything for the first time.
        //
        // Two known gaps at k > 1, neither reachable at the default of 1:
        //   * a retry whose shrunken dt is then clamped back up to `remaining`
        //     (line above) does not invalidate — benign because `t` then
        //     reaches t_target and the next advance() resets the countdown;
        //   * dt_post from the retry loop is a FRESHER bound than the one being
        //     counted down toward, and is discarded. Using it is the revised
        //     plan's Phase 1c', which also removes the pre-step census.
        //
        // At the default interval of 1 all of this is bit-identical: the
        // counter is reloaded to 1 and decremented to 0 in the same pass, so
        // the next substep censuses either way, and dt_cache_ still receives
        // the step taken so suggested_step() is unchanged.
        if (dt < dt_census_ && dt < remaining) {
            dt_census_ = dt;
            census_count_ = 0;
        }

        // A substep clamped to land on t_target is a sync sliver, not the
        // stable step; report it at the step it was clamped from (weighted by
        // the time it actually covered) so it does not pose as a minimum.
        if (step_sink_)
            emitConduitSteps((dt >= remaining) ? std::max(dt, dt_census_) : dt, dt, false);
        t += dt;
        // RK2 is two full operator evaluations per accepted step; count both,
        // or the reported substeps-per-step halves the actual work done.
        steps += (opts_.time_integration == TimeIntegration::RK2) ? 2 : 1;
        ++since_rebuild_;
        last_h_ = dt;
        min_h_ = (min_h_ <= 0.0) ? dt : std::min(min_h_, dt);

        // Backstop against a pathological dt collapse turning one routing step
        // into an unbounded loop. The caller sees the shortfall in the returned
        // time and can shrink the routing step.
        if (steps > 2000000L)
            break;
    }

    // Publish a complete state: any flux still booked but not yet drained is
    // water the engine would otherwise never see.
    settleAccumulators();
    // From here until the next advance() nothing but this solver derives the
    // cell state, so the entry refresh can be skipped next time. The
    // pressurized-implicit and TPA paths rewrite cell momentum / regime
    // flags outside the plain update and keep the unconditional refresh.
    state_clean_ = !opts_.pressurized_implicit && !tpa_;

    // Publish eligibility must reflect the state actually reached, not the
    // static classification: a pondable junction that rose above its rim was
    // DEMOTED to the bucket path mid-step (algebraicActive), and its head now
    // comes from a real volume ledger that the incident conduit cells cannot
    // describe. Reconstructing it would erase the pond -- caught by
    // FvEngine.PondedNodeStillReportsItsFloodingRate.
    for (std::size_t un = 0; un < node_pub_.size(); ++un)
        if (node_pub_[un] && !algebraicActive(static_cast<int>(un)))
            node_pub_[un] = 0;

    // Divergence guard (issue #156 R3, bounds documented at their definition).
    // The retry loop cannot reject a dt-independent amplification — all 8
    // retries fail identically and the step is accepted — so the state that
    // survives to here is the last line of defence. Track the worst offender
    // by its ratio to the bound so the reported element is the one furthest
    // gone, not the first one found.
    div_link_ = -1;
    // Plan N3: with the cells on the device, the packet's per-conduit pre-screen says whether any
    // cell can be an offender (non-finite, or beyond either bound); only then are the cells pulled
    // and the scan below runs as it always did. No flag, no offender: the scan would find nothing.
    if (cells_on_device_) {
        bool any = false;
        for (const double f : publish_.diverged)
            any = any || f != 0.0;
        if (any)
            ensureHostCells();
    }
    if (!cells_on_device_) {
        double worst = 1.0;
        const int n_cells = mesh_->n_cells();
        for (int c = 0; c < n_cells; ++c) {
            const auto uc = static_cast<std::size_t>(c);
            const double a = state_->cell_a[uc];
            const double q = state_->cell_q[uc];
            const double h = state_->cell_h[uc];
            const double u = cell_u_[uc];
            double ratio;
            const char* what;
            double bad = h;
            if (!std::isfinite(a) || !std::isfinite(q) || !std::isfinite(h)) {
                ratio = std::numeric_limits<double>::infinity();
                what = "non-finite state";
                bad = !std::isfinite(a) ? a : (!std::isfinite(q) ? q : h);
            } else if (std::fabs(u) > kDivergedVelocity * worst) {
                ratio = std::fabs(u) / kDivergedVelocity;
                what = "velocity (ft/s)";
            } else if (std::fabs(h) > kDivergedDepth * worst) {
                ratio = std::fabs(h) / kDivergedDepth;
                what = "depth magnitude (ft)";
            } else {
                continue;
            }
            worst = std::min(ratio, std::numeric_limits<double>::max());
            div_link_ = mesh_->conduit_link[static_cast<std::size_t>(mesh_->cell_conduit[uc])];
            div_value_ = (what[0] == 'v') ? u : bad;
            div_what_ = what;
            if (!std::isfinite(ratio))
                break; // cannot get worse
        }
    }

    last_nsteps_ = steps;
    total_steps_ += steps;
    perf::count(perf::n_fv_substep, steps);
    sim_time_ += (t - t_current);
    suggested_h_ = (dt_cache_ > 0.0 && dt_cache_ < 1.0e29) ? dt_cache_ : 0.0;
    return t;
}

} // namespace openswmm::fv
