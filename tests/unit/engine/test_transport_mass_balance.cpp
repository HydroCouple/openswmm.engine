/**
 * @file test_transport_mass_balance.cpp
 * @brief EULERIAN_ARD and LAGRANGIAN keep every unit of pollutant mass.
 *
 * A pulse of tracer (no decay) is routed through small networks under each hydraulic model. What
 * entered or was there at the start must equal what left, flooded, seeped or is still stored, and
 * the published ledger must say so. The pulse rises and falls, so stores fill and drain: a steady
 * feed hides the losses these tests are about.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <string>
#include <tuple>

#include <openswmm/engine/openswmm_engine.h>

#include "core/SWMMEngine.hpp"

namespace {

constexpr double kCin = 100.0;

struct Ledger {
    bool ok = false;
    double in = 0.0, out = 0.0, final_ = 0.0, flood = 0.0, seep = 0.0, reacted = 0.0, peak = 0.0;
    double error() const { return in - out - final_ - flood - seep - reacted; }
};

const char* kPulse = "[TIMESERIES]\nQ 0:00 0\nQ 0:20 6\nQ 0:40 6\nQ 1:00 0\nQ 9:00 0\n\n";

/// The part of the deck between [OPTIONS] and the shared pulse, by case name.
std::string network(const std::string& name) {
    const std::string xs = " CIRCULAR 2.0 0 0 0\n";
    if (name == "chain")
        return "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ1 9.4 10 0 0 0\nJ2 8.8 10 0 0 0\n\n"
               "[OUTFALLS]\nOUT 8.2 FREE NO\n\n"
               "[CONDUITS]\nC1 J0 J1 500 0.013 0 0 0\nC2 J1 J2 500 0.013 0 0 0\n"
               "C3 J2 OUT 500 0.013 0 0 0\n\n[XSECTIONS]\nC1" +
               xs + "C2" + xs + "C3" + xs;
    if (name == "flooding") // C2 is far too small, so J1 floods
        return "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ1 9.4 3 0 0 0\n\n"
               "[OUTFALLS]\nOUT 8.2 FREE NO\n\n"
               "[CONDUITS]\nC1 J0 J1 500 0.013 0 0 0\nC2 J1 OUT 500 0.013 0 0 0\n\n"
               "[XSECTIONS]\nC1" +
               xs + "C2 CIRCULAR 0.75 0 0 0\n";
    if (name == "terminal") // the last node has no outlet: its inflow leaves the system
        return "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ1 9.4 10 0 0 0\nEND 8.8 10 0 0 0\n\n"
               "[CONDUITS]\nC1 J0 J1 500 0.013 0 0 0\nC2 J1 END 500 0.013 0 0 0\n\n"
               "[XSECTIONS]\nC1" +
               xs + "C2" + xs;
    if (name == "storage") // orifice outlet and seepage
        return "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ2 8.0 10 0 0 0\n\n"
               "[STORAGE]\nS1 8.4 10 0 FUNCTIONAL 0 0 800 0 0 3.5 2.0 0.25\n\n"
               "[OUTFALLS]\nOUT 7.0 FREE NO\n\n"
               "[CONDUITS]\nC1 J0 S1 500 0.013 0 0 0\nC2 J2 OUT 500 0.013 0 0 0\n\n"
               "[ORIFICES]\nOR1 S1 J2 SIDE 0 0.65 NO\n\n"
               "[XSECTIONS]\nC1" +
               xs + "C2" + xs + "OR1 CIRCULAR 1.0 0 0 0\n";
    if (name == "treatment") // a storage unit in which the tracer decays
        return "[JUNCTIONS]\nJ0 10 10 0 0 0\n\n"
               "[STORAGE]\nS1 8.4 10 0 FUNCTIONAL 0 0 800 0 0\n\n"
               "[OUTFALLS]\nOUT 7.0 FREE NO\n\n"
               "[CONDUITS]\nC1 J0 S1 500 0.013 0 0 0\nC2 S1 OUT 500 0.013 0 0 0\n\n"
               "[XSECTIONS]\nC1" +
               xs + "C2" + xs + "\n[TREATMENT]\nS1 TSS C = TSS * EXP(-0.005 * DT)\n";
    // "leaky": conduits that lose water to the ground
    return "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ1 9.4 10 0 0 0\n\n"
           "[OUTFALLS]\nOUT 8.8 FREE NO\n\n"
           "[CONDUITS]\nC1 J0 J1 500 0.013 0 0 0\nC2 J1 OUT 500 0.013 0 0 0\n\n"
           "[XSECTIONS]\nC1 RECT_OPEN 3 4 0 0\nC2 RECT_OPEN 3 4 0 0\n\n"
           "[LOSSES]\nC1 0 0 0 NO 5\nC2 0 0 0 NO 5\n";
}

Ledger run(const std::string& solver, const std::string& routing, const std::string& name,
           int step) {
    Ledger r;
    const std::string tag = "_tmb_" + solver + "_" + routing + "_" + name;
    {
        std::ofstream f(tag + ".inp");
        f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING " << routing << "\nQUALITY_SOLVER " << solver
          << "\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\n"
             "END_TIME 03:00:00\nROUTING_STEP "
          << step << "\nREPORT_STEP 00:05:00\nALLOW_PONDING NO\n\n"
          << network(name) << "\n[POLLUTANTS]\nTSS MG/L 0 0 0 0 NO * 0 0 0\n\n"
          << "[INFLOWS]\nJ0 FLOW Q FLOW 1.0 1.0\nJ0 TSS \"\" CONCEN 1.0 1.0 " << kCin << "\n\n"
          << kPulse << "[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, (tag + ".inp").c_str(), (tag + ".rpt").c_str(), (tag + ".out").c_str(),
                         nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK) {
        auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
        double elapsed = 0.0;
        int guard = 0;
        do {
            if (swmm_engine_step(e, &elapsed) != SWMM_OK)
                break;
            for (const double c : ctx.links.conc)
                r.peak = std::max(r.peak, c);
            for (const double c : ctx.nodes.conc)
                r.peak = std::max(r.peak, c);
        } while (elapsed > 0.0 && ++guard < 100000);
        swmm_engine_end(e);
        const auto& mb = ctx.mass_balance;
        r.in = mb.qual_routing_init[0] + mb.qual_routing_ex_in[0];
        r.out = mb.qual_routing_outflow[0];
        r.final_ = mb.qual_routing_final[0];
        r.flood = mb.qual_routing_flood[0];
        r.seep = mb.qual_routing_seep[0];
        r.reacted = mb.qual_routing_reacted[0];
        r.ok = r.in > 0.0;
    }
    swmm_engine_destroy(e);
    return r;
}

using Case = std::tuple<const char*, const char*, const char*>;
class TransportMassBalance : public ::testing::TestWithParam<Case> {};

TEST_P(TransportMassBalance, EveryUnitIsAccountedFor) {
    const auto [solver, routing, name] = GetParam();
    if (std::string(routing) == "DYNWAVE" && std::string(name) == "terminal")
        GTEST_SKIP() << "dynamic wave needs an outfall";
    for (const int step : {5, 30}) {
        const Ledger r = run(solver, routing, name, step);
        ASSERT_TRUE(r.ok) << "step " << step;
        EXPECT_NEAR(r.error() / r.in, 0.0, 1.0e-6)
            << "step " << step << ": in=" << r.in << " out=" << r.out << " final=" << r.final_
            << " flood=" << r.flood << " seep=" << r.seep;
        // The balance must not close by keeping the tracer in the network: three hours after a
        // one-hour pulse nearly all of it has left.
        EXPECT_LT(r.final_ / r.in, 0.05) << "step " << step;
        // No source is stronger than the inflow, and nothing evaporates.
        EXPECT_LE(r.peak, kCin * (1.0 + 1.0e-6)) << "step " << step;
        const std::string n = name;
        if (n == "flooding")
            EXPECT_GT(r.flood, 0.05 * r.in);
        if (n == "treatment")
            EXPECT_GT(r.reacted, 0.2 * r.in);
        if (n == "storage" || n == "leaky")
            EXPECT_GT(r.seep, 0.001 * r.in);
    }
}

INSTANTIATE_TEST_SUITE_P(Networks, TransportMassBalance,
                         ::testing::Combine(::testing::Values("EULERIAN_ARD", "LAGRANGIAN"),
                                            ::testing::Values("DYNWAVE", "KINWAVE"),
                                            ::testing::Values("chain", "flooding", "terminal",
                                                              "storage", "leaky", "treatment")),
                         [](const auto& i) {
                             return std::string(std::get<0>(i.param)) + "_" + std::get<1>(i.param) +
                                    "_" + std::get<2>(i.param);
                         });

} // namespace
