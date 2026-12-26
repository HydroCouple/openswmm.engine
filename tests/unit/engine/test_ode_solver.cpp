/**
 * @file      test_ode_solver.cpp
 * @brief     Unit and benchmark tests for the ODE integrator and root-finder.
 *
 * @see src/engine/math/OdeSolver.hpp
 * @see src/engine/math/FindRoot.hpp
 * @ingroup engine_math
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "math/OdeSolver.hpp"
#include "math/FindRoot.hpp"

// ============================================================================
// ODE Solver basic tests
// ============================================================================

TEST(OdeSolver, ExponentialDecay) {
    // dy/dt = -y, y(0) = 1 → y(t) = exp(-t)
    double y = 1.0;
    auto derivs = [](double /*x*/, const double* y, double* dydx) { dydx[0] = -y[0]; };

    int rc = openswmm::ode::integrate(&y, 1, 0.0, 1.0, 1e-6, 0.1, derivs);
    EXPECT_EQ(rc, 0);
    EXPECT_NEAR(y, std::exp(-1.0), 1e-5);
}

TEST(OdeSolver, LinearGrowth) {
    // dy/dt = 1, y(0) = 0 → y(t) = t
    double y = 0.0;
    auto derivs = [](double /*x*/, const double* /*y*/, double* dydx) { dydx[0] = 1.0; };

    int rc = openswmm::ode::integrate(&y, 1, 0.0, 5.0, 1e-6, 0.5, derivs);
    EXPECT_EQ(rc, 0);
    EXPECT_NEAR(y, 5.0, 1e-10);
}

TEST(OdeSolver, HarmonicOscillator) {
    // dy1/dt = y2, dy2/dt = -y1 → y1(t) = cos(t), y2(t) = -sin(t)
    double y[2] = {1.0, 0.0}; // y1(0)=1, y2(0)=0
    auto derivs = [](double /*x*/, const double* y, double* dydx) {
        dydx[0] = y[1];
        dydx[1] = -y[0];
    };

    int rc = openswmm::ode::integrate(y, 2, 0.0, 2.0 * 3.14159265, 1e-8, 0.01, derivs);
    EXPECT_EQ(rc, 0);
    // After one full period, should return to initial state
    EXPECT_NEAR(y[0], 1.0, 1e-5);
    EXPECT_NEAR(y[1], 0.0, 1e-5);
}

TEST(OdeSolver, QuadraticGrowth) {
    // dy/dt = 2*t, y(0) = 0 → y(t) = t²
    double y = 0.0;
    auto derivs = [](double x, const double* /*y*/, double* dydx) { dydx[0] = 2.0 * x; };

    int rc = openswmm::ode::integrate(&y, 1, 0.0, 3.0, 1e-8, 0.1, derivs);
    EXPECT_EQ(rc, 0);
    EXPECT_NEAR(y, 9.0, 1e-6);
}

TEST(OdeSolver, WorkerThreadsMatchMainThreadExactly) {
    // The integrator keeps its scratch arrays in a thread_local workspace, so
    // each worker allocates and tears down its own. Two things are checked
    // here: results must be bit-identical across threads (the workspace is
    // per-thread state, never shared), and the workspace teardown that runs at
    // thread exit must not fault -- a double free there would abort this test.
    // The teardown itself is only *measurable* out of process; the falsifier in
    // tests/manual/ode_workspace_leak does that.
    auto derivs = [](double /*x*/, const double* y, double* dydx) { dydx[0] = -y[0]; };

    double expected = 1.0;
    ASSERT_EQ(openswmm::ode::integrate(&expected, 1, 0.0, 1.0, 1e-6, 0.1, derivs), 0);

    constexpr int kThreads = 8;
    std::vector<double> results(kThreads, 0.0);
    std::vector<int> codes(kThreads, -1);
    std::vector<std::thread> pool;
    for (int i = 0; i < kThreads; ++i) {
        pool.emplace_back([&, i] {
            results[i] = 1.0;
            codes[i] = openswmm::ode::integrate(&results[i], 1, 0.0, 1.0, 1e-6, 0.1, derivs);
        });
    }
    for (auto& t : pool)
        t.join();

    for (int i = 0; i < kThreads; ++i) {
        EXPECT_EQ(codes[i], 0) << "thread " << i;
        EXPECT_DOUBLE_EQ(results[i], expected) << "thread " << i;
    }
}

// ============================================================================
// FindRoot basic tests
// ============================================================================

TEST(OdeSolver, PassiveComponentsLeaveTheControlledOnesBitIdentical) {
    // Two coupled states with two passive integrals riding along (#274: the
    // groundwater fluxes). The error norm and the step control look only at
    // the first n_err components, so the states must be bit-for-bit what the
    // two-equation system gives, and the passive components must carry the
    // integrals of their rates.
    auto rates = [](double, double* y, double* dydt) {
        dydt[0] = -0.7 * y[0] + 0.3 * y[1];
        dydt[1] = 0.2 * y[0] - 1.1 * y[1];
    };
    auto rates_with_passives = [&rates](double t, double* y, double* dydt) {
        rates(t, y, dydt);
        dydt[2] = y[0];  // integral of y0
        dydt[3] = -y[1]; // minus the integral of y1
    };
    double states[2] = {1.0, 0.5};
    double with_passives[4] = {1.0, 0.5, 0.0, 0.0};
    ASSERT_EQ(openswmm::ode::integrateCallable(states, 2, 0.0, 3.0, 1e-6, 0.5, rates),
              openswmm::ode::ODE_OK);
    ASSERT_EQ(openswmm::ode::integrateCallable(with_passives, 4, 2, 0.0, 3.0, 1e-6, 0.5,
                                               rates_with_passives),
              openswmm::ode::ODE_OK);
    EXPECT_EQ(states[0], with_passives[0]);
    EXPECT_EQ(states[1], with_passives[1]);

    // The passive integrals agree with a fully controlled 4-component run to
    // the integration tolerance (they take the same Cash-Karp stages; only
    // the step sequence differs).
    double controlled[4] = {1.0, 0.5, 0.0, 0.0};
    ASSERT_EQ(
        openswmm::ode::integrateCallable(controlled, 4, 0.0, 3.0, 1e-6, 0.5, rates_with_passives),
        openswmm::ode::ODE_OK);
    EXPECT_NEAR(with_passives[2], controlled[2], 1e-5);
    EXPECT_NEAR(with_passives[3], controlled[3], 1e-5);
    EXPECT_GT(with_passives[2], 0.0);
    EXPECT_LT(with_passives[3], 0.0);

    // n_err outside 1..n is refused before anything is touched.
    double untouched[4] = {1.0, 0.5, 0.0, 0.0};
    EXPECT_EQ(
        openswmm::ode::integrateCallable(untouched, 4, 0, 0.0, 3.0, 1e-6, 0.5, rates_with_passives),
        openswmm::ode::ODE_TOO_MANY);
    EXPECT_EQ(
        openswmm::ode::integrateCallable(untouched, 4, 5, 0.0, 3.0, 1e-6, 0.5, rates_with_passives),
        openswmm::ode::ODE_TOO_MANY);
    EXPECT_EQ(untouched[0], 1.0);
    EXPECT_EQ(untouched[2], 0.0);
}

TEST(FindRoot, NewtonSquareRoot) {
    // Find x such that x^2 - 2 = 0 → x = sqrt(2)
    double root = 1.5;
    auto func = [](double x, double* f, double* df) {
        *f = x * x - 2.0;
        *df = 2.0 * x;
    };
    int iters = openswmm::findroot::newton(0.1, 10.0, &root, 1e-10, func);
    EXPECT_GT(iters, 0);
    EXPECT_NEAR(root, std::sqrt(2.0), 1e-10);
}

TEST(FindRoot, RidderCubicRoot) {
    // Find x such that x^3 - 8 = 0 → x = 2
    auto func = [](double x) -> double { return x * x * x - 8.0; };
    double root = openswmm::findroot::ridder(0.0, 5.0, 1e-10, func);
    EXPECT_NEAR(root, 2.0, 1e-8);
}

TEST(FindRoot, NewtonLinearExact) {
    // f(x) = 2x - 6 = 0 → x = 3
    double root = 1.0;
    auto func = [](double x, double* f, double* df) {
        *f = 2.0 * x - 6.0;
        *df = 2.0;
    };
    int iters = openswmm::findroot::newton(0.0, 10.0, &root, 1e-12, func);
    EXPECT_GT(iters, 0);
    EXPECT_NEAR(root, 3.0, 1e-12);
}

TEST(FindRoot, RidderTrigRoot) {
    // Find x such that sin(x) = 0 near x = pi
    auto func = [](double x) -> double { return std::sin(x); };
    double root = openswmm::findroot::ridder(2.5, 3.8, 1e-10, func);
    EXPECT_NEAR(root, 3.14159265358979, 1e-8);
}

// ============================================================================
// Benchmark trajectory tests
//
// These tests load reference datasets from tests/benchmarks/manufactured/ and
// compare the solver output against analytical reference values.
//
// BENCHMARK_DATA_DIR is injected by CMake as an absolute path.
// If it is absent or the file is missing, the test is skipped rather than
// failing so that builds without the benchmark tree still pass.
// ============================================================================

#ifndef BENCHMARK_DATA_DIR
#define BENCHMARK_DATA_DIR ""
#endif

namespace {

struct OdeBenchRow {
    double t_s;
    double y_exact;
};
struct LogisticBenchRow {
    double t_s;
    double y_exact;
};
struct SIRBenchRow {
    double t_s;
    double S;
    double I;
    double R;
};

/**
 * @brief Load the simple comma-separated time seconds and exact scalar value reference.
 *
 * Skips empty and column-zero # lines, skips the first remaining line as header, converts the first
 * 2 comma tokens with stod and drops rows with too few columns. Extra columns are ignored; quoted
 * CSV/whitespace comments are not parsed. Numeric/allocation exceptions propagate and partial reads
 * have no separate status; input file is unchanged.
 *
 * @param[in] path Reference CSV filename borrowed for this synchronous read.
 * @return Owned rows, empty for open failure or no complete rows.
 */
static std::vector<OdeBenchRow> load_ode_bench(const std::string& path) {
    std::vector<OdeBenchRow> rows;
    std::ifstream in(path);
    if (!in.is_open())
        return rows;
    std::string line;
    bool header_seen = false;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        if (!header_seen) {
            header_seen = true;
            continue;
        }
        // columns: t_s, y_exact
        std::istringstream ss(line);
        std::string tok;
        double vals[2] = {};
        int col = 0;
        while (std::getline(ss, tok, ',') && col < 2)
            vals[col++] = std::stod(tok);
        if (col >= 2)
            rows.push_back({vals[0], vals[1]});
    }
    return rows;
}

/**
 * @brief Load the simple comma-separated time seconds and exact logistic state reference.
 *
 * Skips empty and column-zero # lines, skips the first remaining line as header, converts the first
 * 2 comma tokens with stod and drops rows with too few columns. Extra columns are ignored; quoted
 * CSV/whitespace comments are not parsed. Numeric/allocation exceptions propagate and partial reads
 * have no separate status; input file is unchanged.
 *
 * @param[in] path Reference CSV filename borrowed for this synchronous read.
 * @return Owned rows, empty for open failure or no complete rows.
 */
static std::vector<LogisticBenchRow> load_logistic_bench(const std::string& path) {
    std::vector<LogisticBenchRow> rows;
    std::ifstream in(path);
    if (!in.is_open())
        return rows;
    std::string line;
    bool header_seen = false;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        if (!header_seen) {
            header_seen = true;
            continue;
        }
        std::istringstream ss(line);
        std::string tok;
        double vals[2] = {};
        int col = 0;
        while (std::getline(ss, tok, ',') && col < 2)
            vals[col++] = std::stod(tok);
        if (col >= 2)
            rows.push_back({vals[0], vals[1]});
    }
    return rows;
}

/**
 * @brief Load the simple comma-separated time seconds and exact S/I/R states reference.
 *
 * Skips empty and column-zero # lines, skips the first remaining line as header, converts the first
 * 4 comma tokens with stod and drops rows with too few columns. Extra columns are ignored; quoted
 * CSV/whitespace comments are not parsed. Numeric/allocation exceptions propagate and partial reads
 * have no separate status; input file is unchanged.
 *
 * @param[in] path Reference CSV filename borrowed for this synchronous read.
 * @return Owned rows, empty for open failure or no complete rows.
 */
static std::vector<SIRBenchRow> load_sir_bench(const std::string& path) {
    std::vector<SIRBenchRow> rows;
    std::ifstream in(path);
    if (!in.is_open())
        return rows;
    std::string line;
    bool header_seen = false;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        if (!header_seen) {
            header_seen = true;
            continue;
        }
        std::istringstream ss(line);
        std::string tok;
        double vals[4] = {};
        int col = 0;
        while (std::getline(ss, tok, ',') && col < 4)
            vals[col++] = std::stod(tok);
        if (col >= 4)
            rows.push_back({vals[0], vals[1], vals[2], vals[3]});
    }
    return rows;
}

} // namespace

// ODE exponential-decay grid walk against manufactured benchmark.
//
// integrate() is called across successive sub-intervals; the endpoint value is
// compared against y(t) = exp(-0.5*t) at each reference grid point.
TEST(OdeSolver, ExponentialDecayTrajectory) {
    std::string path =
        std::string(BENCHMARK_DATA_DIR) + "/manufactured/odesolve-exponential-decay/reference.csv";

    auto rows = load_ode_bench(path);
    if (rows.empty()) {
        GTEST_SKIP() << "Benchmark data not found: " << path;
    }

    auto derivs = [](double /*x*/, const double* y, double* dydx) { dydx[0] = -0.5 * y[0]; };

    double y = 1.0;
    double max_err = 0.0, sum_sq = 0.0;
    double prev_t = rows[0].t_s; // t=0; y(0)=1 matches reference

    for (size_t i = 1; i < rows.size(); ++i) {
        int rc = openswmm::ode::integrate(&y, 1, prev_t, rows[i].t_s, 1e-6, 0.1, derivs);
        ASSERT_EQ(rc, 0) << "ODE integrator failed at t=" << rows[i].t_s;

        double err = std::abs(y - rows[i].y_exact);
        max_err = std::max(max_err, err);
        sum_sq += err * err;
        prev_t = rows[i].t_s;
    }

    ASSERT_GE(rows.size(), 2u) << "benchmark CSV must have at least one data row";
    double rms_err = std::sqrt(sum_sq / static_cast<double>(rows.size() - 1));
    EXPECT_LT(max_err, 1e-5) << "ODE exponential-decay max error " << max_err
                             << " exceeds 1e-5 tolerance (benchmark: " << path << ")";
    EXPECT_LT(rms_err, 1e-6) << "ODE exponential-decay RMS error " << rms_err
                             << " exceeds 1e-6 tolerance";
}

// Logistic growth ODE trajectory against manufactured benchmark.
//
// Integrates dy/dt = 0.5*y*(1-y) from y(0)=0.1 across successive sub-intervals
// and compares against y(t) = 1/(1+9*exp(-0.5*t)).
// RK45 with eps=1e-6 should deliver global error well below 1e-4 on this smooth
// nonlinear trajectory; any larger deviation indicates an integrator regression.
TEST(OdeSolver, LogisticGrowthTrajectory) {
    std::string path =
        std::string(BENCHMARK_DATA_DIR) + "/manufactured/odesolve-logistic-growth/reference.csv";

    auto rows = load_logistic_bench(path);
    if (rows.empty()) {
        GTEST_SKIP() << "Benchmark data not found: " << path;
    }

    auto derivs = [](double /*x*/, const double* y, double* dydx) {
        dydx[0] = 0.5 * y[0] * (1.0 - y[0]);
    };

    double y = rows[0].y_exact; // 0.1
    double max_err = 0.0;
    double prev_t = rows[0].t_s; // t=0

    for (size_t i = 1; i < rows.size(); ++i) {
        int rc = openswmm::ode::integrate(&y, 1, prev_t, rows[i].t_s, 1e-6, 0.1, derivs);
        ASSERT_EQ(rc, 0) << "ODE integrator failed at t=" << rows[i].t_s;

        double err = std::abs(y - rows[i].y_exact);
        max_err = std::max(max_err, err);
        prev_t = rows[i].t_s;
    }

    EXPECT_LT(max_err, 1e-4) << "ODE logistic-growth max error " << max_err
                             << " exceeds 1e-4 tolerance (benchmark: " << path << ")";
}

// SIR epidemic ODE — invariant, phase-plane, and qualitative dynamics.
//
// Tests the 3-variable coupled ODE path of integrate(), which all prior ODE
// tests bypass (they pass n=1).  Three mathematically exact properties are
// checked without needing a reference CSV:
//
//   1. Conservation: S(t) + I(t) + R(t) = N = 1, exact from ODE structure.
//   2. Phase-plane: S = S0 * exp(-R0 * R), derived from dS/dR = -R0*S.
//   3. Qualitative dynamics: S decreasing, R increasing, epidemic peak occurs,
//      S_final < herd-immunity threshold gamma/beta.
//
// These three checks together verify that the coupling terms, the signs, and
// the multi-variable step rejection logic are all correct.  They are sensitive
// to bugs that a trajectory comparison might miss (e.g. a wrong beta/gamma
// ratio that still produces a plausible-looking curve).
TEST(OdeSolver, SIREpidemicInvariantsAndDynamics) {
    const double beta = 0.3;
    const double gamma_rate = 0.1;
    const double R0_basic = beta / gamma_rate; // = 3.0
    const double N = 1.0;

    double y[3] = {0.99, 0.01, 0.0}; // [S, I, R]
    const double S0 = y[0];

    auto sir_rhs = [&](double /*t*/, const double* y, double* dydx) {
        const double force = beta * y[0] * y[1] / N;
        dydx[0] = -force;
        dydx[1] = force - gamma_rate * y[1];
        dydx[2] = gamma_rate * y[1];
    };

    double max_conserv_err = 0.0;
    double max_phase_err = 0.0;
    double prev_I = y[1];
    bool peak_seen = false;

    // Run to t=120: with R0=3, γ=0.1 the epidemic peaks near t=30 and I drops
    // below 1% only after t≈80 (recovery period 1/γ=10 units).
    for (int step = 0; step < 120; ++step) {
        const double t = static_cast<double>(step);
        int rc = openswmm::ode::integrate(y, 3, t, t + 1.0, 1e-6, 0.1, sir_rhs);
        ASSERT_EQ(rc, 0) << "ODE integrator failed at t=" << t;

        // 1. Conservation invariant (machine-precision expectation)
        max_conserv_err = std::max(max_conserv_err, std::abs(y[0] + y[1] + y[2] - N));

        // 2. Phase-plane relationship S = S0 * exp(-R0 * R)
        max_phase_err = std::max(max_phase_err, std::abs(y[0] - S0 * std::exp(-R0_basic * y[2])));

        // 3a. Epidemic peak detection
        if (y[1] < prev_I)
            peak_seen = true;
        prev_I = y[1];
    }

    // 1. Conservation to near machine epsilon
    EXPECT_LT(max_conserv_err, 1e-10)
        << "SIR conservation S+I+R violated: max |S+I+R-1| = " << max_conserv_err;

    // 2. Phase-plane trajectory consistent with exact dS/dR = -R0*S
    EXPECT_LT(max_phase_err, 1e-4)
        << "SIR phase-plane S=S0*exp(-R0*R) max error = " << max_phase_err;

    // 3b. Epidemic peak occurred (I went up then came down)
    EXPECT_TRUE(peak_seen) << "Epidemic peak (dI/dt=0) not observed over [0,120]";

    // 3c. Herd immunity overshoot: final S below gamma/beta threshold
    EXPECT_LT(y[0], gamma_rate / beta)
        << "S(120) = " << y[0] << " should be below herd-immunity threshold " << gamma_rate / beta;

    // 3d. Epidemic resolved: I small at t=120
    EXPECT_LT(y[1], 1e-2) << "I(120) = " << y[1] << " should be near zero at end of epidemic";
}

// SIR epidemic trajectory comparison against Flash-X-generated reference.
// Skipped when reference.csv has fewer than 2 rows (populated through t=120).
// See tests/benchmarks/manufactured/odesolve-sir-epidemic/provenance.yaml
// for the generation methodology (Flash-X CashKarp45, eFrac=1e-12).
TEST(OdeSolver, SIRTrajectoryMatchesBenchmark) {
    std::string path =
        std::string(BENCHMARK_DATA_DIR) + "/manufactured/odesolve-sir-epidemic/reference.csv";

    auto rows = load_sir_bench(path);
    if (rows.size() < 2) {
        GTEST_SKIP() << "SIR reference trajectory not yet populated: " << path;
    }

    const double beta = 0.3;
    const double gamma_rate = 0.1;
    const double N = 1.0;

    double y[3] = {rows[0].S, rows[0].I, rows[0].R};

    auto sir_rhs = [&](double /*t*/, const double* y, double* dydx) {
        const double force = beta * y[0] * y[1] / N;
        dydx[0] = -force;
        dydx[1] = force - gamma_rate * y[1];
        dydx[2] = gamma_rate * y[1];
    };

    double max_err_S = 0.0, max_err_I = 0.0, max_err_R = 0.0;
    double prev_t = rows[0].t_s;

    for (size_t i = 1; i < rows.size(); ++i) {
        int rc = openswmm::ode::integrate(y, 3, prev_t, rows[i].t_s, 1e-6, 0.1, sir_rhs);
        ASSERT_EQ(rc, 0) << "ODE integrator failed at t=" << rows[i].t_s;

        max_err_S = std::max(max_err_S, std::abs(y[0] - rows[i].S));
        max_err_I = std::max(max_err_I, std::abs(y[1] - rows[i].I));
        max_err_R = std::max(max_err_R, std::abs(y[2] - rows[i].R));
        prev_t = rows[i].t_s;
    }

    EXPECT_LT(max_err_S, 1e-3) << "SIR S max error " << max_err_S << " (benchmark: " << path << ")";
    EXPECT_LT(max_err_I, 1e-3) << "SIR I max error " << max_err_I;
    EXPECT_LT(max_err_R, 1e-3) << "SIR R max error " << max_err_R;
}

TEST(OdeSolver, TypedCallbackPreservesErasedValuesAndEveryEvaluation) {
    for (int n : {1, 2, 7})
        for (bool reverse : {false, true}) {
            std::vector<double> typed(n, 1.), erased = typed, typed_trace, erased_trace;
            auto callback = [n](std::vector<double>& trace) {
                return [n, &trace](double t, const double* y, double* dy) {
                    trace.push_back(t);
                    for (int i = 0; i < n; ++i)
                        trace.push_back(y[i]);
                    for (int i = 0; i < n; ++i)
                        dy[i] = -.03 * (i + 1) * y[i] * y[i] + .001 * y[(i + 1) % n] + .0001 * t;
                };
            };
            auto typed_rhs = callback(typed_trace);
            openswmm::ode::DerivFunc erased_rhs = callback(erased_trace);
            const double end = reverse ? -.5 : 25.;
            const int a =
                openswmm::ode::integrateCallable(typed.data(), n, 0., end, 1e-10, end, typed_rhs);
            const int b =
                openswmm::ode::integrate(erased.data(), n, 0., end, 1e-10, end, erased_rhs);
            EXPECT_EQ(a, openswmm::ode::ODE_OK);
            EXPECT_EQ(a, b);
            EXPECT_EQ(0, std::memcmp(typed.data(), erased.data(), n * sizeof(double)));
            ASSERT_EQ(typed_trace.size(), erased_trace.size());
            EXPECT_EQ(0, std::memcmp(typed_trace.data(), erased_trace.data(),
                                     typed_trace.size() * sizeof(double)));
        }
    auto stiff = [](double, const double* y, double* dy) { dy[0] = -100 * y[0]; };
    double typed = 1., erased = 1.;
    const int a =
        openswmm::ode::integrateCallable(&typed, 1, 1e20, 1e20 + 1e6, 1e-10, 1000., stiff);
    const int b = openswmm::ode::integrate(&erased, 1, 1e20, 1e20 + 1e6, 1e-10, 1000., stiff);
    EXPECT_EQ(a, openswmm::ode::ODE_MAX_STEPS);
    EXPECT_EQ(a, b);
    EXPECT_EQ(0, std::memcmp(&typed, &erased, sizeof(double)));
    EXPECT_DOUBLE_EQ(typed, 1.);
    for (bool concrete : {false, true}) {
        int evaluations = 0;
        auto throws = [&](double, const double* y, double* dy) {
            if (++evaluations == 3)
                throw std::runtime_error("ODE test refusal");
            dy[0] = -y[0];
        };
        double value = 2.;
        EXPECT_THROW(
            {
                if (concrete)
                    openswmm::ode::integrateCallable(&value, 1, 0., 1., 1e-8, 1., throws);
                else
                    openswmm::ode::integrate(&value, 1, 0., 1., 1e-8, 1., throws);
            },
            std::runtime_error);
        EXPECT_DOUBLE_EQ(value, 2.);
        EXPECT_EQ(evaluations, 3);
    }
}

// integrateScalar is integrate() with n == 1 and the state in locals. Over a
// sweep of runoff ponded-depth problems (the equation RunoffSolver solves),
// it must return the same code, the same final state and evaluate the
// derivative at exactly the same points, bit for bit.
TEST(OdeSolver, ScalarMatchesIntegrateBitForBit) {
    constexpr double MEXP = 1.6666667;
    int cases = 0;
    for (double inflow : {0.0, 1e-7, 3.3e-6, 2.1e-5, -4e-6})
        for (double alpha : {0.0, 0.07, 1.9, 35.0})
            for (double dstore : {0.0, 0.004, 0.0125})
                for (double depth : {0.0, 0.004, 0.03, 0.2})
                    for (double dt : {1.0, 60.0, 3600.0}) {
                        std::vector<double> scalar_trace, array_trace;
                        auto rhs = [&](std::vector<double>& trace) {
                            return [&trace, inflow, alpha, dstore](double, const double* d,
                                                                   double* dddt) {
                                trace.push_back(*d);
                                const double rx = *d - dstore;
                                *dddt = inflow - ((rx > 0.0) ? alpha * std::pow(rx, MEXP) : 0.0);
                            };
                        };
                        double ys = depth, ya = depth;
                        const int a = openswmm::ode::integrateScalar(&ys, 0.0, dt, 0.0001, dt,
                                                                     rhs(scalar_trace));
                        const int b = openswmm::ode::integrateCallable(&ya, 1, 0.0, dt, 0.0001, dt,
                                                                       rhs(array_trace));
                        ASSERT_EQ(a, b);
                        ASSERT_EQ(0, std::memcmp(&ys, &ya, sizeof(double)));
                        ASSERT_EQ(scalar_trace.size(), array_trace.size());
                        ASSERT_EQ(0, std::memcmp(scalar_trace.data(), array_trace.data(),
                                                 scalar_trace.size() * sizeof(double)));
                        ++cases;
                    }
    EXPECT_EQ(cases, 5 * 4 * 3 * 4 * 3);

    // Exhausted steps leave the state alone, as integrate() does.
    auto stiff = [](double, const double* y, double* dy) { dy[0] = -100 * y[0]; };
    double scalar = 1., array = 1.;
    const int a = openswmm::ode::integrateScalar(&scalar, 1e20, 1e20 + 1e6, 1e-10, 1000., stiff);
    const int b = openswmm::ode::integrate(&array, 1, 1e20, 1e20 + 1e6, 1e-10, 1000., stiff);
    EXPECT_EQ(a, openswmm::ode::ODE_MAX_STEPS);
    EXPECT_EQ(a, b);
    EXPECT_EQ(0, std::memcmp(&scalar, &array, sizeof(double)));

    // A throwing derivative propagates and leaves the state alone.
    int evaluations = 0;
    auto throws = [&](double, const double* y, double* dy) {
        if (++evaluations == 3)
            throw std::runtime_error("ODE test refusal");
        dy[0] = -y[0];
    };
    double value = 2.;
    EXPECT_THROW(openswmm::ode::integrateScalar(&value, 0., 1., 1e-8, 1., throws),
                 std::runtime_error);
    EXPECT_DOUBLE_EQ(value, 2.);
    EXPECT_EQ(evaluations, 3);
}
