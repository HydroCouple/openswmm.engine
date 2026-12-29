/**
 * @file      test_units_change_roundtrip.cpp
 * @brief     swmm_model_change_flow_units (convert): A -> B -> A, dry-run counts, dry-run writes.
 *
 * @details Engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16 step E3. The fixture holds a row in
 *          every unit-bearing 1D section. Every written file and the detail listing of each
 *          change land in tests/unit/engine/data/units_change/out/roundtrip/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

namespace fs = std::filesystem;

namespace {

const char* kUnits[6] = {"CFS", "GPM", "MGD", "CMS", "LPS", "MLD"};

fs::path dataDir() {
    return fs::path(UNITS_CHANGE_DATA_DIR);
}
fs::path outDir() {
    const fs::path d = fs::path(UNITS_CHANGE_OUT_DIR) / "roundtrip";
    fs::create_directories(d);
    return d;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

/// First line where two texts differ, for a readable failure.
std::string firstDiff(const std::string& a, const std::string& b) {
    std::istringstream sa(a), sb(b);
    std::string la, lb;
    int n = 0;
    while (true) {
        const bool ga = static_cast<bool>(std::getline(sa, la));
        const bool gb = static_cast<bool>(std::getline(sb, lb));
        ++n;
        if (!ga && !gb)
            return "(identical)";
        if (!ga || !gb || la != lb)
            return "line " + std::to_string(n) + ":\n  before: " + (ga ? la : "<eof>") +
                   "\n  after:  " + (gb ? lb : "<eof>");
    }
}

struct Detail {
    int kind = 0, count = 0;
    std::string subject, before, after;
    bool operator==(const Detail& o) const {
        return kind == o.kind && count == o.count && subject == o.subject && before == o.before &&
               after == o.after;
    }
};

std::vector<Detail> details(SWMM_Engine e) {
    std::vector<Detail> out;
    const int n = swmm_model_units_change_detail_count(e);
    for (int i = 0; i < n; ++i) {
        std::vector<char> s(4096), b(65536), a(65536);
        Detail d;
        EXPECT_EQ(swmm_model_units_change_detail(
                      e, i, &d.kind, &d.count, s.data(), static_cast<int>(s.size()), b.data(),
                      static_cast<int>(b.size()), a.data(), static_cast<int>(a.size())),
                  SWMM_OK);
        d.subject = s.data();
        d.before = b.data();
        d.after = a.data();
        out.push_back(d);
    }
    return out;
}

void writeListing(const fs::path& p, const SWMM_UnitsChangeSummary& s,
                  const std::vector<Detail>& rows) {
    std::ofstream f(p);
    f << "blocked " << s.blocked << "\nvalues_changed " << s.values_changed << "\nsections_changed "
      << s.sections_changed << "\nrules_changed " << s.rules_changed << "\nreview_items "
      << s.review_items << "\nreloaded " << s.reloaded << "\n\n";
    static const char* kKind[] = {"SECTION", "RULE", "REVIEW"};
    for (const auto& d : rows) {
        f << kKind[d.kind] << "\t" << d.count << "\t" << d.subject << "\t" << d.before;
        if (!d.after.empty())
            f << "\n--- after ---\n" << d.after;
        f << "\n";
    }
}

class UnitsChangeRoundTrip : public ::testing::Test {
protected:
    SWMM_Engine e = nullptr;

    void open(const char* fixture = "all_sections_cfs.inp") { openPath(dataDir() / fixture); }
    void openPath(const fs::path& inp) {
        e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        const fs::path rpt = outDir() / (inp.stem().string() + ".rpt");
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK)
            << "fixture " << inp;
    }
    void TearDown() override { closeEngine(); }
    void closeEngine() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
            e = nullptr;
        }
    }
    int change(int fu, int dry_run, SWMM_UnitsChangeSummary* s) {
        return swmm_model_change_flow_units(e, fu, SWMM_UNITS_CONVERT_VALUES, dry_run, s);
    }
    /// The fixture with its values read as authored in @p fu (FLOW_UNITS relabelled).
    static fs::path authored(int fu) {
        std::string text = slurp(dataDir() / "all_sections_cfs.inp");
        const std::string from = "FLOW_UNITS           CFS";
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos);
        text.replace(at, from.size(), std::string("FLOW_UNITS           ") + kUnits[fu]);
        const fs::path p = outDir() / (std::string("authored_") + kUnits[fu] + ".inp");
        std::ofstream(p, std::ios::binary) << text;
        return p;
    }
    std::string written(const fs::path& p) {
        EXPECT_EQ(swmm_model_write(e, p.string().c_str()), SWMM_OK) << p;
        return slurp(p);
    }
};

} // namespace

// The fixture must open cleanly, or every later test checks a half-read model.
TEST_F(UnitsChangeRoundTrip, FixtureOpens) {
    open();
    const int nw = swmm_get_warning_count(e);
    for (int i = 0; i < nw; ++i) {
        const char* w = swmm_get_warning_at(e, i);
        ADD_FAILURE() << "open warning: " << (w ? w : "");
    }
}

// E3: A -> B -> A returns the original written model, byte for byte, for all 30 ordered pairs.
// The model starts as authored in A (values of up to 15 significant digits). A value that an
// earlier change produced (17 digits) can come back an ulp or two off: scaling by a factor is not
// one-to-one on doubles for part of each binade (out/roundtrip_probe/probe2_result.txt).
TEST_F(UnitsChangeRoundTrip, AToBToAIsExactForAllThirtyPairs) {
    for (int a = 0; a < 6; ++a) {
        for (int b = 0; b < 6; ++b) {
            if (a == b)
                continue;
            SCOPED_TRACE(std::string(kUnits[a]) + " -> " + kUnits[b] + " -> " + kUnits[a]);
            openPath(authored(a));
            SWMM_UnitsChangeSummary s{};
            const std::string t0 = written(outDir() / (std::string("start_") + kUnits[a] + ".inp"));
            ASSERT_EQ(change(b, 0, &s), SWMM_OK);
            if (a == 0)
                writeListing(outDir() / (std::string("listing_CFS_to_") + kUnits[b] + ".txt"), s,
                             details(e));
            written(outDir() / (std::string("mid_") + kUnits[a] + "_" + kUnits[b] + ".inp"));
            ASSERT_EQ(change(a, 0, &s), SWMM_OK);
            const std::string t2 = written(outDir() / (std::string("back_") + kUnits[a] + "_" +
                                                       kUnits[b] + "_" + kUnits[a] + ".inp"));
            EXPECT_TRUE(t0 == t2) << firstDiff(t0, t2);
            closeEngine();
        }
    }
}

// E3: a dry run reports exactly what the change then does, and changes nothing.
TEST_F(UnitsChangeRoundTrip, DryRunCountsEqualAppliedAndWriteNothing) {
    for (int b = 1; b < 6; ++b) {
        SCOPED_TRACE(std::string("CFS -> ") + kUnits[b]);
        open();
        const std::string before = written(outDir() / "dry_before.inp");
        SWMM_UnitsChangeSummary dry{};
        ASSERT_EQ(change(b, 1, &dry), SWMM_OK);
        const auto dry_rows = details(e);
        const std::string after = written(outDir() / "dry_after.inp");
        EXPECT_TRUE(before == after) << firstDiff(before, after);
        SWMM_UnitsChangeSummary real{};
        ASSERT_EQ(change(b, 0, &real), SWMM_OK);
        const auto real_rows = details(e);
        EXPECT_EQ(dry.values_changed, real.values_changed);
        EXPECT_EQ(dry.sections_changed, real.sections_changed);
        EXPECT_EQ(dry.rules_changed, real.rules_changed);
        EXPECT_EQ(dry.review_items, real.review_items);
        EXPECT_EQ(dry.blocked, 0);
        EXPECT_EQ(real.reloaded, 0);
        EXPECT_TRUE(dry_rows == real_rows);
        EXPECT_GT(real.values_changed, 0);
        closeEngine();
    }
}

// Same units: nothing to do.
TEST_F(UnitsChangeRoundTrip, SameUnitsIsANoOp) {
    open();
    const std::string before = written(outDir() / "noop_before.inp");
    SWMM_UnitsChangeSummary s{};
    ASSERT_EQ(change(0, 0, &s), SWMM_OK);
    EXPECT_EQ(s.values_changed, 0);
    EXPECT_EQ(swmm_model_units_change_detail_count(e), 0);
    EXPECT_TRUE(before == written(outDir() / "noop_after.inp"));
}

// Refusals that need no 2D: bad units, bad mode, closed engine.
TEST_F(UnitsChangeRoundTrip, BadArgumentsAreRefused) {
    open();
    SWMM_UnitsChangeSummary s{};
    EXPECT_EQ(change(6, 0, &s), SWMM_ERR_BADPARAM);
    EXPECT_EQ(change(-1, 0, &s), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_model_change_flow_units(e, 3, 7, 0, &s), SWMM_ERR_BADPARAM);
    char buf[8];
    int kind = 0, count = 0;
    EXPECT_EQ(swmm_model_units_change_detail(e, 0, &kind, &count, buf, 8, buf, 8, buf, 8),
              SWMM_ERR_BADINDEX);
}
