/**
 * @file      test_units_change_2d.cpp
 * @brief     swmm_model_change_flow_units with a 2D model: the mesh cases, the refusal and the
 *            2D inputs that follow the project units.
 *
 * @details Engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16 step E7 (§3.6, decisions D8, D11).
 *          The fixture twod_cms.inp holds an inline mesh with no units declaration and a row in
 *          every 2D section whose values follow FLOW_UNITS; the other mesh cases are derived from
 *          it. Every deck, written file and listing lands in
 *          tests/unit/engine/data/units_change/out/twod/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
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
constexpr int kCFS = 0, kGPM = 1, kCMS = 3;
/// Exact factors the 2D solver uses (UnitConversion.hpp FLOW_TO_M3S_EXACT, GwUnitFactors).
constexpr double kFt = 0.3048, kIn = 25.4;
constexpr double kM3sPerCfs = 0.028316846592, kM3sPerGpm = 6.30901964e-5;

fs::path dataDir() {
    return fs::path(UNITS_CHANGE_DATA_DIR);
}
fs::path outDir() {
    const fs::path d = fs::path(UNITS_CHANGE_OUT_DIR) / "twod";
    fs::create_directories(d);
    return d;
}

/// A text file with its lines ended by '\n': on Windows files are checked out, and the engine
/// writes them, with "\r\n".
std::string slurp(const fs::path& p) {
    std::ifstream f(p);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

void spit(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary);
    f << text;
}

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

std::vector<std::string> tokens(const std::string& line) {
    std::istringstream s(line);
    std::vector<std::string> t;
    std::string w;
    while (s >> w)
        t.push_back(w);
    return t;
}

/// The data rows of one section (comments and blank lines dropped).
std::vector<std::string> section(const std::string& text, const std::string& tag) {
    std::vector<std::string> rows;
    std::istringstream s(text);
    std::string line;
    bool in = false;
    while (std::getline(s, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && line[0] == '[') {
            in = line == "[" + tag + "]";
            continue;
        }
        if (!in || line.empty() || line.rfind(";", 0) == 0)
            continue;
        if (tokens(line).empty())
            continue;
        rows.push_back(line);
    }
    return rows;
}

/// The tokens of the n-th row of @p tag whose first tokens equal @p key (n counts from 0).
std::vector<std::string> row(const std::string& text, const std::string& tag,
                             const std::vector<std::string>& key, int n = 0) {
    for (const auto& line : section(text, tag)) {
        const auto t = tokens(line);
        if (t.size() < key.size())
            continue;
        bool match = true;
        for (std::size_t i = 0; i < key.size() && match; ++i)
            match = t[i] == key[i];
        if (match && n-- == 0)
            return t;
    }
    ADD_FAILURE() << "no row " << (key.empty() ? std::string("*") : key[0]) << " in [" << tag
                  << "]";
    return {};
}

double num(const std::vector<std::string>& t, std::size_t i) {
    if (i >= t.size()) {
        ADD_FAILURE() << "row has " << t.size() << " tokens, wanted index " << i;
        return 0.0;
    }
    return std::strtod(t[i].c_str(), nullptr);
}

/// The value after token @p key, or of KEY=VALUE.
double opt(const std::vector<std::string>& t, const std::string& key) {
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (t[i] == key && i + 1 < t.size())
            return std::strtod(t[i + 1].c_str(), nullptr);
        if (t[i].rfind(key + "=", 0) == 0)
            return std::strtod(t[i].c_str() + key.size() + 1, nullptr);
    }
    ADD_FAILURE() << "no option " << key;
    return 0.0;
}

#define EXPECT_REL(actual, expected)                                                               \
    EXPECT_NEAR((actual), (expected), 1e-12 * std::abs(expected)) << #actual

struct Detail {
    int kind = 0, count = 0;
    std::string subject, before, after;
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
    for (const auto& d : rows)
        f << kKind[d.kind] << "\t" << d.count << "\t" << d.subject << "\t" << d.before << "\n";
}

bool hasDetail(const std::vector<Detail>& rows, int kind, const std::string& subject) {
    for (const auto& d : rows)
        if (d.kind == kind && d.subject == subject)
            return true;
    return false;
}

const std::string kMarker = ";; UNITS: SI (m)";

/// The fixture with another FLOW_UNITS and, when @p declared, the mesh declared in metres.
fs::path variant(const std::string& name, int fu, bool declared) {
    std::string text = slurp(dataDir() / "twod_cms.inp");
    const std::string from = "FLOW_UNITS           CMS";
    const auto at = text.find(from);
    EXPECT_NE(at, std::string::npos);
    text.replace(at, from.size(), std::string("FLOW_UNITS           ") + kUnits[fu]);
    if (declared) {
        const std::string tag = "[2D_VERTICES]\n";
        text.insert(text.find(tag) + tag.size(), kMarker + "\n");
    }
    const fs::path p = outDir() / (name + ".inp");
    spit(p, text);
    return p;
}

class UnitsChange2D : public ::testing::Test {
protected:
    SWMM_Engine e = nullptr;

    void open(const fs::path& inp) {
        closeEngine();
        e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        const fs::path rpt = outDir() / (inp.stem().string() + ".rpt");
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK)
            << inp;
    }
    void TearDown() override { closeEngine(); }
    void closeEngine() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
            e = nullptr;
        }
    }
    int change(int fu, SWMM_UnitsChangeSummary* s, int mode = SWMM_UNITS_CONVERT_VALUES,
               int dry_run = 0) {
        return swmm_model_change_flow_units(e, fu, mode, dry_run, s);
    }
    std::string written(const std::string& name) {
        const fs::path p = outDir() / name;
        EXPECT_EQ(swmm_model_write(e, p.string().c_str()), SWMM_OK) << p;
        return slurp(p);
    }
    void expectMeshKept(const std::string& before, const std::string& after) {
        for (const char* tag : {"2D_VERTICES", "2D_TRIANGLES"})
            EXPECT_EQ(section(before, tag), section(after, tag)) << "[" << tag << "] changed";
        // A constant stage follows the mesh (SurfaceRouter2D.cpp:385).
        EXPECT_EQ(row(before, "2D_BOUNDARY_CONDITIONS", {"0", "2"}),
                  row(after, "2D_BOUNDARY_CONDITIONS", {"0", "2"}));
    }
};

} // namespace

// The fixture must open cleanly, or every later test checks a half-read model.
TEST_F(UnitsChange2D, FixtureOpens) {
    open(variant("fixture_cms", kCMS, false));
    const int nw = swmm_get_warning_count(e);
    std::string all;
    for (int i = 0; i < nw; ++i)
        all += std::string(swmm_get_warning_at(e, i)) + "\n";
    EXPECT_EQ(nw, 0) << all;
}

// Case 1: no mesh. A US <-> SI change is allowed.
TEST_F(UnitsChange2D, NoMeshIsAllowed) {
    open(dataDir() / "all_sections_cfs.inp");
    SWMM_UnitsChangeSummary s{};
    EXPECT_EQ(change(kCMS, &s), SWMM_OK);
    EXPECT_EQ(s.blocked, 0);
}

// Case 2: an undeclared mesh of an SI model is in metres. The change is allowed, the mesh is
// declared so it keeps meaning metres, and every 2D input that follows FLOW_UNITS is restated.
TEST_F(UnitsChange2D, UndeclaredSiMeshIsDeclaredAndInputsRestated) {
    open(variant("undeclared_cms", kCMS, false));
    const std::string a = written("undeclared_cms_before.inp");
    ASSERT_EQ(a.find(kMarker), std::string::npos) << "the fixture must start undeclared";

    SWMM_UnitsChangeSummary s{};
    ASSERT_EQ(change(kCFS, &s), SWMM_OK);
    const auto rows = details(e);
    writeListing(outDir() / "listing_undeclared_CMS_to_CFS.txt", s, rows);
    EXPECT_EQ(s.blocked, 0);
    const std::string b = written("undeclared_cms_after_cfs.inp");
    EXPECT_NE(b.find(kMarker), std::string::npos) << "the mesh must be declared in metres";
    expectMeshKept(a, b);
    EXPECT_TRUE(hasDetail(rows, SWMM_UNITS_DETAIL_REVIEW, "COORDINATES"));

    // Boundaries: flow per metre by the flow ratio only; stage series and rating stage in ft.
    const double q = 1.0 / kM3sPerCfs;
    EXPECT_REL(num(row(b, "2D_BOUNDARY_CONDITIONS", {"0", "0"}), 3), 0.05 * q);
    EXPECT_REL(num(row(b, "TIMESERIES", {"STG"}, 0), 2), 1.0 / kFt);
    EXPECT_REL(num(row(b, "TIMESERIES", {"STG"}, 1), 2), 1.5 / kFt);
    EXPECT_REL(num(row(b, "TIMESERIES", {"QBC"}, 0), 2), 0.1 * q);
    EXPECT_REL(num(row(b, "TIMESERIES", {"QBC"}, 1), 2), 0.2 * q);
    EXPECT_REL(num(row(b, "TIMESERIES", {"GWH"}, 0), 2), 2.0 / kFt);
    const auto bcr = row(b, "CURVES", {"BCR"}, 1);
    EXPECT_REL(num(bcr, bcr.size() - 2), 1.0 / kFt);
    EXPECT_REL(num(bcr, bcr.size() - 1), 0.5 * q);

    // Node coupling: project lengths whatever the mesh declares.
    const auto j1 = row(b, "2D_NODE_COUPLING", {"J1"});
    EXPECT_REL(opt(j1, "D"), 1.2 / kFt);
    EXPECT_REL(opt(j1, "PERIMETER"), 3.0 / kFt);
    EXPECT_REL(opt(j1, "AREA"), 0.5 / (kFt * kFt));
    EXPECT_REL(opt(j1, "CHAMBER_AREA"), 2.0 / (kFt * kFt));
    EXPECT_REL(opt(j1, "H_EPS"), 0.01 / kFt);
    EXPECT_REL(opt(row(b, "2D_NODE_COUPLING", {"O1"}), "SPREAD"), 5.0 / kFt);

    // Infiltration: rates in/hr, depths in, decay and dry time unchanged.
    const auto hz = row(b, "2D_INFILTRATION_DEFAULTS", {"*"});
    EXPECT_REL(num(hz, 2), 75.0 / kIn);
    EXPECT_REL(num(hz, 3), 6.0 / kIn);
    EXPECT_EQ(num(hz, 4), 4.0);
    EXPECT_EQ(num(hz, 5), 7.0);
    EXPECT_REL(num(hz, 6), 10.0 / kIn);
    const auto ga = row(b, "2D_INFILTRATION", {"2"});
    EXPECT_REL(num(ga, 2), 100.0 / kIn);
    EXPECT_REL(num(ga, 3), 12.0 / kIn);
    EXPECT_EQ(num(ga, 4), 0.3);
    EXPECT_REL(num(row(b, "2D_INFILTRATION", {"3"}), 2), 5.0 / kIn);

    // Surface quality: curb length in ft; loadings kg/ha to lb/ac with the engine's mass factor
    // (UnitConversion.hpp, lb per kg 2.203e-6 / 1e-6) and the exact acre the 2D store uses
    // (4046.8564224 m2): the law proven by EmpiricalLawMicroModel/Loading2D.
    EXPECT_REL(num(row(b, "2D_CURB_LENGTH", {"*"}), 1), 12.0 / kFt);
    EXPECT_REL(num(row(b, "2D_LOADINGS", {"*"}), 2),
               2.5 * (2.203e-6 / 1.0e-6) * (4046.8564224 / 10000.0));
    EXPECT_FALSE(hasDetail(rows, SWMM_UNITS_DETAIL_REVIEW, "2D_LOADINGS TSS"));

    // Aquifer: rates in/hr, lengths ft, alpha 1/ft, areas ft2; FLOW stays m3/s.
    const auto aq = row(b, "2D_AQUIFER", {"*"});
    EXPECT_REL(num(aq, 1), 36.0 / kIn);
    EXPECT_REL(num(aq, 2), 2.0 / kFt);
    EXPECT_EQ(num(aq, 3), 0.45);
    EXPECT_EQ(num(aq, 4), 0.1);
    EXPECT_REL(num(aq, 5), 2.0 * kFt);
    EXPECT_REL(opt(aq, "HG0"), 1.0 / kFt);
    EXPECT_REL(opt(aq, "PSI_B"), 0.2 / kFt);
    EXPECT_REL(opt(aq, "C_LOSS"), 0.5 / kIn);
    EXPECT_REL(opt(row(b, "2D_AQUIFER_OPTIONS", {"WILTING_SUCTION"}), "WILTING_SUCTION"),
               50.0 / kFt);
    const auto nb = row(b, "2D_AQUIFER_NODE", {"J1"});
    EXPECT_REL(opt(nb, "KC"), 0.36 / kIn);
    EXPECT_REL(opt(nb, "DC"), 0.5 / kFt);
    EXPECT_REL(opt(nb, "AREA"), 2.0 / (kFt * kFt));
    const auto lk = row(b, "2D_AQUIFER_LINKS", {"C1"});
    EXPECT_REL(opt(lk, "KC"), 0.2 / kIn);
    EXPECT_REL(opt(lk, "DC"), 0.3 / kFt);
    EXPECT_REL(opt(row(b, "2D_AQUIFER_BOUNDARIES", {"CELL", "1", "EDGE", "0"}), "CONST"),
               1.5 / kFt);
    EXPECT_EQ(opt(row(b, "2D_AQUIFER_BOUNDARIES", {"CELL", "1", "EDGE", "2"}), "CONST"), 0.001);
}

// A dry run counts what the change would do and changes nothing, the declaration included.
TEST_F(UnitsChange2D, DryRunCountsEqualAppliedAndWriteNothing) {
    open(variant("dry_cms", kCMS, false));
    const std::string a = written("dry_before.inp");
    SWMM_UnitsChangeSummary dry{};
    ASSERT_EQ(change(kCFS, &dry, SWMM_UNITS_CONVERT_VALUES, 1), SWMM_OK);
    const std::string b = written("dry_after.inp");
    EXPECT_TRUE(a == b) << firstDiff(a, b);
    SWMM_UnitsChangeSummary applied{};
    ASSERT_EQ(change(kCFS, &applied), SWMM_OK);
    EXPECT_EQ(dry.values_changed, applied.values_changed);
    EXPECT_EQ(dry.sections_changed, applied.sections_changed);
    EXPECT_EQ(dry.review_items, applied.review_items);
}

// Case 3: an undeclared mesh of a US model is in feet. A change to SI is refused in either
// mode and changes nothing; a change within US units is allowed and leaves the mesh alone.
TEST_F(UnitsChange2D, UndeclaredFeetMeshBlocksUsToSiOnly) {
    open(variant("undeclared_cfs", kCFS, false));
    const std::string a = written("undeclared_cfs_before.inp");
    for (const int mode : {SWMM_UNITS_CONVERT_VALUES, SWMM_UNITS_KEEP_VALUES}) {
        SWMM_UnitsChangeSummary s{};
        EXPECT_EQ(change(kCMS, &s, mode), SWMM_ERR_BADPARAM) << "mode " << mode;
        EXPECT_EQ(s.blocked, 1);
        const auto rows = details(e);
        ASSERT_FALSE(rows.empty());
        EXPECT_EQ(rows[0].kind, SWMM_UNITS_DETAIL_REVIEW);
        EXPECT_EQ(rows[0].subject, "2D_MESH_FILE");
        const std::string b =
            written("undeclared_cfs_blocked_mode" + std::to_string(mode) + ".inp");
        EXPECT_TRUE(a == b) << firstDiff(a, b);
    }

    SWMM_UnitsChangeSummary s{};
    ASSERT_EQ(change(kGPM, &s), SWMM_OK);
    const auto rows = details(e);
    writeListing(outDir() / "listing_undeclared_CFS_to_GPM.txt", s, rows);
    EXPECT_EQ(s.blocked, 0);
    EXPECT_FALSE(hasDetail(rows, SWMM_UNITS_DETAIL_REVIEW, "COORDINATES"));
    const std::string b = written("undeclared_cfs_after_gpm.inp");
    EXPECT_EQ(b.find(kMarker), std::string::npos) << "a same-system change declares nothing";
    expectMeshKept(a, b);
    EXPECT_REL(num(row(b, "2D_BOUNDARY_CONDITIONS", {"0", "0"}), 3),
               0.05 * kM3sPerCfs / kM3sPerGpm);
    EXPECT_EQ(section(a, "2D_NODE_COUPLING"), section(b, "2D_NODE_COUPLING"));
    EXPECT_EQ(section(a, "2D_AQUIFER"), section(b, "2D_AQUIFER"));
}

// Case 4: a mesh declared in metres. The change is allowed and the mesh is left alone.
TEST_F(UnitsChange2D, DeclaredMeshIsUntouched) {
    open(variant("declared_cfs", kCFS, true));
    const std::string a = written("declared_cfs_before.inp");
    ASSERT_NE(a.find(kMarker), std::string::npos);
    SWMM_UnitsChangeSummary s{};
    ASSERT_EQ(change(kCMS, &s), SWMM_OK);
    const auto rows = details(e);
    writeListing(outDir() / "listing_declared_CFS_to_CMS.txt", s, rows);
    EXPECT_EQ(s.blocked, 0);
    EXPECT_TRUE(hasDetail(rows, SWMM_UNITS_DETAIL_REVIEW, "COORDINATES"));
    const std::string b = written("declared_cfs_after_cms.inp");
    EXPECT_NE(b.find(kMarker), std::string::npos);
    expectMeshKept(a, b);
    EXPECT_REL(opt(row(b, "2D_NODE_COUPLING", {"J1"}), "D"), 1.2 * kFt);
}

// A -> B -> A returns the written model byte for byte, for all 30 ordered pairs, from values as
// authored in A (see test_units_change_roundtrip.cpp for why not from converted ones).
TEST_F(UnitsChange2D, AToBToAIsExactForAllThirtyPairs) {
    for (int a = 0; a < 6; ++a)
        for (int b = 0; b < 6; ++b) {
            if (a == b)
                continue;
            open(variant(std::string("declared_authored_") + kUnits[a], a, true));
            SWMM_UnitsChangeSummary s{};
            const std::string pair = std::string(kUnits[a]) + "_" + kUnits[b];
            const std::string t0 = written("rt_start_" + pair + ".inp");
            ASSERT_EQ(change(b, &s), SWMM_OK) << pair;
            ASSERT_EQ(change(a, &s), SWMM_OK) << pair;
            const std::string t2 = written("rt_back_" + pair + ".inp");
            EXPECT_TRUE(t0 == t2) << pair << " " << firstDiff(t0, t2);
        }
}
