/*
 *   test_solver_dw_still_water.cpp
 *
 *   Legacy (5.3) mirror of tests/unit/engine/test_dw_still_water.cpp (plan brief H3).
 *   Still water must stay still and stay booked. EXTRAN and SLOT decks only; invariants 3
 *   and 4 only. Storage comes from the report's "Initial Stored Volume" and "Final Stored
 *   Volume" lines; continuity from swmm_getMassBalErr (percent).
 *
 *   Working directory is tests/unit/legacy/engine/data; the decks are shared with the 6.0.0
 *   test under tests/unit/engine/data/dw_initial_state.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>

#include "openswmm_solver.h"

#define DW_INIT "../../../engine/data/dw_initial_state/"

namespace {

struct StillResult {
    double init_storage = std::numeric_limits<double>::quiet_NaN();   // report units
    double final_storage = std::numeric_limits<double>::quiet_NaN();  // report units
    double flow_err_pct = 100.0;                                      // percent
};

/// Value after a report label, e.g. "  Initial Stored Volume ....   83208.000". NaN if absent.
double report_number(const std::string& path, const char* label) {
    std::ifstream in(path);
    std::string line;
    const std::string key(label);
    while (std::getline(in, line)) {
        const std::size_t pos = line.find(key);
        if (pos == std::string::npos) continue;
        std::size_t p = pos + key.size();
        while (p < line.size() && (line[p] == ' ' || line[p] == '.' || line[p] == ':')) ++p;
        return std::strtod(line.c_str() + p, nullptr);
    }
    ADD_FAILURE() << "report line not found: '" << label << "' in " << path;
    return std::numeric_limits<double>::quiet_NaN();
}

StillResult run_still(const std::string& deck) {
    StillResult r;
    const std::string base = std::string(DW_INIT) + "_legacy_" + deck;
    EXPECT_EQ(swmm_open((std::string(DW_INIT) + deck + ".inp").c_str(),
                        (base + ".rpt").c_str(), (base + ".out").c_str()),
              0);
    EXPECT_EQ(swmm_start(1), 0);
    double t = 0.0;
    int err = 0;
    do {
        err = swmm_step(&t);
    } while (!err && t > 0.0);
    EXPECT_EQ(err, 0) << "swmm_step failed";
    EXPECT_EQ(swmm_end(), 0);
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    r.flow_err_pct = flowErr;
    EXPECT_EQ(swmm_report(), 0);
    swmm_close();  // flushes the report file, so read it only after this
    r.init_storage = report_number(base + ".rpt", "Initial Stored Volume");
    r.final_storage = report_number(base + ".rpt", "Final Stored Volume");
    return r;
}

/// Invariant 3: final storage equals initial storage. Invariant 4: continuity below 0.01 %.
void expect_storage_and_continuity(const StillResult& r) {
    EXPECT_NEAR(r.final_storage, r.init_storage, 1e-6 * std::fabs(r.init_storage))
        << "invariant 3: initial " << r.init_storage << ", final " << r.final_storage;
    EXPECT_LT(std::fabs(r.flow_err_pct), 0.01)
        << "invariant 4: routing continuity error " << r.flow_err_pct << " %";
}

// A failing deck: the deck name, today's measured |continuity error| rounded up (percent), and
// the issue it belongs to.
struct KnownBad {
    const char* deck;
    double pinned_pct;
    const char* issue;
};

// Measured at this tip: slot -7.757 % in 6.0 (see the 6.0 twin's comment).
constexpr KnownBad kKnownBad[] = {
    {"still_slot_2p0", 7.80, "issue #249"},
};

class LegacyDwStillWater : public ::testing::TestWithParam<const char*> {};
class LegacyDwStillWaterKnownBad : public ::testing::TestWithParam<KnownBad> {};

}  // namespace

// Controls (nothing is surcharged) and EXTRAN at 2.0 m: invariants 3 and 4 hold.
TEST_P(LegacyDwStillWater, Invariants3And4) { expect_storage_and_continuity(run_still(GetParam())); }

INSTANTIATE_TEST_SUITE_P(Decks, LegacyDwStillWater,
                         ::testing::Values("still_extran_0p5", "still_slot_0p5",
                                           "still_extran_2p0"));

// Strict: a surcharged still-water deck keeps invariants 3 and 4. Disabled until the t=0 ledger
// books the slot water (issue #249). When the fix lands, enable it and delete the
// characterization case below.
TEST_P(LegacyDwStillWaterKnownBad, DISABLED_Invariants3And4) {
    SCOPED_TRACE(GetParam().issue);
    expect_storage_and_continuity(run_still(GetParam().deck));
}

// Characterization: pins today's value. Fails if the continuity error gets worse.
TEST_P(LegacyDwStillWaterKnownBad, ContinuityNoWorseThanToday) {
    SCOPED_TRACE(GetParam().issue);
    const StillResult r = run_still(GetParam().deck);
    EXPECT_LT(std::fabs(r.flow_err_pct), GetParam().pinned_pct)
        << "routing continuity error " << r.flow_err_pct << " %";
}

INSTANTIATE_TEST_SUITE_P(Decks, LegacyDwStillWaterKnownBad, ::testing::ValuesIn(kKnownBad),
                         [](const ::testing::TestParamInfo<KnownBad>& i) {
                             return std::string(i.param.deck);
                         });
