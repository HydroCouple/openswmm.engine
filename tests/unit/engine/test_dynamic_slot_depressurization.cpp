// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2027 Caleb Buahin
/**
 * @file test_dynamic_slot_depressurization.cpp
 * @brief SURCHARGE_METHOD DYNAMIC_SLOT keeps the slot area left over when a conduit depressurises.
 *
 * @details Sharior, Hodges & Vasconcelos (2023) accumulate the slot area at the width in force
 *          when each increment arrives, so as the Preissmann number decays toward 1 the slot
 *          narrows around water it has already accepted, and on depressurisation the head reaches
 *          the crown while slot area remains. Their rule holds the head at the crown, treats the
 *          conduit as full but unpressurised, and lets the residual area drain through the
 *          following negative increments, so it is conserved. Until 2027-01-01 the engine cleared
 *          the residual area the moment the mid depth fell below the crown (issue #490), and the
 *          volume it held left the books: on the deck below, 0.07 % of the throughput at a decay
 *          time of 300 s and 0.23 % at 3600 s with the shock parameter at 2, against 0.02 % under
 *          EXTRAN. The deck: a 1 m, 200 m pipe fed 0.3 m3/s, pressurised by a one-hour 3 m3/s
 *          pulse, then depressurised, six hours in all. Outputs go to
 *          tests/output/dynamic_slot_depressurization/.
 */

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_massbalance.h>

namespace {

namespace fs = std::filesystem;

const fs::path kOut = fs::path(DYNAMIC_SLOT_TEST_OUT_DIR);

std::string deck(const std::string& method, const std::string& extra_options, double step_s) {
    std::string s = "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSURCHARGE_METHOD " + method +
                    "\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\n"
                    "END_TIME 06:00:00\nREPORT_STEP 00:01:00\nROUTING_STEP " +
                    std::to_string(step_s) + "\nVARIABLE_STEP 0\n" + extra_options +
                    "\n[JUNCTIONS]\nJ1 10 6 0 0 0\nJ2 9 6 0 0 0\n\n[OUTFALLS]\nO1 8.9 FREE NO\n\n"
                    "[CONDUITS]\nC1 J1 J2 200 0.013 0 0 0 0\nC2 J2 O1 20 0.013 0 0 0 0\n\n"
                    "[XSECTIONS]\nC1 CIRCULAR 1 0 0 0 1\nC2 CIRCULAR 1 0 0 0 1\n\n"
                    "[INFLOWS]\nJ1 FLOW TS FLOW 1.0 1.0\n\n[TIMESERIES]\nTS 0:00 0.3\nTS 0:30 0.3\n"
                    "TS 0:31 3.0\nTS 1:30 3.0\nTS 1:31 0.3\nTS 6:00 0.3\n\n[REPORT]\nINPUT NO\n";
    return s;
}

/// Routing continuity error of the run (%), or NaN if it did not run.
double continuityPct(const std::string& tag, const std::string& method,
                     const std::string& extra_options, double step_s) {
    fs::create_directories(kOut);
    const fs::path inp = kOut / (tag + ".inp"), rpt = kOut / (tag + ".rpt"),
                   out = kOut / (tag + ".out");
    {
        std::ofstream f(inp);
        f << deck(method, extra_options, step_s);
    }
    SWMM_Engine e = swmm_engine_create();
    double pct = std::nan("");
    if (swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK) {
        double t = 0.0;
        while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
        }
        double err = 0.0;
        if (swmm_get_routing_continuity_error(e, &err) == SWMM_OK)
            pct = 100.0 * err;
        swmm_engine_end(e);
    } else {
        ADD_FAILURE() << tag << ": " << swmm_get_last_error_msg(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::printf("%-40s routing continuity %.4f %%\n", tag.c_str(), pct);
    return pct;
}

} // namespace

// The residual slot area is conserved. What a depressurising conduit has left over grows with the
// decay time and with a smaller shock parameter, so a solver that drops it closes worse as they
// change (0.008 to 0.229 % at a 1 s step before the fix), and one that keeps it closes the same
// whatever they are. EXTRAN is no yardstick: the free-surface filling before the crown is reached
// leaves an error of its own, which each surcharge method carries into the crossing differently.
TEST(DynamicSlotDepressurization, ResidualSlotAreaIsConserved) {
    for (const double step : {1.0, 5.0}) {
        const std::string s = step < 2.0 ? "_1s" : "_5s";
        double lo = 1.0e9, hi = -1.0e9;
        for (const auto& [name, options] :
             {std::pair<const char*, const char*>{"default", ""},
              std::pair<const char*, const char*>{"r300", "DPS_DECAY_TIME 300\n"},
              std::pair<const char*, const char*>{"r300_a2", "DPS_DECAY_TIME 300\nDPS_ALPHA 2\n"},
              std::pair<const char*, const char*>{"r3600_a2",
                                                  "DPS_DECAY_TIME 3600\nDPS_ALPHA 2\n"}}) {
            const std::string tag = std::string("dynamic_slot_") + name + s;
            SCOPED_TRACE(tag);
            const double pct = continuityPct(tag, "DYNAMIC_SLOT", options, step);
            ASSERT_FALSE(std::isnan(pct));
            ::testing::Test::RecordProperty(tag, std::to_string(pct));
            EXPECT_LT(std::fabs(pct), 0.1);
            lo = std::min(lo, pct);
            hi = std::max(hi, pct);
        }
        EXPECT_LT(hi - lo, 0.02) << "continuity depends on the slot's decay settings, step "
                                 << step;
    }
}
