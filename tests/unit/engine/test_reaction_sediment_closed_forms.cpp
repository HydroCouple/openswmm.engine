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
 * @file      test_reaction_sediment_closed_forms.cpp
 * @brief     Sediment verification rung 2: closed-form checks of the reaction
 *        stage (heteroaggregation, settling, dissolution-sorption, biofilm),
 *        fast-settling behaviour of the four integrators, and number
 *        concentration units in a heteroaggregation rate.
 *
 * @see tests/benchmarks/manufactured/reaction-*
 * @ingroup engine_tests
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>

#include "core/SWMMEngine.hpp"
#include "transport/components/ReactionModule/ReactionExpression.hpp"
#include "transport/components/ReactionModule/ReactionIntegrator.hpp"

#ifndef BENCHMARK_DATA_DIR
#define BENCHMARK_DATA_DIR ""
#endif

namespace {

using openswmm::ReactionData;
using openswmm::RxHydVar;
using openswmm::transport::ReactionIntegrator;
using openswmm::transport::RxWorkspace;

constexpr const char* kSolvers[] = {"EUL", "RK5", "ROS2", "BDF2"};

// Open a one-conduit deck whose reaction component is `rxn_body`, so the
// system under test goes through the real parse and compile path.
SWMM_Engine open_with_rxn(const std::string& rxn_body) {
    {
        std::ofstream c("_rsed_sys.rxn");
        c << rxn_body;
    }
    {
        std::ofstream f("_rsed_sys.inp");
        f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\n"
          << "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
          << "END_DATE 01/01/2026\nEND_TIME 00:30:00\n"
          << "ROUTING_STEP 5\nREPORT_STEP 00:05:00\n\n"
          << "[JUNCTIONS]\nJ0 10.0 10 0.5 0 0\n\n"
          << "[OUTFALLS]\nOUT 7.0 FREE  NO\n\n"
          << "[CONDUITS]\nC1 J0 OUT 400 0.013 0 0 0\n\n"
          << "[XSECTIONS]\nC1 CIRCULAR 1.5 0 0 0\n\n"
          << "[POLLUTANTS]\nTSS MG/L 0 0 0 0 NO * 0 0 0\n\n"
          << "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions  "
             "config=\"_rsed_sys.rxn\"\n";
    }
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, "_rsed_sys.inp", "_rsed_sys.rpt", "_rsed_sys.out", nullptr),
              SWMM_OK);
    std::remove("_rsed_sys.inp");
    std::remove("_rsed_sys.rxn");
    return e;
}

const ReactionData& reactions_of(SWMM_Engine e) {
    return static_cast<openswmm::SWMMEngine*>(e)->context().reactions;
}

// Data rows of a benchmark reference.csv (comments and header skipped).
std::vector<std::vector<double>> load_reference(const std::string& name) {
    std::ifstream f(std::string(BENCHMARK_DATA_DIR) + "/manufactured/" + name + "/reference.csv");
    std::vector<std::vector<double>> rows;
    std::string line;
    bool header = true;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        if (header) {
            header = false;
            continue;
        }
        std::vector<double> row;
        std::stringstream ss(line);
        for (std::string cell; std::getline(ss, cell, ',');)
            row.push_back(std::stod(cell));
        rows.push_back(row);
    }
    return rows;
}

// Integrate from y0 through the reference times and return one state per row.
// EUL takes exactly one explicit step per call, so it is called with steps of
// eul_dt. RK5/ROS2/BDF2 substep adaptively and get the whole row interval.
// Given hydraulic variables, `body` is integrated in pipe scope, else as a tank.
std::vector<std::vector<double>>
integrate_rows(const std::string& solver, const std::string& body,
               const std::vector<std::vector<double>>& ref, std::vector<double> y, double eul_dt,
               const std::vector<std::pair<RxHydVar, double>>& hydvars = {}) {
    std::vector<std::vector<double>> out;
    SWMM_Engine e = open_with_rxn("[REACTION_OPTIONS]\nSOLVER " + solver +
                                  "\nRATE_UNITS SEC\nATOL 1e-10\nRTOL 1e-8\n" + body);
    const ReactionData& rx = reactions_of(e);
    EXPECT_TRUE(rx.compiled) << solver;
    if (rx.compiled) {
        RxWorkspace ws;
        ws.init(rx);
        double hv[static_cast<int>(RxHydVar::COUNT_)] = {};
        for (const auto& [var, value] : hydvars)
            hv[static_cast<int>(var)] = value;
        out.push_back(y);
        for (std::size_t i = 1; i < ref.size(); ++i) {
            const double interval = ref[i][0] - ref[i - 1][0];
            const int n = solver == "EUL" ? static_cast<int>(std::lround(interval / eul_dt)) : 1;
            for (int k = 0; k < n; ++k) {
                const auto rep = ReactionIntegrator::step(rx, /*tank=*/hydvars.empty(),
                                                          interval / n, y.data(), hv, ws);
                if (!rep.ok) {
                    ADD_FAILURE() << solver << " at t=" << ref[i][0] << ": " << rep.error;
                    swmm_engine_destroy(e);
                    return out;
                }
            }
            out.push_back(y);
        }
    }
    swmm_engine_destroy(e);
    return out;
}

// Acceptance tolerances in mg/L. Basis in each benchmark's definition.md.
double tolerance(const std::string& solver, double eul_tol) {
    return solver == "EUL" ? eul_tol : 1e-5;
}

void report(const char* bench, const std::string& solver, double max_err, double drift) {
    std::printf("[ rung2    ] %-45s %-5s max_err=%.3e mg/L  balance_err=%.3e mg/L\n", bench,
                solver.c_str(), max_err, drift);
}

// ---------------------------------------------------------------------------
// 1. Reversible heteroaggregation.
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, ReversibleHeteroaggregation) {
    const char* bench = "reaction-reversible-heteroaggregation";
    const auto ref = load_reference(bench);
    if (ref.empty())
        GTEST_SKIP() << "Benchmark data not found: " << bench;
    const std::string body = "[REACTION_SPECIES]\nBULK P_free MG\nBULK P_het MG\n"
                             "[REACTION_COEFFICIENTS]\nCONSTANT kf 0.02\nCONSTANT kb 0.005\n"
                             "[REACTION_TANKS]\n"
                             "RATE P_free -kf * P_free + kb * P_het\n"
                             "RATE P_het kf * P_free - kb * P_het\n";
    for (const std::string solver : kSolvers) {
        const auto y = integrate_rows(solver, body, ref, {100.0, 0.0}, 0.5);
        ASSERT_EQ(y.size(), ref.size()) << solver;
        double err = 0.0, drift = 0.0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            err = std::max({err, std::fabs(y[i][0] - ref[i][1]), std::fabs(y[i][1] - ref[i][2])});
            drift = std::max(drift, std::fabs(y[i][0] + y[i][1] - 100.0));
        }
        report(bench, solver, err, drift);
        EXPECT_LT(err, tolerance(solver, 0.25)) << solver;
        EXPECT_LT(drift, 1e-9) << solver;
    }
}

// ---------------------------------------------------------------------------
// 2. Heteroaggregation with first-order settling of the attached phase. The
//    loss P0 - P_free - P_het must equal the analytic integral of ks*P_het.
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, HeteroaggregationHostSettling) {
    const char* bench = "reaction-heteroaggregation-host-settling";
    const auto ref = load_reference(bench);
    if (ref.empty())
        GTEST_SKIP() << "Benchmark data not found: " << bench;
    const std::string body = "[REACTION_SPECIES]\nBULK P_free MG\nBULK P_het MG\n"
                             "[REACTION_COEFFICIENTS]\nCONSTANT kf 0.02\nCONSTANT kb 0.005\n"
                             "CONSTANT ks 0.01\n"
                             "[REACTION_TANKS]\n"
                             "RATE P_free -kf * P_free + kb * P_het\n"
                             "RATE P_het kf * P_free - (kb + ks) * P_het\n";
    for (const std::string solver : kSolvers) {
        const auto y = integrate_rows(solver, body, ref, {100.0, 0.0}, 0.5);
        ASSERT_EQ(y.size(), ref.size()) << solver;
        double err = 0.0, loss_err = 0.0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            err = std::max({err, std::fabs(y[i][0] - ref[i][1]), std::fabs(y[i][1] - ref[i][2])});
            loss_err = std::max(loss_err, std::fabs(100.0 - y[i][0] - y[i][1] - ref[i][3]));
        }
        report(bench, solver, err, loss_err);
        EXPECT_LT(err, tolerance(solver, 0.25)) << solver;
        EXPECT_LT(loss_err, tolerance(solver, 0.25)) << solver;
    }
}

// ---------------------------------------------------------------------------
// 3. Bateman chain: dissolution then sorption.
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, BatemanDissolutionSorption) {
    const char* bench = "reaction-bateman-dissolution-sorption";
    const auto ref = load_reference(bench);
    if (ref.empty())
        GTEST_SKIP() << "Benchmark data not found: " << bench;
    const std::string body = "[REACTION_SPECIES]\nBULK P_free MG\nBULK C_dis MG\nBULK C_sorb MG\n"
                             "[REACTION_COEFFICIENTS]\nCONSTANT k1 0.02\nCONSTANT k2 0.005\n"
                             "[REACTION_TANKS]\n"
                             "RATE P_free -k1 * P_free\n"
                             "RATE C_dis k1 * P_free - k2 * C_dis\n"
                             "RATE C_sorb k2 * C_dis\n";
    for (const std::string solver : kSolvers) {
        const auto y = integrate_rows(solver, body, ref, {100.0, 0.0, 0.0}, 0.5);
        ASSERT_EQ(y.size(), ref.size()) << solver;
        double err = 0.0, drift = 0.0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            for (int s = 0; s < 3; ++s)
                err = std::max(err, std::fabs(y[i][s] - ref[i][s + 1]));
            drift = std::max(drift, std::fabs(y[i][0] + y[i][1] + y[i][2] - 100.0));
        }
        report(bench, solver, err, drift);
        EXPECT_LT(err, tolerance(solver, 0.25)) << solver;
        EXPECT_LT(drift, 1e-9) << solver;
    }
}

// ---------------------------------------------------------------------------
// 4. Logistic biofilm growth with first-order detachment.
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, LogisticBiofilmDetachment) {
    const char* bench = "reaction-logistic-biofilm-detachment";
    const auto ref = load_reference(bench);
    if (ref.empty())
        GTEST_SKIP() << "Benchmark data not found: " << bench;
    const std::string body =
        "[REACTION_SPECIES]\nBULK X_bf MG\n"
        "[REACTION_COEFFICIENTS]\nCONSTANT mu 0.01\nCONSTANT kd 0.002\nCONSTANT Xmax 100\n"
        "[REACTION_TANKS]\n"
        "RATE X_bf mu * X_bf * (1 - X_bf / Xmax) - kd * X_bf\n";
    for (const std::string solver : kSolvers) {
        const auto y = integrate_rows(solver, body, ref, {5.0}, 1.0);
        ASSERT_EQ(y.size(), ref.size()) << solver;
        double err = 0.0;
        for (std::size_t i = 0; i < ref.size(); ++i)
            err = std::max(err, std::fabs(y[i][0] - ref[i][1]));
        report(bench, solver, err, 0.0);
        EXPECT_LT(err, tolerance(solver, 0.15)) << solver;
    }
}

// ---------------------------------------------------------------------------
// 5. Rain detachment with a deposited-layer shield. The withdrawal that keeps
//    the depth constant is written as a reaction here; the mesh test in
//    test_2d_transport_attached.cpp runs it as infiltration.
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, RainDetachmentWithShield) {
    const char* bench = "reaction-rain-detachment-shield";
    const auto ref = load_reference(bench);
    if (ref.empty())
        GTEST_SKIP() << "Benchmark data not found: " << bench;
    const std::string body =
        "COUPLING FULL\nWALL_GEOMETRY YES\nAREA_UNITS M2\n"
        "[REACTION_SPECIES]\nBULK C MG\nWALL DEP MG\n"
        "[REACTION_COEFFICIENTS]\nCONSTANT A_DET 2e4\nCONSTANT A_RED 2e5\n"
        "CONSTANT M_STAR 2e5\nCONSTANT WS 5e-4\n"
        "[REACTION_TERMS]\nP RAIN / 3600\nH MIN(DEP / M_STAR, 1)\n"
        "[REACTION_PIPES]\n"
        "RATE C (A_DET * P * (1 - H) + A_RED * P * H - P * C) * AV - WS / D * C\n"
        "RATE DEP WS / D * C / AV - A_RED * P * H\n";
    const double c_eq = 4.0e4 / 3.0, dep_eq = 2.0e5 / 3.0;
    for (const std::string solver : kSolvers) {
        const auto y = integrate_rows(
            solver, body, ref, {0.0, 0.0}, 0.5,
            {{RxHydVar::RAIN, 360.0}, {RxHydVar::D, 0.02}, {RxHydVar::AV, 1.0 / 20.0}});
        ASSERT_EQ(y.size(), ref.size()) << solver;
        double err = 0.0;
        for (std::size_t i = 0; i < ref.size(); ++i)
            err = std::max({err, std::fabs(y[i][0] - ref[i][1]) / c_eq,
                            std::fabs(y[i][1] - ref[i][2]) / dep_eq});
        std::printf("[ rung2    ] %-45s %-5s max_err=%.3e of the equilibrium\n", bench,
                    solver.c_str(), err);
        EXPECT_LT(err, solver == "EUL" ? 5e-3 : 1e-6) << solver;
    }
}

// ---------------------------------------------------------------------------
// 6. Fast settling in ONE reaction step: ws*dt/h = 3.
//
// EUL takes a single explicit step over dt: C = C0*(1 - 3) = -2*C0. It
// conserves C + receiver but is NOT positive, and reports ok. RK5, ROS2 and
// BDF2 substep inside dt under error control and stay non-negative here, at
// both the default tolerances and very loose ones. That is an observation for
// this case, not a positivity guarantee: nothing in step() clamps.
// ReactionIntegrator::stepSubcycled is no remedy for EUL; it bisects only
// after a work or floor limit, which EUL's one step never reaches.
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, FastSettlingSingleStep) {
    const double dt = 10.0, c0 = 100.0; // ws/h = 0.3 1/s, so ws*dt/h = 3
    for (const char* tol : {"", "ATOL 1.0\nRTOL 0.5\n"}) {
        for (const std::string solver : kSolvers) {
            SCOPED_TRACE(solver + (*tol ? " loose" : " default"));
            SWMM_Engine e =
                open_with_rxn("[REACTION_OPTIONS]\nSOLVER " + solver + "\nRATE_UNITS SEC\n" + tol +
                              "[REACTION_SPECIES]\nBULK C MG\nBULK C_bed MG\n"
                              "[REACTION_COEFFICIENTS]\nCONSTANT ws 0.3\n"
                              "CONSTANT depth 1.0\n"
                              "[REACTION_TANKS]\n"
                              "RATE C -(ws / depth) * C\n"
                              "RATE C_bed (ws / depth) * C\n");
            const ReactionData& rx = reactions_of(e);
            ASSERT_TRUE(rx.compiled);
            RxWorkspace ws;
            ws.init(rx);
            double hv[static_cast<int>(RxHydVar::COUNT_)] = {};
            double y[2] = {c0, 0.0};
            const auto rep = ReactionIntegrator::step(rx, /*tank=*/true, dt, y, hv, ws);
            ASSERT_TRUE(rep.ok) << rep.error;
            std::printf("[ rung2    ] fast-settling %-5s %-7s C=%.6e C+bed-C0=%.3e substeps=%d\n",
                        solver.c_str(), *tol ? "loose" : "default", y[0], y[0] + y[1] - c0,
                        rep.substeps);
            EXPECT_NEAR(y[0] + y[1], c0, 1e-9);
            if (solver == "EUL") {
                EXPECT_EQ(rep.substeps, 1);
                EXPECT_DOUBLE_EQ(y[0], -2.0 * c0);
            } else {
                EXPECT_GE(y[0], 0.0);
                EXPECT_GE(y[1], 0.0);
            }
            swmm_engine_destroy(e);
        }
    }
}

// ---------------------------------------------------------------------------
// 7. Heteroaggregation rate written with a NUMBER concentration of hosts.
//
//   C_bg    mg/L = g/m3                     background (host) mass conc.
//   RHO_BG  g/m3                            host particle density
//   D_BG    m                               host diameter
//   m_p     = RHO_BG*(pi/6)*D_BG^3   g      mass of one host particle
//   Nbg     = C_bg/m_p               1/m3   (particles per m3)
//   BETA    m3/s                            collision kernel
//   ALPHA   -                               attachment efficiency
//   Kf      = ALPHA*BETA*Nbg         1/s
// ---------------------------------------------------------------------------
TEST(RxSedimentClosedForms, HeteroaggregationNumberConcentrationUnits) {
    using openswmm::transport::compileReactionExpression;
    using openswmm::transport::evalReactionExpression;

    const std::vector<std::string> species{"C_bg"};
    const std::vector<std::string> coefs{"ALPHA", "BETA", "RHO_BG", "D_BG"};
    const std::vector<std::string> terms{"Nbg"};
    const double c_bg = 50.0; // g/m3
    const double coef[] = {0.1, 1.0e-16, 2.65e6, 1.0e-5};

    openswmm::transport::RxSymbols sym;
    sym.species = &species;
    sym.coefs = &coefs;
    sym.terms = &terms;
    std::vector<openswmm::RxToken> pool;
    const auto compile = [&](const std::string& src, int max_term) {
        sym.max_term = max_term;
        openswmm::RxExprSpan span;
        int col = 0;
        const std::string err = compileReactionExpression(src, sym, pool, span, col);
        EXPECT_TRUE(err.empty()) << src << ": " << err << " (col " << col << ")";
        return span;
    };
    const auto nbg_expr = compile("C_bg / (RHO_BG * (3.141592653589793 / 6) * D_BG ^ 3)", 0);
    const auto kf_expr = compile("ALPHA * BETA * Nbg", 1);
    const auto wrong_expr = compile("ALPHA * BETA * C_bg", 1);

    double term[1] = {0.0};
    const openswmm::transport::RxEvalEnv env{&c_bg, coef, term, nullptr, nullptr};
    term[0] = evalReactionExpression(pool, nbg_expr, env);
    const double kf = evalReactionExpression(pool, kf_expr, env);
    const double wrong = evalReactionExpression(pool, wrong_expr, env);

    // m_p = 2.65e6 * (pi/6) * 1e-15 = 1.3875368e-9 g
    // Nbg = 50 / m_p = 3.6035082e10 1/m3;  Kf = 0.1 * 1e-16 * Nbg = 3.6035082e-7 1/s
    const double m_p = 2.65e6 * (std::acos(-1.0) / 6.0) * 1.0e-15;
    EXPECT_NEAR(m_p, 1.3875368e-9, 1e-15);
    EXPECT_NEAR(term[0], 3.6035082e10, 1e4);
    EXPECT_NEAR(kf, 0.1 * 1.0e-16 * c_bg / m_p, 1e-12 * kf);
    EXPECT_NEAR(kf, 3.6035082e-7, 1e-13);
    // The mass-concentration form is off by exactly the host particle mass.
    EXPECT_NEAR(wrong / kf, m_p, 1e-12 * m_p);
}

} // namespace
