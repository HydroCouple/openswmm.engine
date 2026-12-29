/**
 * @file      test_fv_solver_network.cpp
 * @brief     Network-level gates for the explicit FV 1D solver (plan §6.3–6.11).
 *
 * @details
 *   §6.3   Steady-state gates: Manning normal depth on a uniform slope, and
 *          subcritical flow over a bump. The full SWASHES matrix lives in the
 *          separate epaswmm5_qa suite (its reserved `1d-fv` column); these are
 *          the in-repo gates that catch a broken bed-slope source or friction
 *          closure before that campaign runs.
 *   §6.5   Virtual-junction equivalence — including the REVERSED-orientation
 *          splice, which the [VIRTUAL_JUNCTIONS] rules permit and which is the
 *          only case where the face direction bookkeeping can be wrong.
 *   §6.6   Mixed-flow transitions: filling bore, and pressurize/depressurize
 *          cycling for hysteresis-free behaviour.
 *   §6.10  Compaction results-transparency — bit-identical, not merely close.
 *   §6.11  Scalar transport: uniform-field preservation, discrete maximum
 *          principle, solute mass conservation, the four-way front-sharpness
 *          comparison that decides D-FV2 on measurement, and the implicit
 *          dispersion gate.
 *
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

#include "fv_test_support.hpp"

using namespace fvtest;
namespace k = openswmm::fv::kernels;

namespace {

constexpr double kG = 32.2;

/**
 * @brief Advance a fresh two-node channel under constant upstream inflow/downstream stage.
 *
 * Constructs/initializes a local solver, keeps local forcing arrays alive through synchronous
 * advances and ignores returned achieved times. No files or status assertions are produced; solver
 * exceptions propagate and channel state is not rolled back.
 *
 * @param[in,out] ch Compatible initialized-shape channel with exactly the two boundary-node slots
 *     used by the fixture; water state is advanced.
 * @param[in] opts Solver options borrowed during the local solver lifetime.
 * @param[in] t_end Final model time in seconds, starting at zero; <=1e-9 performs no advances.
 * @param[in] step Strictly positive reporting-size window in seconds; final interval is clipped.
 * @param[in] q_in Node-zero lateral inflow in CFS.
 * @param[in] stage_dn Absolute fixed head at node1 in feet; node0 fixed head is NaN for free
 *     solution.
 */
void runNoded(Channel& ch, const FvOptions& opts, double t_end, double step, double q_in,
              double stage_dn) {
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, opts);

    std::vector<double> lateral = {q_in, 0.0};
    std::vector<double> fixed = {std::numeric_limits<double>::quiet_NaN(), stage_dn};
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    for (double t = 0.0; t < t_end - 1.0e-9; t += step)
        s.advance(t, std::min(t + step, t_end), f);
}

/**
 * @brief Write the current channel profile as a reviewable CSV.
 *
 * Creates output directories through an ignored error code, truncates name.csv and silently returns
 * if open fails. Columns are x/zb/depth ft, area ft2, q CFS and eta ft, with x=(i+.5)*dx in storage
 * order. Later write/close status is unchecked; does not reorder reversed chains or mutate state.
 *
 * @param[in] ch Channel with n valid cell metrics/state rows and dx in feet.
 * @param[in] name Filesystem-safe basename under outputDir(), without .csv.
 */
void dump(const Channel& ch, const std::string& name) {
    std::error_code ec;
    std::filesystem::create_directories(outputDir(), ec);
    std::ofstream os(outputDir() + "/" + name + ".csv");
    if (!os)
        return;
    os << "x,zb,depth,area,q,eta\n";
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        os << (static_cast<double>(i) + 0.5) * ch.dx << ',' << ch.mesh.cell_zb[ui] << ','
           << ch.state.cell_h[ui] << ',' << ch.state.cell_a[ui] << ',' << ch.state.cell_q[ui] << ','
           << (ch.mesh.cell_zb[ui] + ch.state.cell_h[ui]) << '\n';
    }
}

} // namespace

// ===========================================================================
// §6.3 — Steady state
// ===========================================================================

TEST(FvNetwork, ReachesManningNormalDepthOnAUniformSlope) {
    // Wide rectangle: normal depth for discharge q per unit width is
    //   h_n = (n·q / (φ·√S))^{3/5}, using R ≈ h.
    // This is the gate that ties the bed-slope source and the friction closure
    // together — either one wrong on its own moves the equilibrium depth.
    const double width = 40.0, slope = 0.002, manning = 0.030;
    const double Q = 300.0;
    const int n = 240;
    const double dx = 25.0;

    auto bed = [&](double x) { return 50.0 - slope * x; };
    Channel ch = makeNodedChannel(rectOpen(width, 25.0), n, dx, bed, manning);

    const double q_unit = Q / width;
    const double hn = std::pow(manning * q_unit / (1.486 * std::sqrt(slope)), 0.6);
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ch.state.cell_a[ui] = width * hn;
        ch.state.cell_q[ui] = Q;
    }
    ch.state.node_head[0] = ch.mesh.node_invert[0] + hn;
    ch.state.node_head[1] = ch.mesh.node_invert[1] + hn;

    FvOptions o = defaultOptions();
    runNoded(ch, o, 3000.0, 60.0, Q, ch.mesh.node_invert[1] + hn);
    dump(ch, "normal_depth_uniform_slope");

    for (int i = n / 4; i < 3 * n / 4; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        EXPECT_NEAR(ch.state.cell_h[ui], hn, 0.06 * hn) << "depth off normal at cell " << i;
        EXPECT_NEAR(ch.state.cell_q[ui], Q, 0.06 * Q) << "discharge off target at cell " << i;
    }
}

TEST(FvNetwork, SubcriticalFlowOverABumpConservesEnergy) {
    // The SWASHES bump-subcritical configuration. On a frictionless bed the
    // energy head E = h + z + u²/2g is constant; a scheme that is not
    // well-balanced through the bump loses that outright.
    const double width = 10.0, Q = 45.0, L = 25.0;
    const int n = 250;
    const double dx = L / n;
    auto bed = [](double x) {
        return (x > 8.0 && x < 12.0) ? 0.2 - 0.05 * (x - 10.0) * (x - 10.0) : 0.0;
    };
    Channel ch = makeNodedChannel(rectOpen(width, 6.0), n, dx, bed, 0.0);

    const double h_out = 2.0;
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ch.state.cell_a[ui] = width * std::max(0.1, h_out - ch.mesh.cell_zb[ui]);
        ch.state.cell_q[ui] = Q;
    }
    ch.state.node_head[0] = h_out;
    ch.state.node_head[1] = h_out;

    FvOptions o = defaultOptions();
    runNoded(ch, o, 600.0, 5.0, Q, h_out);
    dump(ch, "bump_subcritical");

    double emin = 1.0e30, emax = -1.0e30;
    for (int i = 5; i < n - 5; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double h = ch.state.cell_h[ui];
        if (h < 1.0e-3)
            continue;
        const double u = ch.state.cell_q[ui] / (width * h);
        const double e = h + ch.mesh.cell_zb[ui] + u * u / (2.0 * kG);
        emin = std::min(emin, e);
        emax = std::max(emax, e);
    }
    EXPECT_LT(emax - emin, 0.08 * h_out)
        << "energy head varied by " << (emax - emin) << " ft across the bump";
}

// ===========================================================================
// §6.5 — Virtual-junction equivalence
// ===========================================================================

namespace {

/**
 * @brief Build a two-conduit walled channel joined by one explicit virtual face.
 *
 * Samples bed10-.001*x, constructs virtual-face orientation and cell-face mappings explicitly, and
 * leaves per-conduit slopes at zero. No physical state is seeded or run. Does not validate
 * counts/geometry; allocation/build failures propagate.
 *
 * @param[in] xs Cross-section parameters in internal feet-based units; compatible with
 *     buildGeometry.
 * @param[in] half Strictly positive cells per conduit;2*half and derived arrays must fit
 *     integer/storage limits.
 * @param[in] dx Strictly positive uniform cell length in feet.
 * @param[in] manning Uniform Manning roughness; native roughness factor uses gravity32.2 and
 *     US1.486 coefficient.
 * @param[in] reversed Reverse the second conduit's cell order/axis signs to represent
 *     A-to-VJ-from-B orientation.
 * @return Owned channel with 2*half cells, one geometry/chain, no hydraulic nodes/species and
 *     zero-resized water state.
 */
Channel makeSplitChannel(const XSectParams& xs, int half, double dx, double manning,
                         bool reversed) {
    Channel ch;
    ch.n = 2 * half;
    ch.dx = dx;

    ch.mesh.geom.resize(1);
    buildGeometry(xs, xsect::isOpen(xs.type), 100.0, ch.mesh.geom[0]);
    ch.mesh.geom[0].barrels = 1;
    ch.mesh.conduit_section = {0, 0};
    ch.mesh.conduit_roughness = {manning, manning};
    ch.mesh.conduit_rough_factor.assign(2, 32.2 * (manning / 1.486) * (manning / 1.486));
    ch.mesh.conduit_loss_inlet.assign(2, 0.0);
    ch.mesh.conduit_loss_outlet.assign(2, 0.0);
    ch.mesh.conduit_slope.assign(2, 0.0);
    ch.mesh.conduit_culvert_code.assign(2, 0);
    ch.mesh.conduit_culvert_curve.assign(2, hydkernels::CulvertCurve{});
    ch.mesh.conduit_culvert_mitered.assign(2, 0);

    auto bed = [&](double x) { return 10.0 - 0.001 * x; };

    for (int i = 0; i < 2 * half; ++i) {
        double x;
        if (i < half || !reversed) {
            x = (static_cast<double>(i) + 0.5) * dx;
        } else {
            const int j = i - half; // reversed: far end first
            x = (static_cast<double>(2 * half - j) - 0.5) * dx;
        }
        ch.mesh.cell_geom.push_back(0);
        ch.mesh.cell_conduit.push_back(i < half ? 0 : 1);
        ch.mesh.cell_dx.push_back(dx);
        ch.mesh.cell_zb.push_back(bed(x));
    }

    auto add_face = [&](int cl, int cr, double zb, double fdx, int8_t dl, int8_t dr, bool vj) {
        ch.mesh.face_cl.push_back(cl);
        ch.mesh.face_cr.push_back(cr);
        ch.mesh.face_node.push_back(-1);
        ch.mesh.face_zb.push_back(zb);
        ch.mesh.face_dx.push_back(fdx);
        ch.mesh.face_dir_l.push_back(dl);
        ch.mesh.face_dir_r.push_back(dr);
        ch.mesh.face_virtual.push_back(vj ? uint8_t{1} : uint8_t{0});
        ch.mesh.face_vj_node.push_back(-1);
    };

    add_face(-1, 0, bed(0.0), 0.5 * dx, 1, 1, false); // wall
    for (int i = 1; i < half; ++i)
        add_face(i - 1, i, bed(i * dx), dx, 1, 1, false);

    // The virtual junction. Chain A's downstream end is always on the left.
    // When B is reversed its downstream end also meets the junction, so B's
    // axis opposes the face normal: dir_r = −1.
    const int b_first = reversed ? (2 * half - 1) : half;
    add_face(half - 1, b_first, bed(half * dx), dx, 1, reversed ? int8_t{-1} : int8_t{1}, true);

    if (reversed) {
        // Walking downstream means walking DOWN the index range; each such face
        // sits at both incident cells' upstream ends in their own axes.
        for (int j = 2 * half - 1; j > half; --j)
            add_face(j, j - 1, bed((2 * half - (j - half)) * dx), dx, -1, -1, false);
        add_face(half, -1, bed(2 * half * dx), 0.5 * dx, -1, 1, false);
    } else {
        for (int i = half + 1; i < 2 * half; ++i)
            add_face(i - 1, i, bed(i * dx), dx, 1, 1, false);
        add_face(2 * half - 1, -1, bed(2 * half * dx), 0.5 * dx, 1, 1, false);
    }

    const int nc = 2 * half;
    ch.mesh.cell_face0.assign(static_cast<std::size_t>(nc), -1);
    ch.mesh.cell_face1.assign(static_cast<std::size_t>(nc), -1);
    ch.mesh.cell_side0.assign(static_cast<std::size_t>(nc), 0);
    ch.mesh.cell_side1.assign(static_cast<std::size_t>(nc), 0);
    for (int f = 0; f < ch.mesh.n_faces(); ++f) {
        const auto uf = static_cast<std::size_t>(f);
        auto attach = [&](int cell, int8_t side) {
            const auto uc = static_cast<std::size_t>(cell);
            if (ch.mesh.cell_face0[uc] < 0) {
                ch.mesh.cell_face0[uc] = f;
                ch.mesh.cell_side0[uc] = side;
            } else {
                ch.mesh.cell_face1[uc] = f;
                ch.mesh.cell_side1[uc] = side;
            }
        };
        if (ch.mesh.face_cl[uf] >= 0)
            attach(ch.mesh.face_cl[uf], 0);
        if (ch.mesh.face_cr[uf] >= 0)
            attach(ch.mesh.face_cr[uf], 1);
    }

    ch.mesh.chain_ptr = {0, nc};
    ch.mesh.cell_chain.assign(static_cast<std::size_t>(nc), 0);
    ch.mesh.cell_chain_pos.resize(static_cast<std::size_t>(nc));
    for (int i = 0; i < nc; ++i) {
        ch.mesh.chain_cells.push_back(i);
        ch.mesh.chain_dir.push_back(1);
        ch.mesh.cell_chain_pos[static_cast<std::size_t>(i)] = i;
    }
    ch.mesh.node_face_ptr.assign(1, 0);
    ch.state.resize(nc, 0, 0);
    return ch;
}

/**
 * @brief Map physical upstream-to-downstream positions to split-channel cell indices.
 *
 * No bounds/count validation occurs; nonpositive counts yield empty loops rather than a useful
 * channel mapping.
 *
 * @param[in] half Intended positive cells per chain;2*half must fit int.
 * @param[in] reversed Reverse indices of the second half when true.
 * @return Owned index vector0..half-1 followed by second-half forward/reverse order; no mesh is
 *     accessed.
 */
std::vector<int> physicalOrder(int half, bool reversed) {
    std::vector<int> order;
    for (int i = 0; i < half; ++i)
        order.push_back(i);
    if (reversed)
        for (int j = 2 * half - 1; j >= half; --j)
            order.push_back(j);
    else
        for (int j = half; j < 2 * half; ++j)
            order.push_back(j);
    return order;
}

} // namespace

TEST(FvNetwork, VirtualJunctionIsIndistinguishableFromAnInteriorCut) {
    const int half = 60;
    const double dx = 8.0;
    const XSectParams xs = rectOpen(15.0, 12.0);
    auto bed = [](double x) { return 10.0 - 0.001 * x; };

    auto seed = [&](Channel& c, const std::vector<int>& order) {
        for (std::size_t j = 0; j < order.size(); ++j) {
            const auto uc = static_cast<std::size_t>(order[j]);
            const double x = (static_cast<double>(j) + 0.5) * dx;
            const double eta = (x < 400.0) ? 12.0 : 10.5; // a step to propagate
            c.state.cell_a[uc] =
                k::areaOfDepth(c.mesh.geom[0], std::max(0.0, eta - c.mesh.cell_zb[uc]));
            c.state.cell_q[uc] = 0.0;
        }
    };

    std::vector<int> identity(static_cast<std::size_t>(2 * half));
    for (int i = 0; i < 2 * half; ++i)
        identity[static_cast<std::size_t>(i)] = i;

    for (bool reversed : {false, true}) {
        Channel plain = makeWalledChannel(xs, 2 * half, dx, bed, 0.02);
        seed(plain, identity);
        // Beds range from about 9 to 10 ft. Keep both sides wet so this
        // equivalence check actually evaluates fluxes and transports water.
        ASSERT_GT(totalVolume(plain), 0.0);
        ASSERT_GT(plain.state.cell_a.front(), 0.0);
        ASSERT_GT(plain.state.cell_a.back(), 0.0);
        Channel split = makeSplitChannel(xs, half, dx, 0.02, reversed);
        const std::vector<int> order = physicalOrder(half, reversed);
        seed(split, order);

        FvOptions o = defaultOptions();
        ExplicitFvSolver s1, s2;
        s1.initialize(plain.mesh, plain.state, o);
        s2.initialize(split.mesh, split.state, o);
        FvStepForcing f;
        for (double t = 0.0; t < 120.0; t += 10.0) {
            s1.advance(t, t + 10.0, f);
            s2.advance(t, t + 10.0, f);
        }

        // Cell-level agreement — the strongest form of the equivalence test in
        // the virtual-junction plan §9.2.
        for (std::size_t j = 0; j < order.size(); ++j) {
            const auto up = static_cast<std::size_t>(j);
            const auto us = static_cast<std::size_t>(order[j]);
            const double sgn = (reversed && order[j] >= half) ? -1.0 : 1.0;
            EXPECT_NEAR(split.state.cell_a[us], plain.state.cell_a[up], 1.0e-10)
                << (reversed ? "reversed" : "forward") << " area at position " << j;
            EXPECT_NEAR(sgn * split.state.cell_q[us], plain.state.cell_q[up], 1.0e-8)
                << (reversed ? "reversed" : "forward") << " discharge at position " << j;
        }
    }
}

// A lateral inflow AT the virtual junction (plans/VJ_LATERAL_INFLOW_PLAN_
// 2026-09-04.md §E3). The node owns no faces, so the solver must split the
// water into the two cells adjoining the spliced face; before that split the
// forcing was silently discarded. Closed (walled) channel: every drop injected
// has to show up in the cells.
TEST(FvNetwork, VirtualJunctionLateralIsSplitIntoBothSpliceCells) {
    const int half = 20;
    const double dx = 8.0;
    const XSectParams xs = rectOpen(15.0, 12.0);
    Channel ch = makeSplitChannel(xs, half, dx, 0.02, false);

    // One node — the virtual junction the split face (index `half`)
    // replaced. It has no face list of its own; node_vj_face is the only
    // association the solver gets.
    const int f_vj = half;
    ch.mesh.node_invert = {ch.mesh.face_zb[static_cast<std::size_t>(f_vj)]};
    ch.mesh.node_full_depth = {1.0e6};
    ch.mesh.node_ponded_area = {0.0};
    ch.mesh.node_kind = {kNodeVirtual};
    ch.mesh.node_area = {openswmm::constants::MIN_SURFAREA};
    ch.mesh.node_vol_off = {-1};
    ch.mesh.node_vol_dmax = {0.0};
    ch.mesh.node_vol_atop = {0.0};
    ch.mesh.node_vj_face = {f_vj};
    ch.mesh.node_face_ptr = {0, 0};
    ch.mesh.face_vj_node[static_cast<std::size_t>(f_vj)] = 0;
    ch.state.resize(2 * half, 1, 0);
    seedLevel(ch, 11.0); // level pool: nothing moves but the lateral

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);

    const double q_lat = 2.0;
    std::vector<double> lateral = {q_lat};
    std::vector<double> fixed = {std::numeric_limits<double>::quiet_NaN()};
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 1;

    const auto ul = static_cast<std::size_t>(half - 1);
    const auto ur = static_cast<std::size_t>(half);
    const double v0 = totalVolume(ch);
    const double a_l0 = ch.state.cell_a[ul];
    const double a_r0 = ch.state.cell_a[ur];

    s.advance(0.0, 1.0, f);
    // The first second lands the water in the two spliced cells, half each
    // (up to the flux exchange that already starts spreading it).
    const double d_l = ch.state.cell_a[ul] - a_l0;
    const double d_r = ch.state.cell_a[ur] - a_r0;
    EXPECT_GT(d_l, 0.0);
    EXPECT_GT(d_r, 0.0);
    EXPECT_NEAR(d_l, d_r, 0.05 * std::max(d_l, d_r));

    for (double t = 1.0; t < 60.0; t += 1.0)
        s.advance(t, t + 1.0, f);
    EXPECT_NEAR(totalVolume(ch) - v0, q_lat * 60.0, 1.0e-9 * q_lat * 60.0)
        << "the lateral at the virtual junction is not conserved";
}

// ===========================================================================
// §6.6 — Mixed-flow transitions
// ===========================================================================

TEST(FvNetwork, FillingBorePropagatesAndPressurizesWithoutRinging) {
    // A horizontal closed pipe, initially part-full, driven by a node head well
    // above the crown: a filling bore runs down the pipe. The gates are that it
    // ARRIVES and pressurizes, and that the crown crossing produces no
    // oscillation — which is what the tapered slot mouth exists to prevent.
    const double D = 3.0;
    const int n = 200;
    Channel ch = makeNodedChannel(circular(D), n, 10.0, [](double) { return 0.0; }, 0.013);
    for (int i = 0; i < n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 0.6);
    ch.state.node_head[0] = 12.0; // 9 ft above the crown
    ch.state.node_head[1] = 0.6;

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);

    std::vector<double> lateral = {0.0, 0.0};
    std::vector<double> fixed = {12.0, 0.6};
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    for (double t = 0.0; t < 120.0; t += 1.0)
        s.advance(t, t + 1.0, f);
    dump(ch, "filling_bore");

    int pressurized = 0;
    for (int i = 0; i < n / 3; ++i)
        if (ch.state.cell_h[static_cast<std::size_t>(i)] > D)
            ++pressurized;
    EXPECT_GT(pressurized, n / 8) << "bore never pressurized the upstream reach";

    // Monotone depth profile: ringing at the crown crossing shows up here.
    for (int i = 1; i < n; ++i) {
        const double a = ch.state.cell_h[static_cast<std::size_t>(i - 1)];
        const double b = ch.state.cell_h[static_cast<std::size_t>(i)];
        EXPECT_LE(b, a + 1.0e-4) << "non-monotone depth (ringing) between cells " << i - 1
                                 << " and " << i;
    }
}

TEST(FvNetwork, PressurizeDepressurizeCyclingIsHysteresisFree) {
    // Drive the pipe over the crown and back down twice. The static taper
    // carries no state, so the second cycle must land exactly on the first — a
    // relaxing (dynamic) slot would not, which is precisely why plan §3.3.6
    // rejects DPS for this scheme.
    const double D = 3.0;
    const int n = 60;
    Channel ch = makeNodedChannel(circular(D), n, 10.0, [](double) { return 0.0; }, 0.013);
    for (int i = 0; i < n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 1.0);
    ch.state.node_head[0] = 1.0;
    ch.state.node_head[1] = 1.0;

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);

    std::vector<double> lateral = {0.0, 0.0};
    std::vector<double> fixed(2, 1.0);
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    // Hold each state long enough to SETTLE. Comparing two unsettled transients
    // would only measure how far the run got, not whether the closure carries
    // memory — the holds have to reach the rest state for the comparison to
    // mean anything.
    double t = 0.0;
    auto hold = [&](double head, double seconds) {
        fixed[0] = head;
        fixed[1] = head;
        for (double e = 0.0; e < seconds; e += 5.0) {
            s.advance(t, t + 5.0, f);
            t += 5.0;
        }
    };
    auto restError = [&](double head) {
        double worst = 0.0;
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            worst = std::max(
                worst, std::fabs(ch.state.cell_a[ui] - k::areaOfDepth(ch.mesh.geom[0], head)));
        }
        return worst;
    };

    hold(8.0, 1500.0);
    const std::vector<double> pressurized_1 = ch.state.cell_a;
    const double rest_hi = restError(8.0);
    dump(ch, "cycle_pressurized_1");
    hold(1.0, 1500.0);
    const std::vector<double> open_1 = ch.state.cell_a;

    hold(8.0, 1500.0);
    const std::vector<double> pressurized_2 = ch.state.cell_a;
    hold(1.0, 1500.0);
    const std::vector<double> open_2 = ch.state.cell_a;

    // Each hold reaches the analytic rest state for its head. The residual is
    // undamped sloshing, not closure error — friction is weak once the pipe
    // pressurizes because the hydraulic radius is frozen at r_full — so the
    // tolerances below bound the transient, deliberately, rather than pretending
    // a 1500 s hold converges to the last bit.
    const double a_rest = k::areaOfDepth(ch.mesh.geom[0], 8.0);
    EXPECT_LT(rest_hi, 1.0e-5 * a_rest) << "pressurized hold never settled";

    // The load-bearing assertion: the SECOND visit lands on the first. A
    // relaxing (dynamic) slot carries state across the crown crossing and would
    // differ by of order the slot storage — percent-level, four orders above
    // this bound. A static taper is memoryless and lands back on itself.
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        EXPECT_NEAR(pressurized_2[ui], pressurized_1[ui], 1.0e-6 * a_rest)
            << "pressurized state drifted between cycles at cell " << i;
        EXPECT_NEAR(open_2[ui], open_1[ui], 1.0e-6 * a_rest)
            << "open-channel state drifted between cycles at cell " << i;
    }
}

// ===========================================================================
// §6.10 — Compaction transparency
// ===========================================================================

TEST(FvNetwork, CompactionIsBitIdenticalToTheFullSweep) {
    // A wetting front advancing into a long dry reach — the case work-list
    // compaction is designed for, and the case a too-tight active set would
    // silently truncate.
    const int n = 600;
    const double dx = 5.0;
    auto bed = [](double x) { return 20.0 - 0.004 * x; };

    auto build = [&]() {
        Channel c = makeWalledChannel(rectOpen(10.0, 15.0), n, dx, bed, 0.02);
        for (int i = 0; i < 40; ++i)
            c.state.cell_a[static_cast<std::size_t>(i)] = 10.0 * 6.0;
        return c;
    };

    Channel plain = build();
    Channel packed = build();

    FvOptions o1 = defaultOptions();
    o1.compaction = false;
    FvOptions o2 = defaultOptions();
    o2.compaction = true;

    ExplicitFvSolver s1, s2;
    s1.initialize(plain.mesh, plain.state, o1);
    s2.initialize(packed.mesh, packed.state, o2);

    FvStepForcing f;
    for (double t = 0.0; t < 300.0; t += 5.0) {
        s1.advance(t, t + 5.0, f);
        s2.advance(t, t + 5.0, f);
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            ASSERT_EQ(packed.state.cell_a[ui], plain.state.cell_a[ui])
                << "compaction diverged (area) at cell " << i << ", t=" << t;
            ASSERT_EQ(packed.state.cell_q[ui], plain.state.cell_q[ui])
                << "compaction diverged (flow) at cell " << i << ", t=" << t;
        }
    }
    // Confirm the skip actually engaged — otherwise the check is vacuous.
    const auto st = s2.run_stats();
    ASSERT_GE(st.active_frac_min, 0.0);
    EXPECT_LT(st.active_frac_min, 0.9)
        << "compaction never skipped anything; transparency check is vacuous";
}

// ===========================================================================
// §6.11 — Scalar transport
// ===========================================================================

namespace {

/**
 * @brief Build a flat frictionless walled rectangular channel with scalar storage.
 *
 * Uses a flat zero bed and no nodes. Does not run transport or retain external pointers;
 * allocation/helper failures propagate.
 *
 * @param[in] n Positive cell count supported by makeWalledChannel and state allocation.
 * @param[in] dx Positive cell length in feet.
 * @param[in] nspecies Nonnegative scalar row count.
 * @return Owned 10 ft wide,15 ft maximum-depth channel with zero-resized water and species state;
 *     caller seeds area/discharge/concentration.
 */
Channel makeTransportChannel(int n, double dx, int nspecies) {
    Channel ch = makeWalledChannel(rectOpen(10.0, 15.0), n, dx, [](double) { return 0.0; }, 0.0);
    ch.state.resize(n, 0, nspecies);
    return ch;
}

/**
 * @brief Integrate one cell concentration row against physical channel water volume.
 *
 * No unit conversion, wet/dry filtering, finite validation or state mutation occurs.
 *
 * @param[in] ch Channel with consistent n, area ft2, cell length ft and species-major concentration
 *     arrays.
 * @param[in] s Valid nonnegative species index; unchecked before offset arithmetic.
 * @return Sum concentration*area*dx, in the scalar row's native concentration*ft3 amount units;
 *     zero for no cells.
 */
double soluteMass(const Channel& ch, int s) {
    const auto base = static_cast<std::size_t>(s) * static_cast<std::size_t>(ch.n);
    double m = 0.0;
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        m += ch.state.cell_phi[base + ui] * ch.state.cell_a[ui] * ch.mesh.cell_dx[ui];
    }
    return m;
}

} // namespace

TEST(FvNetwork, UniformConcentrationStaysUniformUnderArbitraryFlow) {
    // The sharpest flux-consistency gate (§6.11a). If the species flux were
    // built from a separately-evaluated velocity rather than the SAME mass flux
    // the water used, this fails on the first substep.
    const int n = 200;
    Channel ch = makeTransportChannel(n, 5.0, 1);
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double x = (static_cast<double>(i) + 0.5) * 5.0;
        ch.state.cell_a[ui] = 10.0 * (4.0 + 3.0 * std::sin(x / 80.0));
        ch.state.cell_q[ui] = 60.0 * std::cos(x / 60.0);
        ch.state.cell_phi[ui] = 7.25;
    }

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    FvStepForcing f;
    for (double t = 0.0; t < 600.0; t += 10.0) {
        s.advance(t, t + 10.0, f);
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (ch.state.cell_h[ui] <= k::kDryDepth)
                continue;
            ASSERT_NEAR(ch.state.cell_phi[ui], 7.25, 1.0e-10)
                << "uniform field broke at cell " << i << ", t=" << t;
        }
    }
}

TEST(FvNetwork, StepConcentrationObeysTheDiscreteMaximumPrinciple) {
    const int n = 300;
    Channel base = makeTransportChannel(n, 4.0, 1);
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        base.state.cell_a[ui] = 10.0 * 5.0;
        base.state.cell_q[ui] = 200.0;
        base.state.cell_phi[ui] = (i < n / 3) ? 100.0 : 0.0;
    }

    for (ScalarScheme sch :
         {ScalarScheme::UPWIND, ScalarScheme::MUSCL, ScalarScheme::QUICKEST_ULTIMATE}) {
        Channel c = base;
        FvOptions o = defaultOptions();
        o.scalar_scheme = sch;
        ExplicitFvSolver s;
        s.initialize(c.mesh, c.state, o);
        FvStepForcing f;
        for (double t = 0.0; t < 60.0; t += 5.0) {
            s.advance(t, t + 5.0, f);
            for (int i = 0; i < n; ++i) {
                const double p = c.state.cell_phi[static_cast<std::size_t>(i)];
                ASSERT_GE(p, -1.0e-9) << "negative concentration, scheme " << static_cast<int>(sch);
                ASSERT_LE(p, 100.0 + 1.0e-9) << "new maximum, scheme " << static_cast<int>(sch);
            }
        }
    }
}

TEST(FvNetwork, SoluteMassIsConservedInAClosedReach) {
    const int n = 200;
    Channel ch = makeTransportChannel(n, 5.0, 2);
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double x = (static_cast<double>(i) + 0.5) * 5.0;
        ch.state.cell_a[ui] = 10.0 * (5.0 + 1.5 * std::sin(x / 70.0));
        ch.state.cell_phi[ui] = (i > 60 && i < 100) ? 50.0 : 1.0;
        ch.state.cell_phi[static_cast<std::size_t>(n) + ui] = 3.0 + 0.01 * static_cast<double>(i);
    }

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double m0 = soluteMass(ch, 0), m1 = soluteMass(ch, 1);

    FvStepForcing f;
    for (double t = 0.0; t < 400.0; t += 10.0)
        s.advance(t, t + 10.0, f);

    EXPECT_NEAR(soluteMass(ch, 0), m0, 1.0e-9 * m0);
    EXPECT_NEAR(soluteMass(ch, 1), m1, 1.0e-9 * m1);
}

TEST(FvNetwork, FrontSharpnessSeparatesRiemannFromReconstruction) {
    // §6.11(d): the four-way comparison that separates the Riemann solver's
    // contribution (the contact wave) from the reconstruction's (order of
    // accuracy). Both layers are needed — HLLC alone is still first-order
    // upwind on the scalar, and no reconstruction can recover a wave HLL
    // averaged away. The measured widths are written out so D-FV2 is decided
    // on numbers rather than convention.
    const int n = 400;
    const double dx = 4.0;

    auto measureWidth = [&](RiemannSolver rs, ScalarScheme sch) {
        Channel c = makeTransportChannel(n, dx, 1);
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            c.state.cell_a[ui] = 10.0 * 5.0;
            c.state.cell_q[ui] = 250.0;
            c.state.cell_phi[ui] = (i < 80) ? 1.0 : 0.0;
        }
        FvOptions o = defaultOptions();
        o.riemann = rs;
        o.scalar_scheme = sch;
        ExplicitFvSolver s;
        s.initialize(c.mesh, c.state, o);
        FvStepForcing f;
        for (double t = 0.0; t < 200.0; t += 10.0)
            s.advance(t, t + 10.0, f);
        int w = 0;
        for (int i = 0; i < n; ++i) {
            const double p = c.state.cell_phi[static_cast<std::size_t>(i)];
            if (p > 0.05 && p < 0.95)
                ++w;
        }
        return w;
    };

    const int hll_upwind = measureWidth(RiemannSolver::HLL, ScalarScheme::UPWIND);
    const int hllc_upwind = measureWidth(RiemannSolver::HLLC, ScalarScheme::UPWIND);
    const int hllc_muscl = measureWidth(RiemannSolver::HLLC, ScalarScheme::MUSCL);
    const int hllc_quick = measureWidth(RiemannSolver::HLLC, ScalarScheme::QUICKEST_ULTIMATE);

    std::error_code ec;
    std::filesystem::create_directories(outputDir(), ec);
    std::ofstream os(outputDir() + "/front_sharpness.csv");
    os << "riemann,scalar_scheme,front_width_cells\n"
       << "HLL,UPWIND," << hll_upwind << "\n"
       << "HLLC,UPWIND," << hllc_upwind << "\n"
       << "HLLC,MUSCL," << hllc_muscl << "\n"
       << "HLLC,QUICKEST_ULTIMATE," << hllc_quick << "\n";

    EXPECT_LT(hllc_muscl, hllc_upwind) << "MUSCL no sharper than upwind";
    EXPECT_LT(hllc_quick, hllc_upwind) << "QUICKEST no sharper than upwind";
    EXPECT_LE(hllc_upwind, hll_upwind) << "HLLC smeared more than HLL";
}

TEST(FvNetwork, ImplicitDispersionRemovesTheDeltaXSquaredStepRestriction) {
    // §6.11(f): with D_L large enough that an EXPLICIT parabolic term would
    // demand dt ≤ Δx²/(2·D_L) ≈ 0.02 s — far below the CFL step — the implicit
    // solve must stay stable, monotone and conservative at the CFL step.
    const int n = 200;
    const double dx = 4.0;
    Channel ch = makeTransportChannel(n, dx, 1);
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ch.state.cell_a[ui] = 10.0 * 5.0;
        ch.state.cell_phi[ui] = (i == n / 2) ? 100.0 : 0.0;
    }

    FvOptions o = defaultOptions();
    o.dispersion = 400.0;
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double m0 = soluteMass(ch, 0);

    FvStepForcing f;
    for (double t = 0.0; t < 200.0; t += 10.0)
        s.advance(t, t + 10.0, f);

    for (int i = 0; i < n; ++i) {
        const double p = ch.state.cell_phi[static_cast<std::size_t>(i)];
        EXPECT_TRUE(std::isfinite(p));
        EXPECT_GE(p, -1.0e-9);
        EXPECT_LE(p, 100.0 + 1.0e-9);
    }
    EXPECT_NEAR(soluteMass(ch, 0), m0, 1.0e-6 * m0);
    // And it actually spread — otherwise the gate is vacuous.
    EXPECT_LT(ch.state.cell_phi[static_cast<std::size_t>(n / 2)], 50.0);
}

// ===========================================================================
// §7B.1 — semi-implicit node coupling
// ===========================================================================

namespace {
// Give a node a prismatic storage table so it runs the integrated bucket
// path: plain junctions are algebraic interfaces (node_alg_ excludes any
// node with a storage table), so the semi-implicit relaxation and the
// options that act on it now live on storage nodes alone.
/**
 * @brief Append a linear volume table and attach it to a channel node.
 *
 * Stores current table offset, dmax and kNodeVolSamples values spanning0..area*dmax ft3. The new
 * offset must fit int and sample count exceeds1. Does not set node kind/head/current volume or
 * validate inputs; assigning a storage table excludes the plain algebraic-junction path in intended
 * solver initialization.
 *
 * @param[in,out] ch Channel with allocated per-node volume offset/depth metadata; table storage
 *     grows.
 * @param[in] node Valid nonnegative node index in node_vol_off/node_vol_dmax, unchecked here.
 * @param[in] area Positive intended constant storage area in ft2.
 * @param[in] dmax Positive intended maximum storage depth in feet.
 */
void attachPrismaticStorage(Channel& ch, int node, double area, double dmax) {
    const auto un = static_cast<std::size_t>(node);
    ch.mesh.node_vol_off[un] = static_cast<int>(ch.mesh.node_vol_tbl.size());
    ch.mesh.node_vol_dmax[un] = dmax;
    for (int i = 0; i < kNodeVolSamples; ++i)
        ch.mesh.node_vol_tbl.push_back(area * dmax * static_cast<double>(i) /
                                       static_cast<double>(kNodeVolSamples - 1));
}
} // namespace

// Conservation is the property that must survive, and the mechanism is
// specific: the correction is written into the SHARED face-flux array, so the
// node and the cell see the same number. Damping the node head directly would
// imply a volume change the incident cells never saw — stability bought with
// the one property this solver exists to provide.
TEST(FvNetwork, SemiImplicitCouplingConservesMassExactly) {
    Channel ch = makeNodedChannel(circular(3.0), 40, 25.0, [](double) { return 0.0; }, 0.013);
    attachPrismaticStorage(ch, 0, 12.566, 8.0); // bucket path under test
    attachPrismaticStorage(ch, 1, 12.566, 8.0);
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 1.2);
    ch.state.node_head[0] = 1.2;
    ch.state.node_head[1] = 1.2;

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);

    // Closed system: no lateral inflow, no prescribed stage. Everything the
    // conduits and the two nodes hold must still be there at the end.
    std::vector<double> lateral(2, 0.0);
    std::vector<double> fixed(2, std::numeric_limits<double>::quiet_NaN());
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    auto total = [&] {
        double v = totalVolume(ch);
        for (int n = 0; n < 2; ++n)
            v += ch.state.node_volume[static_cast<std::size_t>(n)];
        return v;
    };
    s.advance(0.0, 5.0, f); // seeds the node ledger from the heads
    const double v0 = total();
    for (double t = 5.0; t < 600.0; t += 5.0)
        s.advance(t, t + 5.0, f);
    EXPECT_NEAR(total(), v0, 1.0e-10 * v0) << "the semi-implicit correction moved water";
    s.finalize();
}

// The manhole sets the substep no further than global stepping lets it. Before
// the coupling knob was retired this compared EXPLICIT against SEMI_IMPLICIT on
// this fixture and recorded 2750 vs 2453 substeps (1.12x; the pre-removal
// evidence record, openswmm.gui/test_artifacts/eastboston_fv_node_options/
// EVIDENCE.md). Re-measured on 2026-12-20, when local stepping stopped
// dropping the node's limit on the global substeps that end each routing step,
// the 2453 turned out to be those substeps stepping past it: global stepping
// (FV_LTS NO) takes 2750 here and local stepping 2749. A macro cycle counts
// 2^(K-1) substeps of dt0, and dt0 carries the node's accuracy bound by design
// (assignTiers), so local stepping cannot count fewer than global stepping
// takes; the node's tier saves conduit cell updates, not substeps. A
// regression that tightens the node's limit past global stepping's walks the
// count above 2750 and trips it.
TEST(FvNetwork, NodeDoesNotOwnTheSubstep) {
    Channel ch = makeNodedChannel(
        circular(3.0), 40, 25.0, [](double x) { return 0.002 * (1000.0 - x); }, 0.013);
    attachPrismaticStorage(ch, 0, 12.566, 8.0); // bucket path under test
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 0.8);
    ch.state.node_head[0] = ch.mesh.node_invert[0] + 0.8;
    ch.state.node_head[1] = ch.mesh.node_invert[1] + 0.8;

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    std::vector<double> lateral = {12.0, 0.0};
    std::vector<double> fixed = {std::numeric_limits<double>::quiet_NaN(),
                                 ch.mesh.node_invert[1] + 0.8};
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;
    long n = 0;
    for (double t = 0.0; t < 600.0; t += 5.0) {
        s.advance(t, t + 5.0, f);
        n += s.last_num_steps();
    }
    s.finalize();
    std::printf("[fv-node] substeps %ld (global stepping 2750, local 2749 on 2026-12-20)\n", n);
    EXPECT_LE(n, 2750L) << "the node sets the substep beyond global stepping";
}

// ===========================================================================
// Algebraic junctions — the junction as an interface, not a bucket
// ===========================================================================

// The interface must agree with an integrated bucket on the settled flow: at
// equilibrium the algebraic balance and a storage node's integrated volume
// describe the same physics, and disagreement would mean the interface
// treatment changes the answer rather than the cost of reaching it.
TEST(FvNetwork, AlgebraicJunctionAgreesWithABucketNodeOnTheSteadyState) {
    auto settle = [](bool bucket_node) {
        Channel ch = makeNodedChannel(
            circular(3.0), 40, 25.0, [](double x) { return 0.002 * (1000.0 - x); }, 0.013);
        if (bucket_node)
            attachPrismaticStorage(ch, 0, 12.566, 8.0);
        for (int i = 0; i < ch.n; ++i)
            ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 0.8);
        ch.state.node_head[0] = ch.mesh.node_invert[0] + 0.8;
        ch.state.node_head[1] = ch.mesh.node_invert[1] + 0.8;

        FvOptions o = defaultOptions();
        runNoded(ch, o, 3000.0, 5.0, /*q_in=*/12.0,
                 /*stage_dn=*/ch.mesh.node_invert[1] + 0.8);
        return ch.state.cell_q;
    };

    const std::vector<double> bucket = settle(true);
    const std::vector<double> alg = settle(false);
    ASSERT_EQ(bucket.size(), alg.size());
    for (std::size_t i = 5; i + 5 < bucket.size(); ++i)
        EXPECT_NEAR(alg[i], bucket[i], 0.02 * 12.0) << "steady discharge differs at cell " << i;
}

// A wet channel at rest between two algebraic junctions must STAY at rest —
// the residual short-circuit exists so a bracketing probe cannot disturb the
// balance by the solve tolerance — and a closed system must hold its water.
TEST(FvNetwork, AlgebraicJunctionKeepsAClosedLakeAtRest) {
    Channel ch = makeNodedChannel(circular(3.0), 40, 25.0, [](double) { return 0.0; }, 0.013);
    ch.mesh.node_kind[1] = kNodeJunction; // both ends algebraic-eligible
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 1.2);
    ch.state.node_head[0] = 1.2;
    ch.state.node_head[1] = 1.2;

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);

    std::vector<double> lateral(2, 0.0);
    std::vector<double> fixed(2, std::numeric_limits<double>::quiet_NaN());
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    const double v0 = totalVolume(ch);
    for (double t = 0.0; t < 600.0; t += 5.0)
        s.advance(t, t + 5.0, f);
    EXPECT_NEAR(totalVolume(ch), v0, 1.0e-10 * v0)
        << "the algebraic junction moved water in a closed system at rest";
    EXPECT_NEAR(ch.state.node_head[0], 1.2, 1.0e-9) << "upstream head drifted at rest";
    EXPECT_NEAR(ch.state.node_head[1], 1.2, 1.0e-9) << "downstream head drifted at rest";
    for (int i = 0; i < ch.n; ++i)
        EXPECT_NEAR(ch.state.cell_q[static_cast<std::size_t>(i)], 0.0, 1.0e-9)
            << "spurious discharge at cell " << i;
    s.finalize();
}

// The point of the treatment: the junction no longer sets the substep. A
// bucket node's bound CFL·(A_s/T)/(|u|+c) is ~6× below the cell CFL on this
// fixture; the algebraic run must step on the cells alone.
TEST(FvNetwork, AlgebraicJunctionRemovesTheNodeStepLimit) {
    auto substeps = [](bool bucket_node) {
        Channel ch = makeNodedChannel(
            circular(3.0), 40, 25.0, [](double x) { return 0.002 * (1000.0 - x); }, 0.013);
        if (bucket_node)
            attachPrismaticStorage(ch, 0, 12.566, 8.0);
        for (int i = 0; i < ch.n; ++i)
            ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 0.8);
        ch.state.node_head[0] = ch.mesh.node_invert[0] + 0.8;
        ch.state.node_head[1] = ch.mesh.node_invert[1] + 0.8;

        FvOptions o = defaultOptions();
        ExplicitFvSolver s;
        s.initialize(ch.mesh, ch.state, o);
        std::vector<double> lateral = {12.0, 0.0};
        std::vector<double> fixed = {std::numeric_limits<double>::quiet_NaN(),
                                     ch.mesh.node_invert[1] + 0.8};
        FvStepForcing f;
        f.node_lateral = lateral.data();
        f.node_fixed_head = fixed.data();
        f.n_nodes = 2;
        long n = 0;
        for (double t = 0.0; t < 600.0; t += 5.0) {
            s.advance(t, t + 5.0, f);
            n += s.last_num_steps();
        }
        s.finalize();
        return n;
    };

    const long bucket = substeps(true);
    const long alg = substeps(false);
    std::printf("[fv-alg] substeps bucket %ld vs algebraic %ld (%.2fx)\n", bucket, alg,
                static_cast<double>(bucket) / static_cast<double>(std::max(1L, alg)));
    EXPECT_LT(alg, bucket) << "the junction still sets the substep";
}

// Flooding with a closed ledger: a sealed algebraic junction overdriven past
// its rim clamps at y_max and books EXACTLY the surplus into flood_vol_ — the
// water that entered must equal the water in the channel plus the water
// reported flooded, to the carry tolerance.
TEST(FvNetwork, AlgebraicJunctionFloodLedgerCloses) {
    Channel ch = makeNodedChannel(circular(3.0), 40, 25.0, [](double) { return 0.0; }, 0.013);
    ch.mesh.node_full_depth[0] = 4.0;      // sealed rim just above the crown
    ch.mesh.node_sur_depth.assign(2, 0.0); // fixture leaves this unsized
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], 0.5);
    ch.state.node_head[0] = 0.5;
    ch.state.node_head[1] = 0.5;

    FvOptions o = defaultOptions();
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);

    const double q_in = 400.0; // far beyond the pipe's capacity
    std::vector<double> lateral = {q_in, 0.0};
    std::vector<double> fixed = {std::numeric_limits<double>::quiet_NaN(), 0.5};
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    const double v0 = totalVolume(ch);
    const double t_end = 300.0;
    double outflow = 0.0, flooded = 0.0;
    for (double t = 0.0; t < t_end; t += 5.0) {
        s.advance(t, t + 5.0, f);
        // Per-advance ledgers: water leaving through the fixed-stage
        // downstream node, and water flooded at the sealed upstream rim.
        outflow += s.node_inflow_volume()[1] - s.node_outflow_volume()[1];
        flooded += s.node_flood_volume()[0];
    }
    const double in_total = q_in * t_end;
    const double held = totalVolume(ch) - v0;
    EXPECT_GT(flooded, 0.0) << "the fixture never flooded";
    EXPECT_NEAR(held + flooded + outflow, in_total, 1.0e-6 * in_total)
        << "flood ledger does not close: held " << held << " flooded " << flooded << " out "
        << outflow << " vs in " << in_total;
    s.finalize();
}

// Dry-boundary activation and the numerical support of compacted sweeps.
TEST(FvNetwork, DryStoragePortsRemainConservativeUnderCompaction) {
    for (bool reversed : {false, true})
        for (int mode : {0, 1, 2}) {
            const auto integration = mode == 1 ? TimeIntegration::RK2 : TimeIntegration::EULER;
            SCOPED_TRACE(std::string(reversed ? "reverse" : "forward") + (mode == 1   ? " RK2"
                                                                          : mode == 2 ? " LTS"
                                                                                      : " Euler"));
            auto make = [&] {
                auto ch =
                    makeNodedChannel(rectOpen(1., 10.), 256, 1., [](double) { return 0.; }, 0.);
                ch.mesh.node_kind = {kNodeStorage, kNodeStorage};
                ch.mesh.node_area = {10., 10.};
                // A remote wet patch supplies a finite CFL step while both
                // storage ports and their receiving cells start exactly dry.
                ch.state.cell_a[128] = .1;
                return ch;
            };
            auto plain = make(), packed = make();
            FvOptions options = defaultOptions();
            options.time_integration = integration;
            options.lts = mode == 2;
            options.lts_max_tiers = 3;
            ExplicitFvSolver full, compact;
            full.initialize(plain.mesh, plain.state, options);
            options.compaction = true;
            compact.initialize(packed.mesh, packed.state, options);
            double lateral[2] = {reversed ? 0. : 1., reversed ? 1. : 0.};
            FvStepForcing forcing;
            forcing.node_lateral = lateral;
            forcing.n_nodes = 2;
            for (double start : {0., 2., 4.}) {
                const double end = start + 2.;
                ASSERT_EQ(full.advance(start, end, forcing), end);
                ASSERT_EQ(compact.advance(start, end, forcing), end);
                auto inventory = [](const Channel& c) {
                    double v = totalVolume(c);
                    for (double x : c.state.node_volume)
                        v += x;
                    return v;
                };
                EXPECT_NEAR(inventory(plain), .1 + end, 1.e-10);
                EXPECT_NEAR(inventory(packed), .1 + end, 1.e-10);
                EXPECT_EQ(packed.state.cell_a, plain.state.cell_a);
                EXPECT_EQ(packed.state.cell_q, plain.state.cell_q);
                EXPECT_EQ(packed.state.node_volume, plain.state.node_volume);
            }
            EXPECT_GT(packed.state.cell_a[reversed ? 255 : 0], 0.);
            EXPECT_LT(compact.run_stats().active_frac_max, .9);
            if (mode == 2)
                EXPECT_GT(compact.run_stats().n_macro_cycles, 0);
        }
}

// A dry ordinary junction fed by a lateral inflow. Its ports were seeded only
// once the head stood above the invert, so between rebuilds the node solve had
// no live face to send the inflow into and the compacted run diverged from the
// full sweep (#226: a dry culvert fed 120 cfs flooded its inlet). Conduits used
// to start on a 1e-4 ft film, which kept every such port active.
TEST(FvNetwork, FedDryJunctionPortsMatchTheFullSweepUnderCompaction) {
    for (int mode : {0, 1, 2}) {
        SCOPED_TRACE(mode == 1 ? "RK2" : mode == 2 ? "LTS" : "Euler");
        auto make = [] {
            auto ch = makeNodedChannel(rectOpen(1., 10.), 256, 1., [](double) { return 0.; }, 0.);
            // A remote wet patch supplies a finite CFL step while the fed
            // junction and its receiving cells start exactly dry.
            ch.state.cell_a[128] = .1;
            return ch;
        };
        auto plain = make(), packed = make();
        FvOptions options = defaultOptions();
        options.time_integration = mode == 1 ? TimeIntegration::RK2 : TimeIntegration::EULER;
        options.lts = mode == 2;
        options.lts_max_tiers = 3;
        ExplicitFvSolver full, compact;
        full.initialize(plain.mesh, plain.state, options);
        options.compaction = true;
        compact.initialize(packed.mesh, packed.state, options);
        double lateral[2] = {1., 0.};
        FvStepForcing forcing;
        forcing.node_lateral = lateral;
        forcing.n_nodes = 2;
        for (double start : {0., 2., 4.}) {
            ASSERT_EQ(full.advance(start, start + 2., forcing), start + 2.);
            ASSERT_EQ(compact.advance(start, start + 2., forcing), start + 2.);
            EXPECT_EQ(packed.state.cell_a, plain.state.cell_a);
            EXPECT_EQ(packed.state.cell_q, plain.state.cell_q);
            EXPECT_EQ(packed.state.node_volume, plain.state.node_volume);
            EXPECT_EQ(compact.node_flood_volume()[0], full.node_flood_volume()[0]);
        }
        EXPECT_GT(packed.state.cell_a[0], 0.);
        EXPECT_LT(compact.run_stats().active_frac_max, .9);
    }
}

// A run-time section change between routing steps reads no forcing. The
// Router's forcing is a local of its step, so once advance() has returned the
// solver's pointer to it dangles; refreshConduitGeometry rebuilt the active
// lists, reading the junction's lateral inflow through that pointer, though
// every advance rebuilds them from its own forcing. Here the forcing points at
// unmapped memory while the section changes, as a dead one may: a read faults.
TEST(FvNetwork, SectionChangeBetweenStepsReadsNoForcing) {
    auto ch = makeNodedChannel(rectOpen(1., 10.), 256, 1., [](double) { return 0.; }, 0.);
    ch.state.cell_a[128] = .1;
    FvOptions options = defaultOptions();
    options.compaction = true;
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, options);
    double lateral[2] = {1., 0.};
    FvStepForcing forcing;
    forcing.node_lateral = lateral;
    forcing.n_nodes = 2;
    ASSERT_EQ(s.advance(0., 2., forcing), 2.);

    forcing.node_lateral = reinterpret_cast<const double*>(std::uintptr_t{8});
    FvGeometry wider{};
    buildGeometry(rectOpen(1.5, 10.), true, 100., wider);
    wider.barrels = 1;
    s.refreshConduitGeometry(0, wider, 2., GeomChangePolicy::CONSERVE_VOLUME);

    forcing.node_lateral = lateral;
    ASSERT_EQ(s.advance(2., 4., forcing), 4.);
    EXPECT_GT(ch.state.cell_a[0], 0.);
}

// Isolate the two-stage support requirement without any storage or source.
TEST(FvNetwork, Rk2DryFrontCompactionMatchesFullSweep) {
    auto make = [] {
        auto ch = makeWalledChannel(rectOpen(1., 10.), 256, 1., [](double) { return 0.; }, 0.);
        ch.state.cell_a[128] = .1;
        return ch;
    };
    auto plain = make(), packed = make();
    FvOptions options = defaultOptions();
    options.time_integration = TimeIntegration::RK2;
    options.lts = false;
    ExplicitFvSolver full, compact;
    full.initialize(plain.mesh, plain.state, options);
    options.compaction = true;
    compact.initialize(packed.mesh, packed.state, options);
    FvStepForcing forcing;
    for (double start : {0., 2., 4.}) {
        ASSERT_EQ(full.advance(start, start + 2., forcing), start + 2.);
        ASSERT_EQ(compact.advance(start, start + 2., forcing), start + 2.);
        EXPECT_NEAR(totalVolume(packed), .1, 1.e-12);
        EXPECT_EQ(packed.state.cell_a, plain.state.cell_a);
        EXPECT_EQ(packed.state.cell_q, plain.state.cell_q);
    }
    EXPECT_LT(compact.run_stats().active_frac_max, .9);
}

TEST(FvNetwork, CompactionHaloCrossesMultiwayJunctions) {
    for (int degree : {2, 3, 8})
        for (bool reverse : {false, true}) {
            SCOPED_TRACE(std::to_string(degree) + (reverse ? " reversed" : " forward"));
            auto make = [&] {
                constexpr int count = 64;
                auto ch = makeNodedChannel(
                    rectOpen(1., 10.), degree * count, 1., [](double) { return 0.; }, 0.);
                auto& m = ch.mesh;
                // Split the straight fixture into separate walled arms. All
                // selected arm ends meet a single zero-storage junction.
                m.node_invert = {0.};
                m.node_full_depth = {1.e6};
                m.node_ponded_area = {0.};
                m.node_kind = {kNodeJunction};
                m.node_area = {openswmm::constants::MIN_SURFAREA};
                m.node_vol_off = {-1};
                m.node_vol_dmax = {0.};
                m.node_vol_atop = {0.};
                m.node_face_ptr = {0, degree};
                m.node_face_idx.clear();
                m.node_face_sign.clear();
                m.node_face_zb.assign(degree, 0.);
                m.chain_ptr = {0};
                m.face_node[0] = -1;
                m.face_node[ch.n] = -1;
                for (int arm = 0; arm < degree; ++arm) {
                    const int first = arm * count, end = first + count;
                    int start_face = 0;
                    if (arm > 0) {
                        m.face_cr[first] = -1;
                        m.face_dx[first] = .5;
                        start_face = m.n_faces();
                        m.face_cl.push_back(-1);
                        m.face_cr.push_back(first);
                        m.face_node.push_back(-1);
                        m.face_zb.push_back(0.);
                        m.face_dx.push_back(.5);
                        m.face_dir_l.push_back(1);
                        m.face_dir_r.push_back(1);
                        m.face_virtual.push_back(0);
                        m.face_vj_node.push_back(-1);
                        m.cell_face0[first] = start_face;
                    }
                    // Alternating orientations exercise both node-face signs.
                    const bool backwards = reverse && arm % 2 == 0;
                    const int port = backwards ? end : start_face;
                    m.face_node[port] = 0;
                    m.node_face_idx.push_back(port);
                    m.node_face_sign.push_back(backwards ? 1. : -1.);
                    m.chain_ptr.push_back(end);
                    for (int c = first; c < end; ++c) {
                        m.cell_chain[c] = arm;
                        m.cell_chain_pos[c] = c - first;
                    }
                }
                ch.state.resize(ch.n, 1, 0);
                ch.state.node_head[0] = 0.;
                ch.state.cell_a[reverse ? count - 3 : 2] = .1;
                return ch;
            };
            auto plain = make(), packed = make();
            FvOptions options = defaultOptions();
            options.time_integration = TimeIntegration::RK2;
            options.lts = false;
            ExplicitFvSolver full, compact;
            full.initialize(plain.mesh, plain.state, options);
            options.compaction = true;
            compact.initialize(packed.mesh, packed.state, options);
            FvStepForcing forcing;
            forcing.n_nodes = 1;
            ASSERT_EQ(full.advance(0., 2., forcing), 2.);
            ASSERT_EQ(compact.advance(0., 2., forcing), 2.);
            EXPECT_EQ(packed.state.cell_a, plain.state.cell_a);
            EXPECT_EQ(packed.state.cell_q, plain.state.cell_q);
            EXPECT_EQ(compact.node_continuity_carry(), full.node_continuity_carry());
            EXPECT_NEAR(totalVolume(packed) + compact.node_continuity_carry()[0], .1, 1.e-10);
            EXPECT_LT(compact.run_stats().active_frac_max, .9);
            EXPECT_GT(packed.state.cell_a[64], 0.);
        }
}

TEST(FvNetwork, Rk2AveragesScalarInventoryAcrossChangingSlotVolumes) {
    // Scalar inventory is A*phi. Averaging concentrations directly loses
    // inventory when the two RK stages have different cell water areas.
    for (auto riemann : {RiemannSolver::HLL, RiemannSolver::HLLC}) {
        constexpr int n = 60;
        auto ch = makeWalledChannel(circular(9.0), n, 2.0, [](double) { return 0.0; }, 0.0, 25.0);
        ch.state.resize(n, 0, 3);
        for (int i = 0; i < n; ++i) {
            ch.state.cell_a[i] = k::areaOfDepth(ch.mesh.geom[0], 8.95 + 0.15 * std::sin(0.2 * i));
            ch.state.cell_q[i] = 10.0 * std::sin(0.3 * i);
            ch.state.cell_phi[i] = 7.25;
            ch.state.cell_phi[n + i] = i < n / 2 ? 20.0 : 2.0;
            ch.state.cell_phi[2 * n + i] = 3.0 + 0.01 * i;
        }
        auto inventory = [&](int species) {
            double mass = 0.0;
            for (int i = 0; i < n; ++i)
                mass +=
                    ch.state.cell_a[i] * ch.mesh.cell_dx[i] * ch.state.cell_phi[species * n + i];
            return mass;
        };
        const double initial[] = {inventory(0), inventory(1), inventory(2)};
        FvOptions options;
        options.order = 1;
        options.cfl = 0.1875;
        options.slot_celerity = 25.0;
        options.lts = false;
        options.riemann = riemann;
        options.time_integration = TimeIntegration::RK2;
        ExplicitFvSolver solver;
        solver.initialize(ch.mesh, ch.state, options);
        FvStepForcing forcing;
        for (double t = 0.0; t < 5.0; t += 0.25)
            ASSERT_NEAR(solver.advance(t, t + 0.25, forcing), t + 0.25, 1e-10);
        for (int species = 0; species < 3; ++species)
            EXPECT_NEAR(inventory(species), initial[species], 1e-10 * initial[species])
                << "riemann=" << static_cast<int>(riemann) << " species=" << species;
        for (int i = 0; i < n; ++i)
            EXPECT_NEAR(ch.state.cell_phi[i], 7.25, 1e-10);
    }
}
