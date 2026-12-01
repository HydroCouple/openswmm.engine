/**
 * @file test_rom_coverage.cpp
 * @brief PR 10 — ROM uncertainty bands vs brute-force Monte Carlo (fixes:
 *        credibility). Validates the composite effect of reform PRs 4–9.
 *
 * Reference: 21 deterministic engine runs (no ROM) with Manning's n globally
 * scaled by the LHS strata midpoints of ±20% — the same parameter prior the
 * ROM samples — giving empirical head quantiles per (node, report time).
 * ROM run: identical network, `1D MANNINGS_N 0.20`, M = 50.
 *
 * Assertions (thresholds tightened from the first measured run; the measured
 * values are documented next to each assertion):
 *   (a) coverage — ROM [q05, q95] contains the MC median at report times
 *       t > 60 s for at least the stated fraction of (node, time) samples;
 *   (b) width ratio — ROM (q95−q05) vs MC (q95−q05) stays within the stated
 *       band wherever the MC width is resolvable (> 1e-6 m).
 *
 * Runtime: 22 engine runs on a 6-node network over 4 h — ~10 s total.
 *
 * STATUS 2026-10-05 (PR P8): the fixture was redesigned and the test is GREEN.
 *          From 2026-08-04 to 2026-10-05 it was deliberately red: its 100 m
 *          conduits gave the dominant mode tau_0 = 1/(lambda_0*K1d) ~ 10 h
 *          (15 h before the computeK1d PHI fix), so a 1 h window sampled 9%
 *          of the saturated band and reported a ~15x-narrow ratio that was a
 *          spin-up artefact, not a ROM defect (P4 root cause). The old
 *          0.676/1.251/1.610 reference was never reproducible on either base.
 *
 *          P8 changed ONE geometric parameter, conduit length 100 m -> 10 m
 *          (tau_0 = 0.85 h, measured in-run from the basis eigenvalue and the
 *          K1d actually used), and samples the second half of a 4 h window
 *          (90% saturated at its start, 99% at its end). Everything else --
 *          slope per conduit, diameter, inflow, prior, M -- is the original.
 *          The old geometry is kept as an ungated spin-up DEMONSTRATION
 *          (RomCoverage.SpinUpDemonstrationOldGeometry) so the lesson stays
 *          executable.
 *
 *          WHAT THE SATURATED REGIME SHOWS (measured, VALIDATION.md "P8"):
 *          member coverage 0.94 (nominal 0.905) and width ratio 1.75 / 1.96 /
 *          2.14 -- the free-surface Manning channel OVER-predicts the band by
 *          ~2x at saturation. This is the conveyance-sensitivity
 *          over-prediction already recorded for 2D (W3, 1.43x) and in the
 *          PR-10 record (1.25x), now measured cleanly in 1D. Nothing here was
 *          tuned to pass: the standing [0.5, 2.0] median bound is kept and the
 *          measured 1.96 sits just under it; a deeper inflow (DWF 0.3) reads
 *          2.06 and would fail it. That is reported, not hidden. C1's floor
 *          (member coverage >= 0.80) is one-sided and cannot catch an
 *          over-wide band; the checklist carries that as an open decision.
 *
 *          Fixture knobs (env): P8_LEN, P8_DROP, P8_DIAM, P8_DWF, P8_INIT,
 *          P8_WINDOW_H. Defaults are the committed fixture.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <map>
#include <string>
#include <vector>

#include "openswmm/engine/openswmm_engine.h"
#include "core/SWMMEngine.hpp"
#include "uncertainty/SpectralROM1D.hpp"
#include "mc_quantiles.hpp"

#if defined(_WIN32)
#  include <process.h>   // _getpid
#  define getpid _getpid
#else
#  include <unistd.h>    // getpid
#endif

namespace {

// ============================================================================
// Fixture network — the Phase-9 chain (J1..J5 → O1), 10-minute run.
// ============================================================================

constexpr double kBaseRoughness = 0.013;
constexpr double kPert          = 0.20;   // ±20% Manning prior (both MC and ROM)
constexpr int    kMcRuns        = 21;
constexpr double kRoutingStep   = 30.0;   // s
constexpr double kReportStep    = 60.0;   // s
constexpr double kEndTime       = 3600.0; // s (sampling window)

// P8 fixture knobs (env, defaults = the committed fixture). Used to search
// for a geometry whose dominant modal time constant fits the window; see the
// "[RomCoverage-fixture]" printout and VALIDATION.md "P8".
inline double envD(const char* n, double d) { const char* v = std::getenv(n); return (v && *v) ? std::atof(v) : d; }

// H17 step 4: coverage / width per band validity flag, printed per cell.
struct FlagScore { int n = 0; double cov = 0.0; std::vector<double> ratios; };
inline void printFlagScores(const char* cell, std::map<int, FlagScore>& fs) {
    for (auto& [f, sc] : fs) {
        if (sc.n == 0) continue;
        double wmed = -1.0;
        if (!sc.ratios.empty()) {
            std::sort(sc.ratios.begin(), sc.ratios.end());
            wmed = sc.ratios[sc.ratios.size() / 2];
        }
        std::printf("[H17-flag] %-28s %-13s samples=%4d member-coverage=%.3f width-med=%.3f\n", cell,
                    f < 0 ? "?" : openswmm::SWMMEngine::rom1dBandFlagName(static_cast<std::uint8_t>(f)),
                    sc.n, sc.cov / sc.n, wmed);
    }
}
inline int flagAt(const std::map<std::string, std::vector<int>>& m, const std::string& nm, std::size_t k) {
    auto it = m.find(nm);
    return (it != m.end() && k < it->second.size()) ? it->second[k] : -1;
}
static double kP8Len   = envD("P8_LEN",   10.0);  // conduit length (m) -- P8: 10 m (was 100 m, tau0 10 h)
static double kP8Drop  = envD("P8_DROP",   5.0);  // invert drop per conduit (m)
static double kP8Diam  = envD("P8_DIAM",   1.0);  // conduit diameter (m)
static double kP8Dwf   = envD("P8_DWF",    0.1);  // J1 dry-weather inflow (CMS)
static double kP8Init  = envD("P8_INIT",   0.10); // initial depth (m)
static double kP8Win   = envD("P8_WINDOW_H", 4.0) * 3600.0; // sampling window (s); END_TIME = window + 5 min

std::string fixtureInp(double rough_mult, bool with_rom) {
    char rough[32];
    std::snprintf(rough, sizeof(rough), "%.9f", kBaseRoughness * rough_mult);
    std::string inp = R"([TITLE]
ROM vs MC coverage validation (PR 10)

[OPTIONS]
FLOW_UNITS           CMS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2025
START_TIME           00:00:00
REPORT_START_DATE    01/01/2025
REPORT_START_TIME    00:00:00
END_DATE             01/01/2025
END_TIME             END_HHMM
REPORT_STEP          00:01:00
ROUTING_STEP         0:00:30
MIN_SURFAREA         1.0
MAX_TRIALS           8
HEAD_TOLERANCE       0.005
MINIMUM_STEP         0.5
THREADS              1

)";
    {
        const int end_min = static_cast<int>(kP8Win / 60.0) + 5;
        char hhmm[16];
        std::snprintf(hhmm, sizeof hhmm, "%02d:%02d:00", end_min / 60, end_min % 60);
        const auto ep = inp.find("END_HHMM");
        if (ep != std::string::npos) inp.replace(ep, 8, hhmm);
        std::ostringstream g;
        g << std::setprecision(10);
        g << "[JUNCTIONS]\n;;Name  Elevation  MaxDepth  InitDepth  SurDepth  Aponded\n";
        for (int i = 1; i <= 5; ++i)
            g << "J" << i << "  " << (100.0 - kP8Drop * (i - 1)) << "  5  " << kP8Init << "  0  0\n";
        g << "\n[OUTFALLS]\n;;Name  Elevation  Type  Stage  Gated\nO1  "
          << (100.0 - kP8Drop * 5) << "  FREE  NO\n\n";
        g << "[CONDUITS]\n;;Name  From  To   Length  Roughness  InOffset  OutOffset  InitFlow  MaxFlow\n";
        for (int i = 1; i <= 4; ++i)
            g << "C" << i << "  J" << i << "  J" << (i + 1) << "  " << kP8Len << "  ROUGH  0  0  0  0\n";
        g << "C5  J5  O1  " << kP8Len << "  ROUGH  0  0  0  0\n\n";
        g << "[XSECTIONS]\n;;Link  Shape    Geom1  Geom2  Geom3  Geom4  Barrels\n";
        for (int i = 1; i <= 5; ++i)
            g << "C" << i << "  CIRCULAR  " << kP8Diam << "  0  0  0  1\n";
        g << "\n[DWF]\n;;Node  Constituent  Baseline  Patterns\nJ1  FLOW  " << kP8Dwf << "\n\n";
        inp += g.str();
    }
    inp += R"(
[REPORT]
INPUT      NO
CONTINUITY YES
FLOWSTATS  YES
CONTROLS   NO
SUBCATCHMENTS NONE
NODES      ALL
LINKS      ALL
)";
    if (with_rom) {
        inp += "\n[UNCERTAINTY]\n1D  MANNINGS_N  0.20\n";
    }
    // Substitute all ROUGH placeholders.
    std::string::size_type pos;
    while ((pos = inp.find("ROUGH")) != std::string::npos)
        inp.replace(pos, 5, rough);
    return inp;
}

// ============================================================================
// Engine run helpers
// ============================================================================

struct RunResult {
    // heads[node_name][report_index] — deterministic head at report times
    std::map<std::string, std::vector<double>> heads;
    // ROM quantiles (ROM run only), same indexing
    std::map<std::string, std::vector<double>> q05, q50, q95;
    std::map<std::string, std::vector<int>> flag;   // H17 step 4 band validity flag (ROM run)
    std::vector<double> times;   // report times (s), aligned with the vectors
    bool ok = false;
    double lambda0 = 0.0, k1d = 0.0;   // P8: dominant eigenvalue and last K1d (ROM run only)
};

RunResult runCase(const std::string& inp_text, const char* tag, bool with_rom,
                   double end_time_s = kEndTime, double report_step_s = kReportStep,
                   bool phase_enabled = true) {
    RunResult out;
    // Per-process prefix to avoid collisions under parallel ctest -j.
    const std::string pfx = "/tmp/rom_cov_" + std::to_string(getpid()) + "_" + tag;
    const std::string inp_path = pfx + ".inp";
    const std::string rpt_path = pfx + ".rpt";
    {
        std::ofstream f(inp_path);
        // H17_ROUTING=FV runs every fixture (MC members and ROM) under the
        // explicit finite-volume solver instead of dynamic wave.
        std::string txt = inp_text;
        if (const char* r = std::getenv("H17_ROUTING")) {
            const std::string key = "FLOW_ROUTING         DYNWAVE";
            const auto pos = txt.find(key);
            if (pos != std::string::npos) txt.replace(pos, key.size(), std::string("FLOW_ROUTING         ") + r);
        }
        // H18 risk 4: H18_ROUTING_STEP=h:mm:ss reruns a fixture at another
        // routing step (the inertial cap of the conductance depends on dt).
        if (const char* r = std::getenv("H18_ROUTING_STEP")) {
            const std::string key = "ROUTING_STEP         0:00:30";
            const auto pos = txt.find(key);
            if (pos != std::string::npos) txt.replace(pos, key.size(), std::string("ROUTING_STEP         ") + r);
        }
        f << txt;
    }

    SWMM_Engine handle = swmm_engine_create();
    if (!handle) return out;
    auto cleanup = [&]() {
        swmm_engine_end(handle);
        swmm_engine_close(handle);
        swmm_engine_destroy(handle);
        std::remove(inp_path.c_str());
        std::remove(rpt_path.c_str());
        std::remove((rpt_path.substr(0, rpt_path.size() - 4) + ".uncertainty.csv").c_str());
    };

    if (swmm_engine_open(handle, inp_path.c_str(), rpt_path.c_str(), nullptr, nullptr) != 0) {
        cleanup();
        return out;
    }
    // PR H11: the off switch must be flipped in the open()->initialize()
    // window -- buildROM1D() (which copies the engine's phase config into
    // the ROM's own copy) runs inside initialize(). Inert when with_rom is
    // false (no [UNCERTAINTY] section, no ROM ever built).
    if (!phase_enabled) {
        static_cast<openswmm::SWMMEngine*>(handle)->rom1dPhaseConfig().enabled = false;
    }
        if (const char* q = std::getenv("H17_QSR")) static_cast<openswmm::SWMMEngine*>(handle)->rom1dQuasiStatic() = std::atoi(q) != 0;
    if (swmm_engine_initialize(handle) != 0 ||
        swmm_engine_start(handle, 0) != 0) {
        cleanup();
        return out;
    }

    auto* eng = static_cast<openswmm::SWMMEngine*>(handle);
    const auto& ctx = eng->context();
    const int n_nodes = static_cast<int>(ctx.nodes.head.size());

    // Junction indices by name (J1..J5); outfall excluded.
    std::map<std::string, int> node_idx;
    for (int i = 0; i < n_nodes; ++i) {
        std::string nm = ctx.node_names.name_of(i);
        if (!nm.empty() && nm[0] == 'J') node_idx[nm] = i;
    }

    const auto* rom = with_rom ? eng->rom1d() : nullptr;
    // H5b recalibration knobs (env; defaults = the shipped H5 dials). Read by
    // computeSurchargeAlpha() every step, so setting them here is sufficient.
    if (with_rom) {
        // H14: Froude-gated directional operator; H14_DIRECTIONAL=0 restores the
        // symmetric (pre-H14) operator for A/B measurement.
        if (const char* v = std::getenv("H17_FLOW_SOURCE")) eng->rom1dFlowSource() = std::atoi(v) != 0;
        if (const char* v = std::getenv("H14_DIRECTIONAL")) eng->rom1dDirectionalConfig().enabled = std::atoi(v) != 0;
        if (const char* v = std::getenv("H14_FR_LO")) eng->rom1dDirectionalConfig().fr_lo = std::atof(v);
        if (const char* v = std::getenv("H14_FR_HI")) eng->rom1dDirectionalConfig().fr_hi = std::atof(v);
        if (const char* v = std::getenv("H14_DROP")) eng->rom1dDirectionalConfig().use_drop = std::atoi(v) != 0;
        auto& scfg = eng->rom1dSurchargeConfig();
        if (const char* v = std::getenv("H5B_ALPHA_SURCHARGED")) scfg.alpha_surcharged = std::atof(v);
        if (const char* v = std::getenv("H5B_ALPHA_FREE"))       scfg.alpha_free       = std::atof(v);
        if (const char* v = std::getenv("H5B_RAMP_LO"))     scfg.ramp_lo     = std::atof(v);
        if (const char* v = std::getenv("H5B_RAMP_HI"))     scfg.ramp_hi     = std::atof(v);
    }

    // Track engine time via the elapsed value the API returns (days; 0 at
    // the final step). The engine may sub-step internally, so a step counter
    // would misreport time. Sample whenever a report boundary is crossed —
    // that is also when the engine has just refreshed the ROM quantiles.
    // The fixture END_TIME (12 min) deliberately exceeds the sampling window
    // (10 min): the loop exits at kEndTime during normal stepping and never
    // reaches the engine's final-boundary stepping, which can stall on
    // sub-second time snapping (see the OADate rounding note in .memory).
    double elapsed = 1.0;
    double t_prev = 0.0;
    int guard = 0, stalled = 0;
    while (elapsed != 0.0 && guard < 20000) {
        if (swmm_engine_step(handle, &elapsed) != 0) break;
        ++guard;
        const double t_now = (elapsed > 0.0) ? elapsed * 86400.0 : end_time_s;
        stalled = (t_now - t_prev < 1e-9) ? stalled + 1 : 0;
        if (stalled > 200) break;   // no time progress — bail with what we have

        // Report boundaries crossed in (t_prev, t_now]
        for (double b = std::floor(t_prev / report_step_s + 1.0) * report_step_s;
             b <= t_now + 1e-6; b += report_step_s) {
            if (b > end_time_s + 1e-6) break;
            out.times.push_back(b);
            for (const auto& [nm, ui] : node_idx) {
                out.heads[nm].push_back(ctx.nodes.head[static_cast<std::size_t>(ui)]);
                if (rom && rom->is_ready() &&
                    ui < static_cast<int>(rom->full_to_active.size())) {
                    const int ai = rom->full_to_active[static_cast<std::size_t>(ui)];
                    if (ai >= 0) {
                        out.q05[nm].push_back(rom->q05[static_cast<std::size_t>(ai)]);
                        out.q50[nm].push_back(rom->q50[static_cast<std::size_t>(ai)]);
                        out.q95[nm].push_back(rom->q95[static_cast<std::size_t>(ai)]);
                        const auto& fl = eng->rom1dBandFlags();
                        out.flag[nm].push_back(static_cast<std::size_t>(ai) < fl.size()
                                               ? fl[static_cast<std::size_t>(ai)] : -1);
                    }
                }
            }
        }
        t_prev = t_now;
        if (t_now >= end_time_s) break;
    }
    // Require a non-trivial number of report samples so later indexing is safe.
    // The exact count depends on the engine's adaptive stepping, but every
    // run must produce the same count for the MC-vs-ROM comparison to index
    // correctly. We verify cross-run consistency in the test body by
    // comparing all MC times vectors against the ROM's.
    out.ok = !out.times.empty();
    if (out.ok) {
        // For ROM runs, verify quantile vectors are complete per junction.
        const std::size_t n = out.times.size();
        for (const auto& [nm, _] : out.heads) {
            if (out.q05.count(nm) && out.q05[nm].size() != n)
                out.ok = false;
        }
    }
    // P8: modal time-constant diagnostics (ROM run only). The dominant mode's
    // tau_0 = 1/(lambda_0 * K1d) must fit the sampling window, else the test
    // measures spin-up, not the band (the P4 root cause).
    if (rom && rom->basis && !rom->basis->eigenvalues.empty()) {
        // H18: rates are per mode (1/s); report the slowest as lambda0 with K1d = 1.
        const auto& rates = eng->rom1dModeRates();
        out.lambda0 = rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end());
        out.k1d     = 1.0;
        if (std::getenv("H5B_TRACE")) {
            const auto& a = eng->rom1dAlphaBuffer();
            std::printf("[H5b-alpha] end-of-run alpha per active node:");
            for (double v : a) std::printf(" %.3f", v);
            std::printf("\n");
        }
    }
    if (rom) std::printf("[L1d] %s split_steps=%ld max_k=%d fallbacks=%ld\n", tag, eng->rom1dFlowSplit().split_steps, eng->rom1dFlowSplit().max_k, eng->rom1dFlowSplit().fallbacks);
    cleanup();
    return out;
}

}  // namespace

// ============================================================================
// The validation test
// ============================================================================

TEST(RomCoverage, BandsBracketBruteForceMonteCarlo) {
    // --- Reference: 21 deterministic runs at the LHS strata midpoints -------
    // mult_i = 0.8 + (i + 0.5)/21 * 0.4 — the same ±20% uniform prior the
    // ROM's internal design stratifies.
    std::vector<RunResult> mc(kMcRuns);
    for (int i = 0; i < kMcRuns; ++i) {
        const double mult =
            (1.0 - kPert) + (static_cast<double>(i) + 0.5) / kMcRuns * 2.0 * kPert;
        const std::string tag = "mc" + std::to_string(i);
        mc[static_cast<std::size_t>(i)] =
            runCase(fixtureInp(mult, /*with_rom=*/false), tag.c_str(), false, kP8Win);
        ASSERT_TRUE(mc[static_cast<std::size_t>(i)].ok) << "MC run " << i << " failed";
    }

    // --- ROM run -------------------------------------------------------------
    RunResult rom = runCase(fixtureInp(1.0, /*with_rom=*/true), "rom", true, kP8Win);
    ASSERT_TRUE(rom.ok) << "ROM run failed";
    ASSERT_FALSE(rom.q05.empty()) << "ROM produced no quantiles";
    {
        const double tau0 = (rom.lambda0 > 0.0 && rom.k1d > 0.0) ? 1.0 / (rom.lambda0 * rom.k1d) : 0.0;
        const double sat  = (tau0 > 0.0) ? 1.0 - std::exp(-0.5 * kP8Win / tau0) : 0.0;
        std::printf("[RomCoverage-fixture] len=%.0f m drop=%.1f m diam=%.2f m dwf=%.3f cms  "
                    "lambda0=%.4f K1d=%.3e 1/s  tau0=%.0f s (%.2f h)  saturation@%.0fs=%.3f\n",
                    kP8Len, kP8Drop, kP8Diam, kP8Dwf, rom.lambda0, rom.k1d, tau0, tau0 / 3600.0,
                    0.5 * kP8Win, sat);
    }

    // --- Verify all runs share the same number of report samples -------------
    // If any run bailed early (stall guard / error), its time vector is shorter
    // and the indexed MC-vs-ROM comparison would go out of range. Use the
    // minimum across all runs as the safe comparison window.
    std::size_t n_samples = rom.times.size();
    for (int i = 0; i < kMcRuns; ++i) {
        n_samples = std::min(n_samples, mc[static_cast<std::size_t>(i)].times.size());
    }
    ASSERT_GT(n_samples, 0u) << "No report samples collected";
    for (const auto& [nm, _] : rom.q05) {
        ASSERT_GE(rom.q05.at(nm).size(), n_samples)
            << "ROM quantile vector too short for node " << nm;
    }

    // --- Compare at every (junction, report time) with t > 60 s --------------
    std::map<int, FlagScore> flag_scores;
    int n_total = 0, n_covered = 0;
    int n_width = 0, n_width_ok = 0;
    double member_cov_sum = 0.0;   // empirical interval coverage accumulator
    double ratio_min = 1e300, ratio_max = 0.0;
    std::vector<double> ratios;

    for (const auto& [nm, rom_q05] : rom.q05) {
        const auto& rom_q95 = rom.q95.at(nm);
        for (std::size_t k = 0; k < n_samples; ++k) {
            if (rom.times[k] <= 60.0) continue;
            const bool late = rom.times[k] >= 0.5 * kP8Win;   // saturated half of the window  // saturated regime

            std::vector<double> h(kMcRuns);
            for (int i = 0; i < kMcRuns; ++i)
                h[static_cast<std::size_t>(i)] = mc[static_cast<std::size_t>(i)].heads.at(nm)[k];
            std::sort(h.begin(), h.end());
            // Midpoint-plotting-position quantiles (mc_quantiles.hpp): the
            // ROM's own convention. The former h[19]-h[1] was the 0.071-0.929
            // span, ~11% narrower than 5-95, biasing the width ratio ~12% high
            // (2026-10-04 review; corrected numbers in VALIDATION.md).
            const double mc_q50   = mcq::quantileMidpoint(h, 0.50);
            const double mc_width = mcq::quantileMidpoint(h, 0.95) - mcq::quantileMidpoint(h, 0.05);
            const double cov_fs = mcq::intervalCoverage(h, rom_q05[k], rom_q95[k]);
            member_cov_sum += cov_fs;
            {
                auto& fs = flag_scores[flagAt(rom.flag, nm, k)];
                fs.cov += cov_fs; ++fs.n;
                if (late && mc_width > 1e-6) fs.ratios.push_back((rom_q95[k] - rom_q05[k]) / mc_width);
            }

            ++n_total;
            if (rom_q05[k] <= mc_q50 && mc_q50 <= rom_q95[k]) ++n_covered;

            // Width comparison only in the saturated regime (second half of
            // the window): the deviation-form spread starts at zero by
            // construction and grows toward its parametric steady state, so
            // early-window under-prediction is expected behavior, not error
            // (DEVIATION_FORM.md §4.3; VALIDATION.md).
            if (late && mc_width > 1e-6) {
                const double rom_width = rom_q95[k] - rom_q05[k];
                const double ratio = rom_width / mc_width;
                ++n_width;
                ratios.push_back(ratio);
                ratio_min = std::min(ratio_min, ratio);
                ratio_max = std::max(ratio_max, ratio);
                if (ratio >= 0.3 && ratio <= 3.0) ++n_width_ok;
            }
        }
    }
    ASSERT_GT(n_total, 0);
    ASSERT_GT(n_width, 0) << "MC produced no resolvable spread — fixture too static";
    printFlagScores("PR-10 free-surface chain", flag_scores);

    const double coverage = static_cast<double>(n_covered) / n_total;
    const double width_frac = static_cast<double>(n_width_ok) / n_width;
    std::sort(ratios.begin(), ratios.end());
    const double ratio_med = ratios[ratios.size() / 2];

    // Diagnostic report (measured values documented in VALIDATION.md).
    // `coverage` is MEDIAN CONTAINMENT (the MC median inside the ROM band);
    // member-coverage is the empirical fraction of MC members inside it,
    // nominal 0.905 for 21 strata midpoints. Reported, not gated (2026-10-04).
    std::printf("[ROM-vs-MC] samples=%d  median-containment=%.3f  member-coverage=%.3f  width-ratio "
                "min/med/max = %.3f / %.3f / %.3f  (in-band frac %.3f of %d)\n",
                n_total, coverage, member_cov_sum / n_total, ratio_min, ratio_med, ratio_max,
                width_frac, n_width);
    // C1 (P8, 2026-10-05): the fixture now samples the saturated regime, so
    // this is a validated cell and asserts the floor. NOTE the floor is
    // one-sided: this band is ~2x over-wide and passes it; the width bounds
    // below are what catch over-prediction.
    EXPECT_TRUE(mcq::reportCalibration("PR-10 free-surface chain", member_cov_sum / n_total, ratio_med, "H13 (over-wide at saturation)"))
        << "free-surface chain is a validated cell since P8: member coverage must stay >= 0.80 (measured 0.941)";

    // Measured on the first full run (2026-07-08, this fixture):
    //   coverage = 0.997 (294/295), width ratio min/med/max =
    //   0.676 / 1.251 / 1.610, in-band fraction 1.000 of 155.
    // Thresholds below are the checklist floors tightened toward those
    // actuals with margin for platform-to-platform solver noise.

    // (a) Coverage (checklist floor 0.90; measured 0.997).
    EXPECT_GE(coverage, 0.95)
        << "ROM [q05,q95] must contain the MC median at >=95% of samples";

    // (b) Width ratio in the saturated regime (checklist band [0.3, 3.0] at
    //     >=80%; measured 100% inside [0.68, 1.61]).
    EXPECT_GE(width_frac, 0.95)
        << "ROM band width must stay within [0.3x, 3x] of the MC width "
        << "at >=95% of saturated-regime samples";
    EXPECT_GE(ratio_med, 0.5) << "median width ratio implausibly low";
    EXPECT_LE(ratio_med, 2.0) << "median width ratio implausibly high";
}

// ---------------------------------------------------------------------------
// P8 / H18: the old geometry (100 m conduits, 1 h window). Under the single
// network rate K1d its slowest mode took 10 h (tau0 = 1/(lambda0*K1d)), so a
// 1 h window could not measure the band (the P4 lesson). With per-mode rates
// from conductance over storage (H18) the same mode settles in ~27 s, and the
// old fixture is calibrated against MC within its original window
// (P8_LEN=100 P8_WINDOW_H=1: 0.914 / 1.005, VALIDATION.md "A.5"). This test
// pins that: the slowest mode must settle well inside the window.
// ---------------------------------------------------------------------------
TEST(RomCoverage, SpinUpDemonstrationOldGeometry) {
    const double len0 = kP8Len, win0 = kP8Win;
    kP8Len = 100.0; kP8Win = 3600.0;
    RunResult rom = runCase(fixtureInp(1.0, /*with_rom=*/true), "spinup_demo", true, kP8Win);
    kP8Len = len0; kP8Win = win0;
    ASSERT_TRUE(rom.ok);
    const double tau0 = (rom.lambda0 > 0.0 && rom.k1d > 0.0) ? 1.0 / (rom.lambda0 * rom.k1d) : 0.0;
    std::printf("[RomCoverage-spinup-demo] old geometry (100 m): tau0=%.0f s (%.2f h); "
                "saturation at 1 h = %.3f\n",
                tau0, tau0 / 3600.0, tau0 > 0.0 ? 1.0 - std::exp(-3600.0 / tau0) : 0.0);
    EXPECT_GT(tau0, 0.0) << "no per-mode rate: the conductance/storage basis was never built";
    EXPECT_LT(tau0, 0.1 * 3600.0)
        << "with per-mode rates the slowest mode must settle well inside the 1 h window "
           "(it took 10 h under the old network-wide K1d)";
}


// ============================================================================
// PR H5 — surcharged-regime sensitivity attenuation: the gate that makes the
// design real. VALIDATION.md (reform PR 10) documented the ROM over-predicting
// band widths 50-190x in surcharged regime on an earlier variant of this same
// topology; H5's alpha ramp (RomSurchargeAttenuation.hpp) is meant to close
// that gap. This is the closed-loop check: does it actually land in-band
// against brute-force MC, not just internally consistent with itself.
//
// Fixture: SAME 5-junction chain as the free-surface test above, but with a
// LOCALIZED bottleneck: C1-C4 stay at the generous 1.0 m diameter (never the
// limiting factor), C5 (the last conduit, into the outfall) is undersized to
// 0.3 m, and DWF at J1 is raised to 0.40 CMS. MaxDepth is raised to 30 m
// (mechanically inert here -- see below -- kept generous defensively).
//
// This design REPLACES an earlier attempt (uniformly undersized 1.0m-or-0.3m
// pipes on EVERY conduit, DWF pushed well past chain-wide capacity) that had
// to be abandoned after extensive scratch-harness measurement (2026-08-06)
// found it was NOT a validatable fixture:
//   - Compounding a bottleneck through all 5 conduits made surcharge depth
//     swing from "doesn't reach crown" to ">100 m over crown" across the
//     checklist's own +-20% Manning prior -- a genuine near-bifurcation in
//     capacity-vs-demand (rough=0.83 stayed BELOW crown at the same DWF that
//     put rough=1.17 tens of meters over it), not a fixture bug.
//   - MC members landing on opposite sides of that bifurcation don't have a
//     comparable "band" to measure a ROM against at all.
// Localizing the bottleneck to ONE conduit turns that chain-wide compounding
// into a single-stage, continuously-graded response: measured (scratch
// diagnostic, 2026-08-06) max(head-crown) at t=3600s across the prior's
// rough_mult in {0.83, 1.0, 1.17} is {19.2, 31.6, 47.0} m under EXPLICIT and
// {14.5, 21.2, 27.9} m under SEMI_IMPLICIT -- smooth and monotonic in
// roughness, no jump, cross-mode ratio ~1.5x (not the >100x the P4 compat
// matrix hit when a fixture straddles a flooding TRANSITION -- history_
// decisions.md, "P4 compat matrix: first fixture attempt flooded the
// network"). Confirmed via a MaxDepth sweep (15/30/60/100 m, all identical
// results) that these are genuine backwater equilibria, not a MaxDepth/
// ponding ceiling artifact -- MaxDepth=30 here is pure headroom, not a lever.
// Surcharge fraction of the window: 90-95% across the same rough_mult range,
// comfortably past the checklist's >=50% floor, for every case measured.
// ============================================================================

constexpr double kSurchargeDwf      = 0.40;  // CMS -- see topology note above
constexpr double kSurchargeMaxDepth = 30.0;  // m (headroom only, not a lever)

std::string fixtureInpSurcharged(double rough_mult, bool with_rom,
                                  bool node_continuity_semi) {
    char rough[32];
    std::snprintf(rough, sizeof(rough), "%.9f", kBaseRoughness * rough_mult);
    char dwf[32];
    std::snprintf(dwf, sizeof(dwf), "%.4f", kSurchargeDwf);
    char maxd[16];
    std::snprintf(maxd, sizeof(maxd), "%.2f", kSurchargeMaxDepth);

    std::string inp = R"([TITLE]
ROM vs MC coverage validation, surcharged regime (PR H5)

[OPTIONS]
FLOW_UNITS           CMS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2025
START_TIME           00:00:00
REPORT_START_DATE    01/01/2025
REPORT_START_TIME    00:00:00
END_DATE             01/01/2025
END_TIME             01:05:00
REPORT_STEP          00:01:00
ROUTING_STEP         0:00:30
MIN_SURFAREA         1.0
MAX_TRIALS           8
HEAD_TOLERANCE       0.005
MINIMUM_STEP         0.5
THREADS              1
)";
    // Robust in-place injection: appended while the [OPTIONS] block is still
    // being built, never a search-and-insert into an already-assembled file
    // (the fragile pattern that silently no-op'd on a real-world .inp during
    // P4's own Bellinge rerun -- see the "OPTIONS keys must be inserted
    // inside the actual [OPTIONS] block" lesson in .memory/current.md).
    inp += std::string("NODE_CONTINUITY      ") +
           (node_continuity_semi ? "SEMI_IMPLICIT\n" : "EXPLICIT\n");

    inp += R"(
[JUNCTIONS]
;;Name  Elevation  MaxDepth  InitDepth  SurDepth  Aponded
J1      100        MAXD       0.10       0         0
J2       95        MAXD       0.10       0         0
J3       90        MAXD       0.10       0         0
J4       85        MAXD       0.10       0         0
J5       80        MAXD       0.10       0         0

[OUTFALLS]
;;Name  Elevation  Type  Stage  Gated
O1      75         FREE         NO

[CONDUITS]
;;Name  From  To   Length  Roughness  InOffset  OutOffset  InitFlow  MaxFlow
C1      J1    J2   100     ROUGH      0         0          0         0
C2      J2    J3   100     ROUGH      0         0          0         0
C3      J3    J4   100     ROUGH      0         0          0         0
C4      J4    J5   100     ROUGH      0         0          0         0
C5      J5    O1   100     ROUGH      0         0          0         0

[XSECTIONS]
;;Link  Shape    Geom1  Geom2  Geom3  Geom4  Barrels
C1      CIRCULAR 1.0    0      0      0      1
C2      CIRCULAR 1.0    0      0      0      1
C3      CIRCULAR 1.0    0      0      0      1
C4      CIRCULAR 1.0    0      0      0      1
C5      CIRCULAR 0.3    0      0      0      1

[DWF]
;;Node  Constituent  Baseline  Patterns
J1      FLOW         DWFBASE

[REPORT]
INPUT      NO
CONTINUITY YES
FLOWSTATS  YES
CONTROLS   NO
SUBCATCHMENTS NONE
NODES      ALL
LINKS      ALL
)";
    if (with_rom) {
        inp += "\n[UNCERTAINTY]\n1D  MANNINGS_N  0.20\n";
    }
    std::string::size_type pos;
    while ((pos = inp.find("ROUGH")) != std::string::npos)
        inp.replace(pos, 5, rough);
    while ((pos = inp.find("MAXD")) != std::string::npos)
        inp.replace(pos, 4, maxd);
    while ((pos = inp.find("DWFBASE")) != std::string::npos)
        inp.replace(pos, 7, dwf);
    return inp;
}

// Crown elevation per junction: invert + conduit diameter (1.0 m), the same
// closed form buildRom1dThresholds() uses -- every junction here connects to
// a 1.0 m CIRCULAR conduit, so this is exact, not approximate.
double crownElevOf(const std::string& node_name) {
    static const std::map<std::string, double> kInvert = {
        {"J1", 100.0}, {"J2", 95.0}, {"J3", 90.0}, {"J4", 85.0}, {"J5", 80.0},
    };
    return kInvert.at(node_name) + 1.0;
}

struct SurchargeCellResult {
    bool   ok           = false;
    double coverage      = 0.0;   // median containment
    double member_cov    = 0.0;   // empirical interval coverage (nominal 0.905)
    double ratio_min     = 1e300, ratio_med = 0.0, ratio_max = 0.0;
    double surcharged_frac = 0.0;
    int    n_total = 0, n_width = 0;
};

// Runs the same kMcRuns brute-force MC design as the free-surface test above
// (identical LHS strata, identical ROM perturbation) against the surcharged
// fixture, under one NODE_CONTINUITY mode. MC members and the ROM run the
// SAME mode (the P4 compat-matrix pattern) -- comparing a mode-A ROM against
// mode-B brute force would not be a fair test of either.
SurchargeCellResult runSurchargedCell(bool node_continuity_semi) {
    SurchargeCellResult res;
    std::map<int, FlagScore> flag_scores;

    std::vector<RunResult> mc(kMcRuns);
    for (int i = 0; i < kMcRuns; ++i) {
        const double mult =
            (1.0 - kPert) + (static_cast<double>(i) + 0.5) / kMcRuns * 2.0 * kPert;
        const std::string tag =
            (node_continuity_semi ? "sc_semi_mc" : "sc_expl_mc") + std::to_string(i);
        mc[static_cast<std::size_t>(i)] = runCase(
            fixtureInpSurcharged(mult, /*with_rom=*/false, node_continuity_semi),
            tag.c_str(), false);
        if (!mc[static_cast<std::size_t>(i)].ok) return res;
    }

    RunResult rom = runCase(
        fixtureInpSurcharged(1.0, /*with_rom=*/true, node_continuity_semi),
        node_continuity_semi ? "sc_semi_rom" : "sc_expl_rom", true);
    if (!rom.ok || rom.q05.empty()) return res;

    std::size_t n_samples = rom.times.size();
    for (int i = 0; i < kMcRuns; ++i)
        n_samples = std::min(n_samples, mc[static_cast<std::size_t>(i)].times.size());
    if (n_samples == 0) return res;
    for (const auto& [nm, _] : rom.q05)
        if (rom.q05.at(nm).size() < n_samples) return res;

    int n_total = 0, n_covered = 0, n_width = 0, n_width_ok = 0;
    int n_surcharge_samples = 0, n_surcharge_hit = 0;
    double member_cov_sum = 0.0;
    double ratio_min = 1e300, ratio_max = 0.0;
    std::vector<double> ratios;

    // H5b breakdown (env H5B_TRACE): per node and per report time.
    const bool trace = std::getenv("H5B_TRACE") != nullptr;
    struct NodeAgg { std::vector<double> ratios; double cov = 0.0; int n = 0; double fill = 0.0; int n_late = 0; double rom_w = 0, mc_w = 0, rom_mid = 0, mc_mid = 0, det_h = 0; };
    std::map<std::string, NodeAgg> per_node;
    std::map<double, std::pair<double,int>> per_time;   // t -> (sum ratio, n)
    if (trace) {
        const double tau0 = (rom.lambda0 > 0.0 && rom.k1d > 0.0) ? 1.0 / (rom.lambda0 * rom.k1d) : 0.0;
        std::printf("[H5b-fixture] %s lambda0=%.4f K1d=%.3e tau0=%.0f s (%.2f h) saturation@%.0fs=%.3f\n",
                    node_continuity_semi ? "SEMI_IMPLICIT" : "EXPLICIT", rom.lambda0, rom.k1d, tau0,
                    tau0 / 3600.0, 0.5 * kEndTime, tau0 > 0 ? 1.0 - std::exp(-0.5 * kEndTime / tau0) : 0.0);
    }

    for (const auto& [nm, rom_q05] : rom.q05) {
        const auto& rom_q95 = rom.q95.at(nm);
        const double crown = crownElevOf(nm);
        const double invert = (nm.size() >= 2 && nm[0] == 'J') ? 100.0 - 5.0 * (nm[1] - '1') : 0.0;
        for (std::size_t k = 0; k < n_samples; ++k) {
            if (rom.times[k] <= 60.0) continue;
            const bool late = rom.times[k] >= 0.5 * kEndTime;  // same spin-up rationale as above

            std::vector<double> h(kMcRuns);
            for (int i = 0; i < kMcRuns; ++i)
                h[static_cast<std::size_t>(i)] = mc[static_cast<std::size_t>(i)].heads.at(nm)[k];
            std::sort(h.begin(), h.end());
            // Midpoint-plotting-position quantiles (mc_quantiles.hpp): the
            // ROM's own convention. The former h[19]-h[1] was the 0.071-0.929
            // span, ~11% narrower than 5-95, biasing the width ratio ~12% high
            // (2026-10-04 review; corrected numbers in VALIDATION.md).
            const double mc_q50   = mcq::quantileMidpoint(h, 0.50);
            const double mc_width = mcq::quantileMidpoint(h, 0.95) - mcq::quantileMidpoint(h, 0.05);
            const double cov_k = mcq::intervalCoverage(h, rom_q05[k], rom_q95[k]);
            member_cov_sum += cov_k;
            {
                auto& fs = flag_scores[flagAt(rom.flag, nm, k)];
                fs.cov += cov_k; ++fs.n;
                if (late && mc_width > 1e-6) fs.ratios.push_back((rom_q95[k] - rom_q05[k]) / mc_width);
            }

            ++n_total;
            if (rom_q05[k] <= mc_q50 && mc_q50 <= rom_q95[k]) ++n_covered;

            ++n_surcharge_samples;
            if (rom.heads.at(nm)[k] > crown) ++n_surcharge_hit;

            if (trace) {
                auto& na = per_node[nm];
                na.cov += cov_k; ++na.n;
                const double cd = crown - invert;
                if (cd > 1e-6) na.fill += (rom.heads.at(nm)[k] - invert) / cd;
                if (late) {
                    na.rom_w += rom_q95[k] - rom_q05[k];
                    na.mc_w  += mc_width;
                    na.rom_mid += 0.5 * (rom_q95[k] + rom_q05[k]);
                    na.mc_mid  += mc_q50;
                    na.det_h   += rom.heads.at(nm)[k];
                }
            }

            if (late && mc_width > 1e-6) {
                const double ratio = (rom_q95[k] - rom_q05[k]) / mc_width;
                ++n_width;
                ratios.push_back(ratio);
                ratio_min = std::min(ratio_min, ratio);
                ratio_max = std::max(ratio_max, ratio);
                if (ratio >= 0.3 && ratio <= 3.0) ++n_width_ok;
                if (trace) {
                    per_node[nm].ratios.push_back(ratio); ++per_node[nm].n_late;
                    auto& pt = per_time[rom.times[k]]; pt.first += ratio; ++pt.second;
                }
            }
        }
    }
    if (n_total == 0 || n_width == 0) return res;
    if (trace) {
        for (auto& [nm, na] : per_node) {
            std::sort(na.ratios.begin(), na.ratios.end());
            const double med = na.ratios.empty() ? 0.0 : na.ratios[na.ratios.size() / 2];
            const double mn  = na.ratios.empty() ? 0.0 : na.ratios.front();
            const double mx  = na.ratios.empty() ? 0.0 : na.ratios.back();
            const double nl = na.n_late > 0 ? na.n_late : 1;
            std::printf("[H5b-node] %s  member-coverage=%.3f  width-ratio min/med/max=%.3f/%.3f/%.3f  mean depth/crown=%.2f (n=%d)\n"
                        "[H5b-node] %s  late means: ROM width=%.3f ft  MC width=%.3f ft  ROM mid-det=%.3f ft  MC med-det=%.3f ft  (det head %.2f)\n",
                        nm.c_str(), na.n ? na.cov / na.n : 0.0, mn, med, mx, na.n ? na.fill / na.n : 0.0, na.n,
                        nm.c_str(), na.rom_w / nl, na.mc_w / nl, (na.rom_mid - na.det_h) / nl, (na.mc_mid - na.det_h) / nl, na.det_h / nl);
        }
        for (const auto& [t, pt] : per_time)
            std::printf("[H5b-time] t=%5.0f  mean width-ratio over nodes=%.3f\n", t, pt.first / pt.second);
    }

    std::sort(ratios.begin(), ratios.end());
    res.ok              = true;
    res.coverage         = static_cast<double>(n_covered) / n_total;
    printFlagScores(node_continuity_semi ? "surcharged SEMI_IMPLICIT" : "surcharged EXPLICIT", flag_scores);
    res.member_cov       = member_cov_sum / n_total;
    res.ratio_min        = ratio_min;
    res.ratio_med        = ratios[ratios.size() / 2];
    res.ratio_max        = ratio_max;
    res.surcharged_frac  = static_cast<double>(n_surcharge_hit) / n_surcharge_samples;
    res.n_total          = n_total;
    res.n_width          = n_width;
    (void)n_width_ok;
    return res;
}

void assertSurchargedCell(const char* label, const SurchargeCellResult& r) {
    ASSERT_TRUE(r.ok) << label << ": a run failed or produced no comparable samples";
    std::printf("[ROM-vs-MC SURCHARGED %s] samples=%d  median-containment=%.3f  member-coverage=%.3f  "
                "width-ratio min/med/max = %.3f / %.3f / %.3f  "
                "surcharged_frac=%.3f  (n_width=%d)\n",
                label, r.n_total, r.coverage, r.member_cov, r.ratio_min, r.ratio_med,
                r.ratio_max, r.surcharged_frac, r.n_width);

    // C1, H17 (2026-10-12): both continuity modes are validated cells under
    // the flow-response Manning source and assert the floor. Measured with the
    // quasi-static residual: EXPLICIT 0.949 / 1.172 (calibrated; was 0.736 /
    // 0.782 ranking only), SEMI_IMPLICIT 0.906 / 1.672 (conservative: J4/J5 wide
    // because the pool is still filling at the window -- 14.1 cfs in, 11.4
    // cfs out at t = 1 h -- and the ROM relaxes to the steady response
    // faster than the network does).
    EXPECT_TRUE(mcq::reportCalibration(label, r.member_cov, r.ratio_med,
                                       "transient pool filling (H17 note)"))
        << label << ": surcharged cell is validated since H17: member coverage must stay >= 0.80";

    // The regime precondition itself: this fixture must actually be
    // surcharged for most of the window, or the band-width comparison below
    // isn't testing what it claims to.
    EXPECT_GE(r.surcharged_frac, 0.50)
        << label << ": fixture must be surcharged for >=50% of the window "
        << "(measured " << r.surcharged_frac << ") -- H5's whole premise is "
        << "attenuation IN surcharge, not in a fixture that never reaches it";

    // H5's acceptance bounds (HSYM_RESIDUALS_PR_CHECKLIST.md, PR H5):
    // coverage >= 0.90, width-ratio median in [0.3, 3.0]. Per standing rule
    // 1.2 ("nobody tunes a tolerance to green a spread-magnitude test"),
    // these are the checklist's own numbers, not adjusted from what was
    // measured while writing this test.
    EXPECT_GE(r.coverage, 0.90)
        << label << ": ROM [q05,q95] must contain the MC median at >=90% "
        << "of samples in the surcharged regime";
    EXPECT_GE(r.ratio_med, 0.3)
        << label << ": median width ratio must not be more than ~3x too "
        << "narrow -- if it is, that's the pre-H5 defect, not a tuning target";
    EXPECT_LE(r.ratio_med, 3.0)
        << label << ": median width ratio must not be more than ~3x too "
        << "wide -- over-attenuation is also a formulation gap, not noise";
}

// @warning STATUS 2026-08-06 -- DELIBERATELY RED, root-caused not tuned away.
// Measured: coverage=0.997, width-ratio min/med/max = 0.016/0.034/1.866. The
// SEMI_IMPLICIT cell below (same fixture, same alpha_floor -- H5's constant,
// since replaced by H5b's two-level elasticity) passes cleanly at
// ratio_med=1.031 -- this is EXPLICIT-specific, not a generic H5 shortfall.
//
// ROOT CAUSE (per-node breakdown, scratch diagnostic 2026-08-06): the pooled
// median is dragged down by J4/J5 specifically (the two nodes downstream of
// the C5 bottleneck, where alpha attenuates to the floor) -- ratio ~0.02 at
// both, vs J1 (never attenuated) at ratio ~1.87, comfortably in-band. At
// J4/J5 the brute-force MC's OWN q05-q95 width is ~28 m: under EXPLICIT's
// discrete surcharge branch, the +-20% Manning prior alone moves the settled
// backwater depth at the bottleneck from ~19 m to ~47 m over crown (measured
// directly, not inferred) -- a real, steep, physical sensitivity of
// pressurized single-conduit backwater to conveyance near a chokepoint, not
// a fixture artifact (confirmed monotonic and MaxDepth-independent when this
// fixture was designed; see the topology note above). H5's alpha_floor
// cannot bridge a gap this size without floor values (~0.7-0.8, measured by
// direct trial) that erase most of the attenuation this PR exists to add --
// at floor=0.15 SEMI_IMPLICIT's own ratio_max (currently 2.799) would clear
// the checklist's 3.0 ceiling, so a single global floor cannot satisfy both
// cells on this fixture.
//
// Left RED rather than loosening the checklist's own [0.3,3.0]/>=0.90 bounds
// (hard rule 2) or picking a floor that only passes one cell by accident.
//
// RESOLVED 2026-08-09: checked whether the gap is fixture-severity-dependent
// before accepting it as a limitation -- swept DWF 0.25-0.40 CMS and found a
// MILDER surcharge does NOT narrow EXPLICIT's dynamic range; near threshold
// the ratio of extremes gets WORSE (7.5x at DWF=0.30 vs 2.4x at the shipped
// DWF=0.40) because the low-roughness member's settled depth shrinks toward
// zero, not because the physical spread narrows. DWF=0.40 is the
// best-behaved point measured, not an unlucky pick. **Decision: accepted as
// a documented limitation of source-side attenuation under
// NODE_CONTINUITY EXPLICIT specifically** (not a bug, not fixable by
// re-tuning this fixture or alpha_floor) -- see
// docs/uncertainty/HOW_IT_WORKS.md §8 and USER_GUIDE.md limitation 10, both
// of which now recommend NODE_CONTINUITY SEMI_IMPLICIT when validated
// surcharged bands are needed. This test stays registered and red as a live
// regression guard, and as the ready-made gate if a future session pursues
// the flow/Froude-keyed attenuation signal option (reusing H3's
// link_froude) noted as the remaining real alternative in VALIDATION.md.
// See VALIDATION.md §3(d) and history_decisions.md for the full record.
//
// H5b 2026-10-06: under the two-level elasticity (alpha_free=0.6,
// alpha_surcharged=2.0; alpha_floor no longer exists) this cell moved, with
// no tuning aimed at it, from member coverage 0.38 / ratio_med 0.033 to
// 0.693 / 0.694. Still below the 0.80 floor: under EXPLICIT the discrete
// surcharge branch drowns J3 as well (MC width 13 ft there, ROM 0.69 ft,
// per-node coverage 0.53), and a ramp keyed on J3's OWN depth/crown cannot
// see that. Status unchanged: documented limitation.
//
// H14 2026-10-07 (directional operator): 0.693 / 0.694 -> 0.732 / 0.781.
// H5's own bounds (>= 0.90 median containment, ratio_med in [0.3, 3.0]) now
// PASS on this cell too, so the binary's only remaining red is gone; the C1
// floor (0.80 member coverage) is still not met and is printed, not
// asserted -- the EXPLICIT limitation stands as documented.
//
// H17 2026-10-12 (flow-response Manning source): 0.732 / 0.781 -> 0.936 /
// 1.173 CALIBRATED, now asserted. The source is the head shift that lets
// every conduit carry its deterministic flow again (RomFlowResponse.hpp):
// for the drowned bottleneck it is twice the friction loss downstream of
// each node, which reaches J3 through the full pipe chain -- the relay the
// depth-keyed ramp could not see. The EXPLICIT limitation is closed.
TEST(RomCoverageSurcharged, ExplicitContinuity) {
    assertSurchargedCell("EXPLICIT", runSurchargedCell(/*node_continuity_semi=*/false));
}

// @warning STATUS 2026-10-06 (H5b) -- RED on the ratio_med <= 3.0 ceiling
// (measured 5.45), NOT tuned away. Before H5b this cell passed the ceiling
// (ratio_med 0.98) while hiding member coverage 0.51 -- the median of a
// bimodal set: J1/J2 ~1.9x over, J4/J5 ~0.31x under. H5b replaced the
// ramp-to-a-floor with a two-level Manning elasticity (0.6 free-surface,
// 2.0 pressurised) chosen from the physics and from P8's independent
// free-surface measurement, not fitted here. Measured now (per node, late
// window, H5B_TRACE=1): J5 ratio 1.02 (exact), J4 0.70, member coverage
// 0.842 with no junction below 0.709 -- H5b's own acceptance (>=0.80, no
// node <0.60) is met and the surcharged nodes are right.
//
// What is left is the OPPOSITE defect at the free-surface nodes upstream of
// the pool: J1/J2/J3 at 7.5x/7.4x/15x over (0.74/0.72/1.53 ft vs MC 0.108).
// Root-caused by sweep, not inferred: with H5B_ALPHA_FREE=0 (their own
// source zeroed) they keep their full width (0.86/0.84/1.60 ft), and they
// scale with H5B_ALPHA_SURCHARGED, a dial that only acts at J4/J5. The band
// at J1-J3 is J4/J5's 10 ft of surcharged deviation carried UPSTREAM by the
// symmetric weighted-Laplacian operator across C3, a 5% supercritical
// reach that cannot transmit anything upstream in Saint-Venant (the MC
// agrees: J3's width equals J1's). This is H3's symmetric-operator gap made
// concrete, and its fix is a directional (upwind / Froude-gated) term in
// the 1D operator -- checklist candidate H14 -- not a constant. Basis
// truncation was tested and ruled out (full basis: J1-J3 unchanged).
//
// Per rule 2 the ceiling stays; per C2 the honest label is CONSERVATIVE
// (printed above). Left registered and red as the live gate for H14.
// Full record: VALIDATION.md, "H5b -- Surcharged band recalibrated".
//
// RESOLVED 2026-10-07 by H14 (Froude-gated directional operator, no
// constant touched, ceiling untouched): member coverage 0.832, ratio_med
// 1.208 -> CALIBRATED under C2, and this cell is GREEN on H5's own bounds
// for the first time since the 2026-10-04 metric correction. J1-J3 drop
// from 7-15x over to ~1x once the supercritical reaches stop relaying the
// pool upstream (per-node record in VALIDATION.md "H14"). H14_DIRECTIONAL=0
// reproduces 0.842 / 5.446 exactly.
TEST(RomCoverageSurcharged, SemiImplicitContinuity) {
    assertSurchargedCell("SEMI_IMPLICIT", runSurchargedCell(/*node_continuity_semi=*/true));
}

// ============================================================================
// PR H11 — per-member phase coordinate: the front-passage gate. VALIDATION.md
// (reform PR 10) documented an UNREPRESENTED 2-4 m transient width at front
// passage -- the ROM's amplitude channel is anchored to the deterministic
// trajectory and carries no timing/phase information at all. H11's
// tau_i(x) = (mm_i-1)*T̄(x) travel-time shift (RomPhaseCoordinate.hpp) is
// meant to close that gap. This is the closed-loop check: does it actually
// land in-band against brute-force MC during a genuine front-passage
// transient, not just internally consistent with itself (test_spectral_
// rom1d.cpp's PhaseCoordinate suite) or plumbed correctly (test_engine_1d_
// rom_lifecycle.cpp's travel-time tests).
//
// Fixture: SAME 5-junction chain topology as the free-surface test above,
// but LONG conduits (800 m each, vs the free-surface fixture's 100 m) so a
// filling front's arrival time at the downstream nodes is spread over
// multiple minutes -- resolvable at REPORT_STEP=60s -- instead of arriving
// within a single routing step. InitDepth=0 (genuinely dry start, not the
// free-surface fixture's InitDepth=0.10) so there IS a front to pass. A
// single generous 1.0 m CIRCULAR conduit everywhere keeps the whole run
// free-surface (H5's alpha stays ~1 throughout), isolating the phase
// channel from the attenuation channel H5 already validates separately.
//
// VERIFIED by scratch probe (2026-08-10, not asserted a priori) before
// trusting this topology, per this project's own standing practice after
// several abandoned fixture designs elsewhere in this file and in H5's
// history (see the topology note on fixtureInpSurcharged above, and the
// P5 "still water isn't still" trap in .memory/history_failures.md):
// at DWF=0.15 CMS, L=800 m/conduit, MaxDepth=8 m, measured half-rise
// arrival time (t_half) at rough_mult in {0.8, 1.0, 1.2}:
//   J4: {1350.5, 1590.5, 1800.5} s -- range 450 s (7.5 report steps)
//   J5: {1830.5, 2160.5, 2430.5} s -- range 600 s (10.0 report steps)
// comfortably clearing the "front-arrival time must differ by >=2 report
// steps" bar. head stayed 2.5-2.7 ft below crown at every node throughout
// the 2-hour window at every rough_mult tried -- never surcharges.
constexpr double kFrontEndTime  = 7200.0;  // s (2 h) -- see the probe note above
constexpr double kFrontDwf      = 0.15;    // CMS
constexpr double kFrontLength   = 800.0;   // m per conduit
constexpr double kFrontMaxDepth = 8.0;     // m

std::string fixtureInpFront(double rough_mult, bool with_rom) {
    char rough[32];
    std::snprintf(rough, sizeof(rough), "%.9f", kBaseRoughness * rough_mult);
    char len[32];
    std::snprintf(len, sizeof(len), "%.2f", kFrontLength);
    char dwf[32];
    std::snprintf(dwf, sizeof(dwf), "%.4f", kFrontDwf);
    char maxd[16];
    std::snprintf(maxd, sizeof(maxd), "%.2f", kFrontMaxDepth);

    std::string inp = R"([TITLE]
ROM vs MC coverage validation, front-passage regime (PR H11)

[OPTIONS]
FLOW_UNITS           CMS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2025
START_TIME           00:00:00
REPORT_START_DATE    01/01/2025
REPORT_START_TIME    00:00:00
END_DATE             01/01/2025
END_TIME             02:00:00
REPORT_STEP          00:01:00
ROUTING_STEP         0:00:30
MIN_SURFAREA         1.0
MAX_TRIALS           8
HEAD_TOLERANCE       0.005
MINIMUM_STEP         0.5
THREADS              1

[JUNCTIONS]
;;Name  Elevation  MaxDepth  InitDepth  SurDepth  Aponded
J1      100        MAXD       0.0        0         0
J2       95        MAXD       0.0        0         0
J3       90        MAXD       0.0        0         0
J4       85        MAXD       0.0        0         0
J5       80        MAXD       0.0        0         0

[OUTFALLS]
;;Name  Elevation  Type  Stage  Gated
O1      75         FREE         NO

[CONDUITS]
;;Name  From  To   Length  Roughness  InOffset  OutOffset  InitFlow  MaxFlow
C1      J1    J2   LEN     ROUGH      0         0          0         0
C2      J2    J3   LEN     ROUGH      0         0          0         0
C3      J3    J4   LEN     ROUGH      0         0          0         0
C4      J4    J5   LEN     ROUGH      0         0          0         0
C5      J5    O1   LEN     ROUGH      0         0          0         0

[XSECTIONS]
;;Link  Shape    Geom1  Geom2  Geom3  Geom4  Barrels
C1      CIRCULAR 1.0    0      0      0      1
C2      CIRCULAR 1.0    0      0      0      1
C3      CIRCULAR 1.0    0      0      0      1
C4      CIRCULAR 1.0    0      0      0      1
C5      CIRCULAR 1.0    0      0      0      1

[DWF]
;;Node  Constituent  Baseline  Patterns
J1      FLOW         DWFBASE

[REPORT]
INPUT      NO
CONTINUITY YES
FLOWSTATS  YES
CONTROLS   NO
SUBCATCHMENTS NONE
NODES      ALL
LINKS      ALL
)";
    if (with_rom) {
        inp += "\n[UNCERTAINTY]\n1D  MANNINGS_N  0.20\n";
    }
    std::string::size_type pos;
    while ((pos = inp.find("ROUGH")) != std::string::npos)
        inp.replace(pos, std::strlen("ROUGH"), rough);
    while ((pos = inp.find("LEN")) != std::string::npos)
        inp.replace(pos, std::strlen("LEN"), len);
    while ((pos = inp.find("MAXD")) != std::string::npos)
        inp.replace(pos, std::strlen("MAXD"), maxd);
    while ((pos = inp.find("DWFBASE")) != std::string::npos)
        inp.replace(pos, std::strlen("DWFBASE"), dwf);
    return inp;
}

/// Front-passage sample selection (design §4D): from a node's own
/// deterministic head series (h, length >= n_samples), find t_50 -- the
/// first report time at which h crosses the midpoint of its [min, max]
/// range over the window -- then return the indices of every report time
/// within +-3*kReportStep of t_50. Empty when the series never crosses its
/// own midpoint (should not happen on a genuine front-passage fixture).
std::vector<std::size_t> frontWindowIndices(const std::vector<double>& times,
                                             const std::vector<double>& h,
                                             std::size_t n_samples) {
    std::vector<std::size_t> idx;
    if (n_samples == 0) return idx;
    double hmin = h[0], hmax = h[0];
    for (std::size_t i = 0; i < n_samples; ++i) {
        hmin = std::min(hmin, h[i]);
        hmax = std::max(hmax, h[i]);
    }
    const double half = hmin + 0.5 * (hmax - hmin);
    double t50 = -1.0;
    for (std::size_t i = 0; i < n_samples; ++i) {
        if (h[i] >= half) { t50 = times[i]; break; }
    }
    if (t50 < 0.0) return idx;
    for (std::size_t i = 0; i < n_samples; ++i) {
        if (std::fabs(times[i] - t50) <= 3.0 * kReportStep + 1e-6) idx.push_back(i);
    }
    return idx;
}

struct FrontCellResult {
    bool   ok        = false;
    double coverage   = 0.0;   // median containment
    double member_cov = 0.0;   // empirical interval coverage (nominal 0.905)
    double ratio_min  = 1e300, ratio_med = 0.0, ratio_max = 0.0;
    int    n_total = 0, n_width = 0;
};

/// Runs the same kMcRuns brute-force MC design as the free-surface test
/// above (identical LHS strata, identical ROM perturbation) against the
/// front-passage fixture, then compares ONLY at each node's own
/// front-passage window (frontWindowIndices). @p phase_enabled toggles
/// SpectralROM1D::phase_cfg.enabled on the ROM run via runCase()'s
/// open()->initialize()-window hook -- MC runs never build a ROM at all, so
/// they are unaffected and are re-run per cell for the same self-contained-
/// per-cell structure runSurchargedCell() above already established.
FrontCellResult runFrontCell(bool phase_enabled) {
    FrontCellResult res;

    std::vector<RunResult> mc(kMcRuns);
    for (int i = 0; i < kMcRuns; ++i) {
        const double mult =
            (1.0 - kPert) + (static_cast<double>(i) + 0.5) / kMcRuns * 2.0 * kPert;
        const std::string tag =
            (phase_enabled ? "front_phase_mc" : "front_base_mc") + std::to_string(i);
        mc[static_cast<std::size_t>(i)] = runCase(
            fixtureInpFront(mult, /*with_rom=*/false), tag.c_str(), false,
            kFrontEndTime, kReportStep, /*phase_enabled=*/true);
        if (!mc[static_cast<std::size_t>(i)].ok) return res;
    }

    RunResult rom = runCase(
        fixtureInpFront(1.0, /*with_rom=*/true),
        phase_enabled ? "front_phase_rom" : "front_base_rom", true,
        kFrontEndTime, kReportStep, phase_enabled);
    if (!rom.ok || rom.q05.empty()) return res;

    std::size_t n_samples = rom.times.size();
    for (int i = 0; i < kMcRuns; ++i)
        n_samples = std::min(n_samples, mc[static_cast<std::size_t>(i)].times.size());
    if (n_samples == 0) return res;
    for (const auto& [nm, _] : rom.q05)
        if (rom.q05.at(nm).size() < n_samples) return res;

    int n_total = 0, n_covered = 0, n_width = 0, n_width_ok = 0;
    double member_cov_sum = 0.0;
    double ratio_min = 1e300, ratio_max = 0.0;
    std::vector<double> ratios;

    for (const auto& [nm, rom_q05] : rom.q05) {
        const auto& rom_q95    = rom.q95.at(nm);
        const auto& rom_series = rom.heads.at(nm);  // ROM run's own deterministic trajectory
        const auto idx = frontWindowIndices(rom.times, rom_series, n_samples);
        if (idx.size() < 3) continue;  // no resolvable front at this node

        for (std::size_t k : idx) {
            std::vector<double> h(kMcRuns);
            for (int i = 0; i < kMcRuns; ++i)
                h[static_cast<std::size_t>(i)] = mc[static_cast<std::size_t>(i)].heads.at(nm)[k];
            std::sort(h.begin(), h.end());
            // Midpoint-plotting-position quantiles (mc_quantiles.hpp): the
            // ROM's own convention. The former h[19]-h[1] was the 0.071-0.929
            // span, ~11% narrower than 5-95, biasing the width ratio ~12% high
            // (2026-10-04 review; corrected numbers in VALIDATION.md).
            const double mc_q50   = mcq::quantileMidpoint(h, 0.50);
            const double mc_width = mcq::quantileMidpoint(h, 0.95) - mcq::quantileMidpoint(h, 0.05);
            member_cov_sum += mcq::intervalCoverage(h, rom_q05[k], rom_q95[k]);

            ++n_total;
            if (rom_q05[k] <= mc_q50 && mc_q50 <= rom_q95[k]) ++n_covered;

            if (mc_width > 1e-6) {
                const double ratio = (rom_q95[k] - rom_q05[k]) / mc_width;
                ++n_width;
                ratios.push_back(ratio);
                ratio_min = std::min(ratio_min, ratio);
                ratio_max = std::max(ratio_max, ratio);
                if (ratio >= 0.5 && ratio <= 2.0) ++n_width_ok;
            }
        }
    }
    if (n_total == 0 || n_width == 0) return res;

    std::sort(ratios.begin(), ratios.end());
    res.ok       = true;
    res.coverage = static_cast<double>(n_covered) / n_total;
    res.member_cov = member_cov_sum / n_total;
    res.ratio_min = ratio_min;
    res.ratio_med = ratios[ratios.size() / 2];
    res.ratio_max = ratio_max;
    res.n_total  = n_total;
    res.n_width  = n_width;
    (void)n_width_ok;
    return res;
}

TEST(RomCoverageFront, PhaseCoordinate) {
    const FrontCellResult r = runFrontCell(/*phase_enabled=*/true);
    ASSERT_TRUE(r.ok) << "a run failed or produced no comparable front-passage samples";
    std::printf("[ROM-vs-MC FRONT PhaseCoordinate] samples=%d  median-containment=%.3f  member-coverage=%.3f  "
                "width-ratio min/med/max = %.3f / %.3f / %.3f  (n_width=%d)\n",
                r.n_total, r.coverage, r.member_cov, r.ratio_min, r.ratio_med, r.ratio_max, r.n_width);

    // C1 (2026-10-05): H11 claims a calibrated band, so it asserts the floor.
    EXPECT_TRUE(mcq::reportCalibration("H11 front, phase coordinate", r.member_cov, r.ratio_med, "-"))
        << "H11 is a 'validated' cell: member coverage must stay >= 0.80 (measured 0.83 on 2026-10-04)";

    // H11's acceptance bounds (HSYM_RESIDUALS_PR_CHECKLIST.md, PR H11):
    // coverage >= 0.90, width-ratio median in [0.5, 2.0]. Per standing rule
    // 1.2, these are the checklist's own numbers, not adjusted from what was
    // measured while writing this test. Per hard rule 2, if this does not
    // pass, it stays RED with a root-caused @warning block -- never loosen
    // these bounds or reshape the fixture to force green (see §5 of the H11
    // design plan).
    EXPECT_GE(r.coverage, 0.90)
        << "ROM [q05,q95] must contain the MC median at >=90% of "
        << "front-passage samples";
    EXPECT_GE(r.ratio_med, 0.5)
        << "median width ratio must not be more than 2x too narrow during "
        << "front passage -- the timing spread H11 exists to recover";
    EXPECT_LE(r.ratio_med, 2.0)
        << "median width ratio must not be more than 2x too wide -- "
        << "over-recovery is also a formulation gap, not noise";
}

TEST(RomCoverageFront, AmplitudeOnlyBaseline) {
    // The SAME fixture and MC design as PhaseCoordinate above, but with
    // SpectralROM1D::phase_cfg.enabled forced false -- the pre-H11 amplitude-
    // only ROM. No acceptance bounds: this is the "before" measurement
    // VALIDATION.md needs to state HOW MUCH of the front-passage width gap
    // H11 actually recovers, not a pass/fail gate in its own right.
    const FrontCellResult r = runFrontCell(/*phase_enabled=*/false);
    ASSERT_TRUE(r.ok) << "a run failed or produced no comparable front-passage samples";
    std::printf("[ROM-vs-MC FRONT AmplitudeOnlyBaseline] samples=%d  median-containment=%.3f  member-coverage=%.3f  "
                "width-ratio min/med/max = %.3f / %.3f / %.3f  (n_width=%d)\n",
                r.n_total, r.coverage, r.member_cov, r.ratio_min, r.ratio_med, r.ratio_max, r.n_width);
    mcq::reportCalibration("H11 amplitude-only baseline", r.member_cov, r.ratio_med, "superseded by H11 (ungated baseline)");
}
