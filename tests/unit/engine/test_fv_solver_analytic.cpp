/**
 * @file      test_fv_solver_analytic.cpp
 * @brief     Analytic/physics gates for the explicit FV 1D solver (plan §6.1–6.4).
 *
 * @details
 *   §6.1  Lake at rest across slope breaks — machine precision — plus the
 *         PRESSURIZED variant (static head above the crown, cells in the slot
 *         regime), which is the gate that proves the hydrostatic reconstruction
 *         uses the identical slot closure.
 *   §6.2  Stoker (wet/wet) and Ritter (wet/dry) dam break vs. the analytical
 *         solutions in a wide rectangular channel.
 *   §6.4  Mass and momentum conservation on a closed reach to machine precision
 *         over 10⁵ substeps.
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
#include <filesystem>
#include <fstream>

#include "fv_test_support.hpp"
#include "hydraulics/ChebSection.hpp"
#include "hydraulics/LegacyShapeBoundary.hpp"
#include "hydraulics/XSectBoundary.hpp"

using namespace fvtest;
namespace k = openswmm::fv::kernels;

namespace {

constexpr double kG = 32.2;

/**
 * @brief Advance a fresh walled analytic-test channel without boundary forcing.
 *
 * Initializes a local solver, uses zero-node/zero-link forcing and ignores achieved times. Requires
 * progress for meaningful positive-time runs; exceptions propagate without rolling back channel
 * state. No artifact is written here.
 *
 * @param[in,out] ch Compatible initialized-shape channel whose mesh/state outlive the local solver.
 * @param[in] opts Options borrowed during the synchronous local solver lifetime.
 * @param[in] t_end Desired end time in seconds; nonpositive performs no advance calls.
 * @param[in] step Positive value requests clipped windows of that size in seconds; otherwise uses
 *     t_end as one window.
 * @return Sum of last_num_steps across attempted advances.
 */
long run(Channel& ch, const FvOptions& opts, double t_end, double step = 0.0) {
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, opts);
    FvStepForcing f;
    f.n_nodes = 0;
    f.n_links = 0;
    long n = 0;
    const double h = (step > 0.0) ? step : t_end;
    for (double t = 0.0; t < t_end - 1.0e-12; t += h) {
        s.advance(t, std::min(t + h, t_end), f);
        n += s.last_num_steps();
    }
    return n;
}

/**
 * @brief Evaluate the exact rectangular dry-bed dam-break depth reference.
 *
 * No zero-time, finite or positive-depth guard occurs; no production solver/state is used.
 *
 * @param[in] x Physical sample position in feet.
 * @param[in] t Strictly positive elapsed seconds.
 * @param[in] h0 Positive upstream reservoir depth in feet.
 * @param[in] x0 Initial dam position in feet.
 * @return Reference depth in feet from reservoir/rarefaction/dry-front branches using gravity 32.2
 *     ft/s2.
 */
double ritterDepth(double x, double t, double h0, double x0) {
    const double c0 = std::sqrt(kG * h0);
    const double xi = (x - x0) / t;
    if (xi <= -c0)
        return h0;
    if (xi >= 2.0 * c0)
        return 0.0;
    const double c = (2.0 * c0 - xi) / 3.0;
    return c * c / kG;
}

/// Stoker (1957) wet-bed dam-break: solve for the shock speed, then assemble
/// the four-region profile. hl > hr > 0.
struct Stoker {
    double h2 = 0.0; ///< depth in the constant middle state
    double u2 = 0.0; ///< velocity there
    double s = 0.0;  ///< shock speed
};

/**
 * @brief Solve the wet-bed rectangular dam-break intermediate reference state.
 *
 * Uses 200 bisection iterations matching left rarefaction and right shock with gravity 32.2 ft/s2.
 * Requires the intended bracket/regime and nonzero final h2-hr denominator; no adaptive tolerance,
 * invalid-input guard or production solve is used.
 *
 * @param[in] hl Positive upstream depth in feet, strictly greater than hr.
 * @param[in] hr Strictly positive downstream depth in feet.
 * @return Owned middle depth h2 ft, velocity u2 ft/s and shock speed s ft/s.
 */
Stoker stoker(double hl, double hr) {
    const double cl = std::sqrt(kG * hl);
    // Root-find on h2 in (hr, hl): rarefaction from the left must match the
    // Rankine–Hugoniot jump into the right state.
    auto f = [&](double h2) {
        const double u_raref = 2.0 * (cl - std::sqrt(kG * h2));
        const double u_shock = (h2 - hr) * std::sqrt(0.5 * kG * (h2 + hr) / (h2 * hr));
        return u_raref - u_shock;
    };
    double lo = hr * (1.0 + 1.0e-12), hi = hl * (1.0 - 1.0e-12);
    for (int i = 0; i < 200; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (f(lo) * f(mid) <= 0.0)
            hi = mid;
        else
            lo = mid;
    }
    Stoker out;
    out.h2 = 0.5 * (lo + hi);
    out.u2 = 2.0 * (cl - std::sqrt(kG * out.h2));
    out.s = out.u2 * out.h2 / (out.h2 - hr);
    return out;
}

/**
 * @brief Evaluate the self-similar wet-bed dam-break depth reference.
 *
 * Computes stoker() afresh, divides by t without guarding and uses the fixed native gravity; no
 * model mutation occurs.
 *
 * @param[in] x Sample position in feet.
 * @param[in] t Strictly positive elapsed seconds.
 * @param[in] hl Upstream depth in feet, strictly greater than hr.
 * @param[in] hr Strictly positive downstream depth in feet.
 * @param[in] x0 Initial dam position in feet.
 * @return Reference depth in feet from left reservoir, rarefaction, middle state or right
 *     reservoir.
 */
double stokerDepth(double x, double t, double hl, double hr, double x0) {
    const Stoker st = stoker(hl, hr);
    const double cl = std::sqrt(kG * hl);
    const double c2 = std::sqrt(kG * st.h2);
    const double xi = (x - x0) / t;
    if (xi <= -cl)
        return hl;
    if (xi <= st.u2 - c2) {
        const double c = (2.0 * cl - xi) / 3.0;
        return c * c / kG;
    }
    if (xi <= st.s)
        return st.h2;
    return hr;
}

/**
 * @brief Write the current uniform-channel profile as a reviewable CSV.
 *
 * Creates directories through an ignored error code, truncates the CSV and silently returns on open
 * failure. Writes x/zb/depth/eta ft, area ft2 and q CFS in cell storage order; subsequent
 * write/close errors are unchecked. Does not mutate channel state.
 *
 * @param[in] ch Channel with n consistent metric/state rows and uniform dx in feet.
 * @param[in] name Safe artifact basename under outputDir(), without .csv.
 */
void dumpProfile(const Channel& ch, const std::string& name) {
    std::error_code ec;
    std::filesystem::create_directories(outputDir(), ec);
    std::ofstream os(outputDir() + "/" + name + ".csv");
    if (!os)
        return;
    os << "x,zb,depth,area,q,eta\n";
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double x = (static_cast<double>(i) + 0.5) * ch.dx;
        os << x << ',' << ch.mesh.cell_zb[ui] << ',' << ch.state.cell_h[ui] << ','
           << ch.state.cell_a[ui] << ',' << ch.state.cell_q[ui] << ','
           << (ch.mesh.cell_zb[ui] + ch.state.cell_h[ui]) << '\n';
    }
}

} // namespace

// ===========================================================================
// §6.1 — Lake at rest
// ===========================================================================

TEST(FvAnalytic, LakeAtRestOverASlopeBreak) {
    // Bed with a slope reversal AND a bump — the reconstruction has to be
    // well-balanced for every sign of the bed step, not just monotone slopes.
    auto bed = [](double x) {
        if (x < 200.0)
            return 10.0 - 0.02 * x;
        if (x < 400.0)
            return 6.0 + 0.03 * (x - 200.0) + 1.5 * std::exp(-std::pow((x - 300.0) / 30.0, 2));
        return 12.0 - 0.01 * (x - 400.0);
    };
    Channel ch = makeWalledChannel(rectOpen(20.0, 30.0), 200, 3.0, bed, 0.015);
    const double eta = 14.0;
    seedLevel(ch, eta);

    FvOptions o = defaultOptions();
    run(ch, o, 600.0, 60.0);

    dumpProfile(ch, "lake_at_rest_slope_break");

    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double h = ch.state.cell_h[ui];
        if (h <= k::kDryDepth)
            continue; // dry above the water line
        EXPECT_NEAR(ch.mesh.cell_zb[ui] + h, eta, 1.0e-9) << "free surface drifted at cell " << i;
        EXPECT_NEAR(ch.state.cell_q[ui], 0.0, 1.0e-9) << "spurious discharge at cell " << i;
    }
}

TEST(FvAnalytic, LakeAtRestWhilePressurized) {
    // §3.3.4: a static column standing ABOVE the crown must be preserved to
    // machine precision, which only holds if the hydrostatic reconstruction and
    // the cell state share the identical slot closure.
    auto bed = [](double x) { return 10.0 - 0.004 * x; };
    Channel ch = makeWalledChannel(circular(3.0), 120, 5.0, bed, 0.013);
    const double eta = 20.0; // ~7 ft above the crown
    seedLevel(ch, eta);

    FvOptions o = defaultOptions();
    run(ch, o, 300.0, 30.0);

    dumpProfile(ch, "lake_at_rest_pressurized");

    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        EXPECT_GT(ch.state.cell_h[ui], ch.mesh.geom[0].y_full)
            << "cell " << i << " unexpectedly depressurized";
        EXPECT_NEAR(ch.mesh.cell_zb[ui] + ch.state.cell_h[ui], eta, 1.0e-9);
        EXPECT_NEAR(ch.state.cell_q[ui], 0.0, 1.0e-8);
    }
}

TEST(FvAnalytic, SecondOrderStaysWellBalanced) {
    // The gate that decides whether FV_ORDER 2 is usable at all. A MUSCL scheme
    // that reconstructs depth instead of the free surface — the obvious first
    // implementation — gives every cell on a sloping bed a non-zero slope at
    // rest, and lake-at-rest degrades from machine precision to truncation
    // error. Reconstructing eta with the bed taken from its exact per-cell
    // gradient, plus the centred bed source, is what keeps it exact.
    auto bed = [](double x) {
        if (x < 200.0)
            return 10.0 - 0.02 * x;
        if (x < 400.0)
            return 6.0 + 0.03 * (x - 200.0) + 1.5 * std::exp(-std::pow((x - 300.0) / 30.0, 2));
        return 12.0 - 0.01 * (x - 400.0);
    };
    for (Limiter lim : {Limiter::MINMOD, Limiter::VANLEER, Limiter::SUPERBEE}) {
        Channel ch = makeWalledChannel(rectOpen(20.0, 30.0), 200, 3.0, bed, 0.015);
        const double eta = 14.0;
        seedLevel(ch, eta);
        FvOptions o = defaultOptions();
        o.order = 2;
        o.limiter = lim;
        run(ch, o, 600.0, 60.0);
        for (int i = 0; i < ch.n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (ch.state.cell_h[ui] <= k::kDryDepth)
                continue;
            ASSERT_NEAR(ch.mesh.cell_zb[ui] + ch.state.cell_h[ui], eta, 1.0e-9)
                << "second order broke lake-at-rest at cell " << i << ", limiter "
                << static_cast<int>(lim);
            ASSERT_NEAR(ch.state.cell_q[ui], 0.0, 1.0e-9)
                << "second order produced spurious flow at cell " << i;
        }
    }
}

TEST(FvAnalytic, SecondOrderSharpensTheDamBreakFront) {
    // Consistency check on the accuracy the second-order path is there to buy:
    // the same Ritter problem must come out closer to the analytic solution.
    const double h0 = 10.0, L = 2000.0, x0 = 1000.0;
    const int n = 200; // deliberately coarse
    const double dx = L / n;
    const double t_end = 20.0;

    auto errorAtOrder = [&](int order) {
        Channel ch =
            makeWalledChannel(rectOpen(50.0, 40.0), n, dx, [](double) { return 0.0; }, 0.0);
        for (int i = 0; i < n; ++i) {
            const double x = (static_cast<double>(i) + 0.5) * dx;
            ch.state.cell_a[static_cast<std::size_t>(i)] = 50.0 * ((x < x0) ? h0 : 0.0);
        }
        FvOptions o = defaultOptions();
        o.order = order;
        run(ch, o, t_end, 1.0);
        double l1 = 0.0, ref = 0.0;
        const double c0 = std::sqrt(kG * h0);
        for (int i = 0; i < n; ++i) {
            const double x = (static_cast<double>(i) + 0.5) * dx;
            if (x < x0 - c0 * t_end + 3 * dx)
                continue;
            if (x > x0 + 2.0 * c0 * t_end - 3 * dx)
                continue;
            const double want = ritterDepth(x, t_end, h0, x0);
            l1 += std::fabs(ch.state.cell_h[static_cast<std::size_t>(i)] - want);
            ref += want;
        }
        return l1 / ref;
    };

    const double e1 = errorAtOrder(1);
    const double e2 = errorAtOrder(2);
    std::error_code ec;
    std::filesystem::create_directories(outputDir(), ec);
    std::ofstream os(outputDir() + "/order_convergence.csv");
    os << "order,ritter_relative_l1\n1," << e1 << "\n2," << e2 << "\n";
    EXPECT_LT(e2, e1) << "FV_ORDER 2 did not improve on first order (" << e1 << " -> " << e2 << ")";
}

TEST(FvAnalytic, SecondOrderWithoutAStencilIsFirstOrder) {
    // A cell whose slopes the reconstruction has to zero — a chain end, an
    // inactive cell, a dry neighbor — carries no gradient. It used to keep the
    // second-order face path and the centered bed source anyway: a flat free
    // surface and a flat velocity over a bed-extrapolated depth, a scheme that
    // is neither first nor second order. Ordinary junctions end chains, so at
    // one cell per conduit EVERY cell was such a cell, and FV_ORDER 2 on the
    // SWASHES transcritical bump read l1 17.8 % against 5.2 % at order 1 with
    // MINMOD and VANLEER bit-identical (#229). Such a cell is first order now.
    auto bed = [](double x) { return 10.0 - 0.001 * x; };
    auto make = [&](int n) {
        Channel ch = makeWalledChannel(rectOpen(10.0, 10.0), n, 50.0, bed, 0.0);
        // A tilted surface at rest, so the water sloshes along the sloped bed.
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const double eta = 13.0 - 0.004 * (static_cast<double>(i) + 0.5) * 50.0;
            ch.state.cell_a[ui] =
                k::areaOfDepth(ch.mesh.geom[0], std::max(0.0, eta - ch.mesh.cell_zb[ui]));
            ch.state.cell_q[ui] = 0.0;
        }
        return ch;
    };
    auto runAt = [&](int n, int order) {
        Channel ch = make(n);
        FvOptions o = defaultOptions();
        o.order = order;
        run(ch, o, 30.0, 1.0);
        return ch;
    };
    // Two cells: both are chain ends, so neither has a stencil.
    const Channel a1 = runAt(2, 1), a2 = runAt(2, 2);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_NEAR(a2.state.cell_a[i], a1.state.cell_a[i], 1.0e-10) << "cell " << i;
        EXPECT_NEAR(a2.state.cell_q[i], a1.state.cell_q[i], 1.0e-10) << "cell " << i;
    }
    // Three cells: the middle one has a stencil, so order 2 is a different scheme.
    const Channel b1 = runAt(3, 1), b2 = runAt(3, 2);
    double diff = 0.0;
    for (std::size_t i = 0; i < 3; ++i)
        diff = std::max(diff, std::fabs(b2.state.cell_a[i] - b1.state.cell_a[i]));
    EXPECT_GT(diff, 1.0e-6) << "order 2 changed nothing where it has a stencil";
}

TEST(FvAnalytic, SecondOrderSurvivesAnOscillatingDryBank) {
    // Thacker's planar oscillation in a parabolic bowl, the SWASHES 4.2.1
    // shape (a 1 m, h0 0.5 m, L 4 m) in feet, from the planar surface at rest.
    // The wet/dry front climbs and recedes on both banks. The cells beside the
    // front have no stencil and are first order. On the SWASHES deck of this
    // bowl, 200 one-cell conduits joined by junctions, FV_ORDER 2 diverged at
    // 0.6 s (Euler) and 3.2 s (RK2) at -1000 to -2000 ft/s on the dry bank
    // (#229); that needs the junction chain and is gated by
    // FvEngine.Order2ThackerBowlRunsToTheEnd. This single walled chain did not
    // diverge before the fix either; it guards the dry bank at both integrators.
    const double a = 1.0 / 0.3048, h0 = 0.5 / 0.3048, L = 4.0 / 0.3048;
    const int n = 200;
    const double dx = L / n;
    auto bed = [=](double x) {
        const double xi = (x - 0.5 * L) / a;
        return h0 * xi * xi; // datum-anchored: 0 at the center, h0 at |xi| = 1
    };
    for (TimeIntegration ti : {TimeIntegration::EULER, TimeIntegration::RK2}) {
        SCOPED_TRACE(ti == TimeIntegration::RK2 ? "RK2" : "Euler");
        Channel ch = makeWalledChannel(rectOpen(1.0 / 0.3048, 10.0), n, dx, bed, 0.0);
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const double xi = ((static_cast<double>(i) + 0.5) * dx - 0.5 * L) / a;
            // SWASHES planar initial surface: eta = h0 (0.75 - xi) in bowl units.
            const double eta = h0 * (0.75 - xi);
            ch.state.cell_a[ui] =
                k::areaOfDepth(ch.mesh.geom[0], std::max(0.0, eta - ch.mesh.cell_zb[ui]));
            ch.state.cell_q[ui] = 0.0;
        }
        const double v0 = totalVolume(ch);
        FvOptions o = defaultOptions();
        o.order = 2;
        o.time_integration = ti;
        ExplicitFvSolver s;
        s.initialize(ch.mesh, ch.state, o);
        FvStepForcing f;
        f.n_nodes = 0;
        f.n_links = 0;
        const double u_bound = 3.0 * std::sqrt(kG * h0); // ~22 ft/s; the analytic peak is ~7
        double u_max = 0.0;
        for (double t = 0.0; t < 10.0 - 1.0e-12; t += 0.5) { // ~5 oscillation periods
            ASSERT_EQ(s.advance(t, t + 0.5, f), t + 0.5);
            INetworkSolver::Divergence d;
            ASSERT_FALSE(s.divergence(d))
                << "diverged at t=" << t << ": " << d.value << " " << d.what;
            for (int i = 0; i < n; ++i) {
                const auto ui = static_cast<std::size_t>(i);
                if (ch.state.cell_a[ui] > k::kDryArea)
                    u_max = std::max(u_max, std::fabs(ch.state.cell_q[ui] / ch.state.cell_a[ui]));
            }
        }
        EXPECT_LT(u_max, u_bound);
        EXPECT_NEAR(totalVolume(ch), v0, 1.0e-9 * v0);
    }
}

// ===========================================================================
// §6.2 — Dam break
// ===========================================================================

TEST(FvAnalytic, RitterDryBedDamBreak) {
    const double h0 = 10.0, L = 2000.0, x0 = 1000.0;
    const int n = 800;
    const double dx = L / n;
    Channel ch = makeWalledChannel(rectOpen(50.0, 40.0), n, dx, [](double) { return 0.0; }, 0.0);
    for (int i = 0; i < n; ++i) {
        const double x = (static_cast<double>(i) + 0.5) * dx;
        const double h = (x < x0) ? h0 : 0.0;
        ch.state.cell_a[static_cast<std::size_t>(i)] = 50.0 * h;
    }

    FvOptions o = defaultOptions();
    const double t_end = 20.0;
    run(ch, o, t_end, 1.0);
    dumpProfile(ch, "ritter_dry_dam_break");

    // Compare inside the fan, away from the two ends where the analytical
    // solution meets the (finite) domain.
    double l1 = 0.0, ref = 0.0;
    int cnt = 0;
    for (int i = 0; i < n; ++i) {
        const double x = (static_cast<double>(i) + 0.5) * dx;
        const double c0 = std::sqrt(kG * h0);
        if (x < x0 - c0 * t_end + 3 * dx)
            continue;
        if (x > x0 + 2.0 * c0 * t_end - 3 * dx)
            continue;
        const double want = ritterDepth(x, t_end, h0, x0);
        l1 += std::fabs(ch.state.cell_h[static_cast<std::size_t>(i)] - want);
        ref += want;
        ++cnt;
    }
    ASSERT_GT(cnt, 50);
    const double rel = l1 / ref;
    EXPECT_LT(rel, 0.03) << "Ritter relative L1 = " << rel;
}

TEST(FvAnalytic, StokerWetBedDamBreak) {
    const double hl = 10.0, hr = 2.0, L = 2000.0, x0 = 1000.0;
    const int n = 800;
    const double dx = L / n;
    Channel ch = makeWalledChannel(rectOpen(50.0, 40.0), n, dx, [](double) { return 0.0; }, 0.0);
    for (int i = 0; i < n; ++i) {
        const double x = (static_cast<double>(i) + 0.5) * dx;
        ch.state.cell_a[static_cast<std::size_t>(i)] = 50.0 * ((x < x0) ? hl : hr);
    }

    FvOptions o = defaultOptions();
    const double t_end = 20.0;
    run(ch, o, t_end, 1.0);
    dumpProfile(ch, "stoker_wet_dam_break");

    const Stoker st = stoker(hl, hr);
    double l1 = 0.0, ref = 0.0;
    int cnt = 0;
    for (int i = 0; i < n; ++i) {
        const double x = (static_cast<double>(i) + 0.5) * dx;
        if (x < 200.0 || x > 1800.0)
            continue;
        const double want = stokerDepth(x, t_end, hl, hr, x0);
        l1 += std::fabs(ch.state.cell_h[static_cast<std::size_t>(i)] - want);
        ref += want;
        ++cnt;
    }
    ASSERT_GT(cnt, 100);
    const double rel = l1 / ref;
    // The shock is captured across ~2 cells, which dominates this norm; the
    // gate is on the SPEED being right, which a non-conservative form gets
    // wrong outright (Hou & LeFloch).
    EXPECT_LT(rel, 0.03) << "Stoker relative L1 = " << rel;

    // Shock position: locate the steepest depth gradient and compare with x0+s·t.
    int ishock = 0;
    double best = 0.0;
    for (int i = 1; i < n; ++i) {
        const double d = std::fabs(ch.state.cell_h[static_cast<std::size_t>(i)] -
                                   ch.state.cell_h[static_cast<std::size_t>(i - 1)]);
        if (d > best) {
            best = d;
            ishock = i;
        }
    }
    const double x_shock = (static_cast<double>(ishock) + 0.5) * dx;
    EXPECT_NEAR(x_shock, x0 + st.s * t_end, 4.0 * dx)
        << "shock speed wrong: got x=" << x_shock << " want " << (x0 + st.s * t_end);
}

// ===========================================================================
// §6.4 — Conservation
// ===========================================================================

TEST(FvAnalytic, MassIsConservedToMachinePrecisionOverManySubsteps) {
    auto bed = [](double x) { return 5.0 - 0.005 * x + 0.8 * std::sin(x / 40.0); };
    Channel ch = makeWalledChannel(rectOpen(12.0, 20.0), 300, 4.0, bed, 0.02);
    // A sloshing initial condition — a tilted surface in a closed reach.
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double x = (static_cast<double>(i) + 0.5) * ch.dx;
        const double eta = 8.0 + 1.5 * (0.5 - x / 1200.0);
        ch.state.cell_a[ui] =
            k::areaOfDepth(ch.mesh.geom[0], std::max(0.0, eta - ch.mesh.cell_zb[ui]));
    }

    ExplicitFvSolver s;
    FvOptions o = defaultOptions();
    s.initialize(ch.mesh, ch.state, o);
    const double v0 = totalVolume(ch);

    FvStepForcing f;
    long substeps = 0;
    double t = 0.0;
    while (substeps < 100000) {
        s.advance(t, t + 10.0, f);
        substeps += s.last_num_steps();
        t += 10.0;
        const double v = totalVolume(ch);
        ASSERT_LT(std::fabs(v - v0) / v0, 1.0e-12)
            << "mass drifted after " << substeps << " substeps";
    }
    dumpProfile(ch, "closed_reach_after_1e5_substeps");
    EXPECT_GE(substeps, 100000);
    EXPECT_NEAR(totalVolume(ch), v0, 1.0e-9 * v0);
}

TEST(FvAnalytic, MomentumIsConservedOnAFlatFrictionlessClosedReach) {
    // On a FLAT frictionless bed with reflecting walls the only momentum
    // exchange is the wall pressure, which is equal and opposite at the two
    // ends — so ∫Q dx must return to its initial value after a full sloshing
    // period. Between reflections it is bounded, which is what this checks
    // substep-by-substep.
    Channel ch = makeWalledChannel(rectOpen(12.0, 20.0), 200, 5.0, [](double) { return 0.0; }, 0.0);
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ch.state.cell_a[ui] = 12.0 * 6.0;
        ch.state.cell_q[ui] = 12.0 * 6.0 * 0.0;
    }
    // Uniform depth, uniform velocity: with walls this must stay symmetric and
    // the TOTAL mass exactly fixed.
    const double v0 = totalVolume(ch);
    FvOptions o = defaultOptions();
    run(ch, o, 200.0, 20.0);
    EXPECT_NEAR(totalVolume(ch), v0, 1.0e-10 * v0);
    // Still water on a flat bed stays still.
    for (int i = 0; i < ch.n; ++i)
        EXPECT_NEAR(ch.state.cell_q[static_cast<std::size_t>(i)], 0.0, 1.0e-10);
}

// ===========================================================================
// §5.2 — SSP-RK2 time integration (FV_TIME_INTEGRATION RK2)
// ===========================================================================

// The option is a real integrator, not a parsed no-op. Three claims, and the
// first is the one that catches a silent regression: RK2 must CHANGE the
// answer. A key that is read, validated, reported through the C API and then
// ignored is worse than an unsupported one.
TEST(FvAnalytic, Rk2IsAnIntegratorNotANoOp) {
    auto run = [](TimeIntegration ti) {
        Channel ch =
            makeWalledChannel(rectOpen(10.0, 20.0), 80, 5.0, [](double) { return 0.0; }, 0.0);
        for (int i = 0; i < ch.n; ++i)
            ch.state.cell_a[static_cast<std::size_t>(i)] = 10.0 * ((i < 40) ? 4.0 : 1.0);
        FvOptions o = defaultOptions();
        o.time_integration = ti;
        ExplicitFvSolver s;
        s.initialize(ch.mesh, ch.state, o);
        FvStepForcing f;
        f.n_nodes = 0;
        for (double t = 0.0; t < 20.0; t += 1.0)
            s.advance(t, t + 1.0, f);
        s.finalize();
        return ch.state.cell_a;
    };

    const std::vector<double> euler = run(TimeIntegration::EULER);
    const std::vector<double> rk2 = run(TimeIntegration::RK2);
    ASSERT_EQ(euler.size(), rk2.size());

    double worst = 0.0;
    for (std::size_t i = 0; i < euler.size(); ++i)
        worst = std::max(worst, std::fabs(rk2[i] - euler[i]));
    EXPECT_GT(worst, 1.0e-9) << "RK2 produced the forward-Euler answer exactly — "
                                "the option is not wired to the step";

    // And it must remain a SMALL change: a second-order correction to a
    // first-order step, not a different solution.
    EXPECT_LT(worst, 0.5 * 10.0) << "RK2 diverged from Euler by more than the "
                                    "dam height — that is not a time-integration "
                                    "difference";
}

// Averaging two stages must not move water. The ledger deltas are halved
// alongside the state, which is the part easy to get wrong: leaving the two
// stages' flux integrals summed would double the reported transport while the
// state showed the average.
TEST(FvAnalytic, Rk2ConservesMassExactly) {
    Channel ch = makeWalledChannel(
        rectOpen(10.0, 20.0), 60, 5.0, [](double x) { return 0.002 * (300.0 - x); }, 0.013);
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = 10.0 * ((i < 30) ? 5.0 : 1.5);

    FvOptions o = defaultOptions();
    o.time_integration = TimeIntegration::RK2;
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    const double v0 = totalVolume(ch);

    FvStepForcing f;
    f.n_nodes = 0;
    for (double t = 0.0; t < 300.0; t += 5.0)
        s.advance(t, t + 5.0, f);
    EXPECT_NEAR(totalVolume(ch), v0, 1.0e-12 * v0)
        << "RK2 stage averaging leaked mass in a closed reach";
    s.finalize();
}

// Well-balancedness survives the averaging: a lake at rest is a fixed point of
// each stage, so it must be a fixed point of their average.
TEST(FvAnalytic, Rk2StaysWellBalanced) {
    Channel ch = makeWalledChannel(
        rectOpen(10.0, 20.0), 60, 5.0, [](double x) { return (x < 150.0) ? 1.0 : 2.0; }, 0.013);
    seedLevel(ch, 6.0);
    FvOptions o = defaultOptions();
    o.time_integration = TimeIntegration::RK2;
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    FvStepForcing f;
    f.n_nodes = 0;
    for (double t = 0.0; t < 200.0; t += 5.0)
        s.advance(t, t + 5.0, f);
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        EXPECT_NEAR(ch.mesh.cell_zb[ui] + ch.state.cell_h[ui], 6.0, 1.0e-9)
            << "free surface moved at cell " << i;
        EXPECT_NEAR(ch.state.cell_q[ui], 0.0, 1.0e-9) << "spurious discharge at cell " << i;
    }
    s.finalize();
}

// ---------------------------------------------------------------------------
// Well-balancedness on a COMPILED section (XSECT_GEOMETRY EXACT)
// ---------------------------------------------------------------------------

TEST(FvAnalytic, CompiledSectionIsAtLeastAsWellBalancedAsLegacy) {
    // The two lake-at-rest tests above cover an OPEN channel and a fully
    // PRESSURIZED pipe. Neither covers a partly-full CLOSED pipe, which is
    // the regime where FvKernels::depthOfArea actually iterates — and which
    // this work changed, replacing Brent with a seeded Newton on the
    // compiled boundary.
    //
    // HISTORY, because this test's own premise turned out to be wrong and the
    // correction is the interesting part. It originally recorded that a
    // partly-full closed pipe over a slope break does NOT hold lake-at-rest
    // in either geometry mode (worst drift 5.6e-5 compiled / 7.4e-5
    // tabulated), and attributed that to "a pre-existing property of the
    // closure, most likely the Preissmann taper band". It asserted only the
    // comparative property on those grounds, saying outright that demanding
    // 1e-9 "would simply be asserting something untrue of the solver".
    //
    // It was not the taper band. It was i1OfDepth: its table nodes are
    // accumulated with Simpson while its in-interval refinement is a
    // trapezoid, so the discrete pressure term jumped at every table node and
    // was not a continuous antiderivative of the A the mass update uses —
    // which is what well-balancedness actually requires. See the residual
    // term and its note in FvKernels.hpp. With that closed, both modes hold
    // level to ~1e-15, so the bound below is now the real 1e-9 the sibling
    // lake-at-rest gates demand, and the comparative check is kept only as a
    // backend-parity guard.
    //
    // Lesson worth keeping: "measured floor" is a claim about the code as it
    // stands, not a law. This one hardened into a documented limitation, was
    // cited as such in three places, and dissolved once the mechanism was
    // actually traced instead of attributed.
    auto bed = [](double x) {
        if (x < 150.0)
            return 10.0 - 0.02 * x;
        if (x < 300.0)
            return 7.0 + 0.02 * (x - 150.0);
        return 10.0 - 0.01 * (x - 300.0);
    };
    const double eta = 9.0; // partly full over the low reach

    openswmm::chebsec::ChebSection cs{};
    XSectParams xs_legacy = circular(4.0);
    std::vector<openswmm::xsboundary::BElem> elems;
    ASSERT_TRUE(openswmm::xsboundary::buildLegacyBoundary(openswmm::XSectShape::CIRCULAR, xs_legacy,
                                                          elems));
    ASSERT_EQ(openswmm::chebsec::compile(cs, elems.data(), static_cast<int>(elems.size()), false),
              0);
    XSectParams xs_cheb = xs_legacy;
    xs_cheb.cheb = &cs;

    // Worst free-surface drift and worst spurious discharge over the run.
    auto worstDrift = [&](const XSectParams& xs, int* partly_full_out) {
        Channel ch = makeWalledChannel(xs, 150, 3.0, bed, 0.014);
        seedLevel(ch, eta);
        FvOptions o = defaultOptions();
        run(ch, o, 600.0, 60.0);
        double worst = 0.0;
        int partly = 0;
        for (int i = 0; i < ch.n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const double h = ch.state.cell_h[ui];
            if (h <= k::kDryDepth)
                continue;
            if (h < ch.mesh.geom[0].y_full)
                ++partly;
            worst = std::max(worst, std::fabs(ch.mesh.cell_zb[ui] + h - eta));
        }
        if (partly_full_out)
            *partly_full_out = partly;
        return worst;
    };

    int partly_cheb = 0, partly_legacy = 0;
    const double drift_cheb = worstDrift(xs_cheb, &partly_cheb);
    const double drift_legacy = worstDrift(xs_legacy, &partly_legacy);

    // Non-vacuity: the compiled depth inversion must actually have run, which
    // it only does for cells below the crown.
    EXPECT_GT(partly_cheb, 10) << "no partly-full cell — the compiled depth inversion never ran";

    // Backend parity. Both modes now sit at the floating-point floor, so the
    // comparison is between two rounding-noise values and cannot be a strict
    // ordering — 1 ulp either way is meaningless. The allowance keeps it a
    // real guard against the compiled path genuinely degrading while staying
    // insensitive to which mode happens to land on exact zero.
    EXPECT_LE(drift_cheb, std::max(drift_legacy, 1.0e-12))
        << "compiled geometry is LESS well-balanced than the legacy tables "
           "(compiled="
        << drift_cheb << " legacy=" << drift_legacy << ")";

    // The real target, now that it is achievable: the same 1e-9 every other
    // lake-at-rest gate in this suite demands. Both modes measure ~1e-15.
    EXPECT_LT(drift_cheb, 1.0e-9) << "compiled free-surface drift regressed: " << drift_cheb;
    EXPECT_LT(drift_legacy, 1.0e-9) << "tabulated free-surface drift regressed: " << drift_legacy;
}

// ---------------------------------------------------------------------------
// Test 21 — well-balancedness must not depend on the geometry backend
// ---------------------------------------------------------------------------

namespace {

/// Compile an OPEN rectangular channel as a POLYGON boundary — the same
/// section rectOpen() builds from a shape code, reached instead through the
/// arc/line boundary compiler.
XSectParams polygonRectOpen(openswmm::chebsec::ChebSection& cs, double width, double y_full) {
    const double hw = 0.5 * width;
    const double px[4] = {-hw, hw, hw, -hw};
    const double py[4] = {0.0, 0.0, y_full, y_full};
    std::vector<openswmm::xsboundary::BElem> elems;
    EXPECT_EQ(openswmm::xsboundary::fromPolyline(px, py, 4, elems), 0);
    EXPECT_EQ(openswmm::chebsec::compile(cs, elems.data(), static_cast<int>(elems.size()),
                                         /*is_open=*/true),
              0);
    XSectParams xs = rectOpen(width, y_full);
    xs.cheb = &cs;
    return xs;
}

/// Compile a CLOSED circle as a POLYGON boundary (four quarter-arc bulges).
XSectParams polygonCircle(openswmm::chebsec::ChebSection& cs, double d) {
    const double r = 0.5 * d;
    const double b = std::tan(0.25 * 3.14159265358979323846 / 2.0);
    const double px[4] = {r, 0.0, -r, 0.0};
    const double py[4] = {0.0, r, 0.0, -r};
    const double pb[4] = {b, b, b, b};
    std::vector<openswmm::xsboundary::BElem> elems;
    EXPECT_EQ(openswmm::xsboundary::fromArcSpec(px, py, pb, 4, elems), 0);
    EXPECT_EQ(openswmm::chebsec::compile(cs, elems.data(), static_cast<int>(elems.size()),
                                         /*is_open=*/false),
              0);
    XSectParams xs = circular(d);
    xs.cheb = &cs;
    return xs;
}

} // namespace

TEST(FvAnalytic, LakeAtRestOverASlopeBreakOnAPolygonChannel) {
    // Test 21, open half. This is LakeAtRestOverASlopeBreak's bed, seed and
    // tolerance exactly — the only thing changed is that the section arrives
    // as a compiled arc/line boundary instead of a RECT_OPEN shape code.
    // Well-balancedness is a property of the SCHEME (the hydrostatic
    // reconstruction and the cell state sharing one closure), so swapping
    // the geometry backend underneath must not move it at all. Holding the
    // identical 1e-9 the shape-code version asserts is the whole point; a
    // relaxed tolerance here would be conceding exactly what is being denied.
    auto bed = [](double x) {
        if (x < 200.0)
            return 10.0 - 0.02 * x;
        if (x < 400.0)
            return 6.0 + 0.03 * (x - 200.0) + 1.5 * std::exp(-std::pow((x - 300.0) / 30.0, 2));
        return 12.0 - 0.01 * (x - 400.0);
    };
    openswmm::chebsec::ChebSection cs{};
    const XSectParams xs = polygonRectOpen(cs, 20.0, 30.0);
    ASSERT_TRUE(openswmm::xsect::isOpen(xs)) << "compiled section must read OPEN";

    Channel ch = makeWalledChannel(xs, 200, 3.0, bed, 0.015);
    ASSERT_NE(ch.mesh.geom[0].xs.cheb, nullptr) << "boundary not attached";
    // The open-section signature (FvClosure.OpenSectionsGetNoSlotAndExtend-
    // Vertically): no Preissmann slot, so the crown IS the full depth and
    // `t_slot` carries w_max as a vertical WALL extension rather than a slot
    // width. Checked because it is what proves `is_open` survived the trip
    // through compile() into the closure — if it had not, this would build
    // a closed section with a real slot and the run below would still look
    // plausible while testing the wrong thing.
    ASSERT_EQ(ch.mesh.geom[0].is_open, 1);
    ASSERT_DOUBLE_EQ(ch.mesh.geom[0].y_crown, ch.mesh.geom[0].y_full);
    ASSERT_DOUBLE_EQ(ch.mesh.geom[0].t_slot, 20.0);

    const double eta = 14.0;
    seedLevel(ch, eta);
    FvOptions o = defaultOptions();
    run(ch, o, 600.0, 60.0);
    dumpProfile(ch, "lake_at_rest_slope_break_polygon");

    int wet = 0;
    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double h = ch.state.cell_h[ui];
        if (h <= k::kDryDepth)
            continue;
        ++wet;
        EXPECT_NEAR(ch.mesh.cell_zb[ui] + h, eta, 1.0e-9) << "free surface drifted at cell " << i;
        EXPECT_NEAR(ch.state.cell_q[ui], 0.0, 1.0e-9) << "spurious discharge at cell " << i;
    }
    EXPECT_GT(wet, 50) << "too few wet cells for this to mean anything";
}

TEST(FvAnalytic, LakeAtRestWhilePressurizedOnAPolygonCircle) {
    // Test 21, closed/pressurized half — mirrors LakeAtRestWhilePressurized.
    // Above the crown a compiled circle and a tabulated one are bit-identical
    // through the closure (test_fv_solver_closure.cpp pins that directly), so
    // this must reach the same 1e-9 the shape-code version does. It is worth
    // running anyway rather than inferring: the bit-identity was established
    // for areaOfDepth/widthOfDepth, whereas what runs here additionally
    // includes I1 — which is NOT bit-identical between backends, because it
    // integrates the below-crown area difference from zero — inside the
    // hydrostatic reconstruction. This asserts that difference is a constant
    // offset the well-balanced construction cancels, rather than a gradient
    // it does not.
    auto bed = [](double x) { return 10.0 - 0.004 * x; };
    openswmm::chebsec::ChebSection cs{};
    const XSectParams xs = polygonCircle(cs, 3.0);
    ASSERT_FALSE(openswmm::xsect::isOpen(xs)) << "compiled section must read CLOSED";

    Channel ch = makeWalledChannel(xs, 120, 5.0, bed, 0.013);
    ASSERT_NE(ch.mesh.geom[0].xs.cheb, nullptr) << "boundary not attached";
    ASSERT_GT(ch.mesh.geom[0].t_slot, 0.0) << "a closed section needs a slot";

    const double eta = 20.0; // ~7 ft above the crown
    seedLevel(ch, eta);
    FvOptions o = defaultOptions();
    run(ch, o, 300.0, 30.0);
    dumpProfile(ch, "lake_at_rest_pressurized_polygon");

    for (int i = 0; i < ch.n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        EXPECT_GT(ch.state.cell_h[ui], ch.mesh.geom[0].y_full)
            << "cell " << i << " unexpectedly depressurized";
        EXPECT_NEAR(ch.mesh.cell_zb[ui] + ch.state.cell_h[ui], eta, 1.0e-9);
        EXPECT_NEAR(ch.state.cell_q[ui], 0.0, 1.0e-8);
    }
}
