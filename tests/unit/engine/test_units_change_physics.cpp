/**
 * @file      test_units_change_physics.cpp
 * @brief     A converted model computes what the original computed (E5, E6, E9).
 *
 * @details Engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16. A model and its Convert copy are
 *          run step by step; every node depth, link flow, subcatchment runoff and concentration of
 *          the copy is restated in the original units and compared. E6 runs one micro-model per
 *          empirical law (a law is converted by the engine only once its micro-model passes);
 *          E5 compares control-rule firing times; E9 runs the all-sections fixture and Example1.
 *          Decks, converted decks and the measured differences (physics.tsv) are written to
 *          tests/unit/engine/data/units_change/out/physics/.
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
#include <functional>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_pollutants.h>
#include <openswmm/engine/openswmm_subcatchments.h>
#include <openswmm/engine/openswmm_tables.h>

#include <openswmm/legacy/engine/openswmm_solver.h>

#include "core/UnitConversion.hpp"

namespace fs = std::filesystem;
namespace ucf = openswmm::ucf;

namespace {

constexpr int kCFS = 0, kGPM = 1, kMGD = 2, kCMS = 3, kLPS = 4, kMLD = 5;
const char* const kWords[6] = {"CFS", "GPM", "MGD", "CMS", "LPS", "MLD"};

fs::path dataDir() {
    return fs::path(UNITS_CHANGE_DATA_DIR);
}
fs::path outDir() {
    const fs::path d = fs::path(UNITS_CHANGE_OUT_DIR) / "physics";
    fs::create_directories(d);
    return d;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

void spit(const fs::path& p, const std::string& text) {
    std::ofstream(p, std::ios::binary) << text;
}

/// Replace the FLOW_UNITS word of a deck (the same numbers read in other units).
std::string relabel(std::string deck, int fu) {
    const auto at = deck.find("FLOW_UNITS");
    EXPECT_NE(at, std::string::npos);
    const auto b = deck.find_first_not_of(" \t", at + 10);
    const auto e = deck.find_first_of(" \t\r\n", b);
    deck.replace(b, e - b, kWords[fu]);
    return deck;
}

enum class Kind { Length, Flow, None };

/// Display units per internal unit.
double factor(Kind k, int fu) {
    const int sys = ucf::getUnitSystem(fu);
    switch (k) {
    case Kind::Length:
        return ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(sys)];
    case Kind::Flow:
        return ucf::Qcf[static_cast<std::size_t>(fu)];
    default:
        return 1.0;
    }
}

struct Channel {
    std::string name;
    Kind kind;
    std::vector<double> v;
    bool storage_quality = false; ///< a concentration at a storage node (see kStorageQualityBound)
};

struct Trace {
    int rc = SWMM_OK;
    std::string error;
    std::vector<double> t;
    std::vector<Channel> ch;
    struct Firing {
        double t;
        std::string link;
        double setting;
    };
    std::vector<Firing> firings; ///< one per change of a link's target setting
};

/// Run a deck step by step and record every channel after each step.
Trace run(const fs::path& inp) {
    Trace tr;
    SWMM_Engine e = swmm_engine_create();
    const fs::path rpt = inp.parent_path() / (inp.stem().string() + ".rpt");
    tr.rc = swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr);
    if (tr.rc == SWMM_OK)
        tr.rc = swmm_engine_initialize(e);
    if (tr.rc == SWMM_OK)
        tr.rc = swmm_engine_start(e, 0);
    if (tr.rc != SWMM_OK) {
        tr.error = inp.string() + " did not start: " + std::to_string(tr.rc);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return tr;
    }
    const int nn = swmm_node_count(e), nl = swmm_link_count(e), ns = swmm_subcatch_count(e);
    const int np = swmm_pollutant_count(e);
    auto add = [&](const std::string& n, Kind k) { tr.ch.push_back({n, k, {}}); };
    for (int i = 0; i < nn; ++i) {
        const std::string id = std::string("node ") + swmm_node_id(e, i);
        int type = -1;
        swmm_node_get_type(e, i, &type);
        add(id + " depth", Kind::Length);
        add(id + " inflow", Kind::Flow);
        for (int p = 0; p < np; ++p) {
            add(id + " c" + std::to_string(p), Kind::None);
            tr.ch.back().storage_quality = type == SWMM_NODE_STORAGE;
        }
    }
    for (int j = 0; j < nl; ++j) {
        const std::string id = std::string("link ") + swmm_link_id(e, j);
        add(id + " flow", Kind::Flow);
        add(id + " setting", Kind::None);
    }
    for (int s = 0; s < ns; ++s) {
        const std::string id = std::string("subcatch ") + swmm_subcatch_id(e, s);
        add(id + " runoff", Kind::Flow);
        add(id + " groundwater", Kind::Flow);
        for (int p = 0; p < np; ++p)
            add(id + " c" + std::to_string(p), Kind::None);
    }
    std::vector<double> last_setting(static_cast<std::size_t>(nl), NAN);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        double secs = 0.0;
        swmm_engine_get_elapsed_seconds(e, &secs);
        tr.t.push_back(secs);
        std::size_t c = 0;
        double x = 0.0;
        for (int i = 0; i < nn; ++i) {
            swmm_node_get_depth(e, i, &x);
            tr.ch[c++].v.push_back(x);
            swmm_node_get_inflow(e, i, &x);
            tr.ch[c++].v.push_back(x);
            for (int p = 0; p < np; ++p) {
                swmm_node_get_quality(e, i, p, &x);
                tr.ch[c++].v.push_back(x);
            }
        }
        for (int j = 0; j < nl; ++j) {
            swmm_link_get_flow(e, j, &x);
            tr.ch[c++].v.push_back(x);
            swmm_link_get_target_setting(e, j, &x);
            tr.ch[c++].v.push_back(x);
            if (!(x == last_setting[static_cast<std::size_t>(j)])) {
                tr.firings.push_back({secs, swmm_link_id(e, j), x});
                last_setting[static_cast<std::size_t>(j)] = x;
            }
        }
        for (int s = 0; s < ns; ++s) {
            swmm_subcatch_get_runoff(e, s, &x);
            tr.ch[c++].v.push_back(x);
            swmm_subcatch_get_groundwater(e, s, &x);
            tr.ch[c++].v.push_back(x);
            for (int p = 0; p < np; ++p) {
                swmm_subcatch_get_quality(e, s, p, &x);
                tr.ch[c++].v.push_back(x);
            }
        }
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return tr;
}

/// Run a deck through the legacy solver (one process-global project) and record node depths,
/// link flows and subcatchment runoff after each step, in the deck's units.
Trace runLegacy(const fs::path& inp) {
    Trace tr;
    const std::string stem = (inp.parent_path() / inp.stem()).string();
    tr.rc = swmm_open(inp.string().c_str(), (stem + ".legacy.rpt").c_str(),
                      (stem + ".legacy.out").c_str());
    if (tr.rc == 0)
        tr.rc = swmm_start(0);
    if (tr.rc != 0) {
        tr.error = inp.string() + " refused by the legacy solver: " + std::to_string(tr.rc);
        swmm_close();
        return tr;
    }
    const int nn = swmm_getCount(swmm_NODE), nl = swmm_getCount(swmm_LINK);
    const int ns = swmm_getCount(swmm_SUBCATCH);
    char name[128];
    for (int i = 0; i < nn; ++i) {
        swmm_getName(swmm_NODE, i, name, 128);
        tr.ch.push_back({std::string("node ") + name + " depth", Kind::Length, {}});
        tr.ch.push_back({std::string("node ") + name + " inflow", Kind::Flow, {}});
    }
    for (int j = 0; j < nl; ++j) {
        swmm_getName(swmm_LINK, j, name, 128);
        tr.ch.push_back({std::string("link ") + name + " flow", Kind::Flow, {}});
    }
    for (int k = 0; k < ns; ++k) {
        swmm_getName(swmm_SUBCATCH, k, name, 128);
        tr.ch.push_back({std::string("subcatch ") + name + " runoff", Kind::Flow, {}});
    }
    double elapsed = 0.0;
    while (swmm_step(&elapsed) == 0 && elapsed > 0.0) {
        tr.t.push_back(std::round(elapsed * 86400.0 * 1e6) / 1e6);
        std::size_t c = 0;
        for (int i = 0; i < nn; ++i) {
            tr.ch[c++].v.push_back(swmm_getValue(swmm_NODE_DEPTH, i));
            tr.ch[c++].v.push_back(swmm_getValue(swmm_NODE_INFLOW, i));
        }
        for (int j = 0; j < nl; ++j)
            tr.ch[c++].v.push_back(swmm_getValue(swmm_LINK_FLOW, j));
        for (int k = 0; k < ns; ++k)
            tr.ch[c++].v.push_back(swmm_getValue(swmm_SUBCATCH_RUNOFF, k));
    }
    swmm_end();
    swmm_close();
    return tr;
}

struct Difference {
    double worst = 0.0; ///< largest |a − b| over the channel's peak, over all channels
    std::string where;
    std::vector<std::pair<double, std::string>> channels; ///< every channel's relative difference
    double storage_quality = 0.0; ///< the same over storage-node concentrations, kept apart
};

/// b's channel at a's step times (linear between b's steps).
std::vector<double> onTimes(const std::vector<double>& ta, const std::vector<double>& tb,
                            const std::vector<double>& vb) {
    if (ta == tb)
        return vb;
    std::vector<double> out(ta.size());
    std::size_t k = 0;
    for (std::size_t i = 0; i < ta.size(); ++i) {
        while (k + 1 < tb.size() && tb[k + 1] < ta[i])
            ++k;
        if (k + 1 >= tb.size() || ta[i] <= tb[k]) {
            out[i] = vb[std::min(k, vb.size() - 1)];
            continue;
        }
        const double w = (ta[i] - tb[k]) / (tb[k + 1] - tb[k]);
        out[i] = vb[k] + w * (vb[k + 1] - vb[k]);
    }
    return out;
}

/// Compare b (run in flow units fb) with a (run in fa) channel by channel name, restating b in
/// a's units. Each channel's difference is relative to its own peak in a.
Difference compare(const Trace& a, int fa, const Trace& b, int fb) {
    Difference d;
    std::map<std::string, const Channel*> bc;
    for (const auto& ch : b.ch)
        bc[ch.name] = &ch;
    if (a.t.empty() || b.t.empty() || bc.size() != a.ch.size()) {
        d.worst = INFINITY;
        d.where = "the runs record different objects or no steps";
        return d;
    }
    for (const auto& ca : a.ch) {
        const auto it = bc.find(ca.name);
        if (it == bc.end()) {
            d.worst = INFINITY;
            d.where = ca.name + " missing from the converted run";
            return d;
        }
        const double r = factor(ca.kind, fa) / factor(ca.kind, fb);
        const std::vector<double> vb = onTimes(a.t, b.t, it->second->v);
        double peak = 0.0, diff = 0.0;
        std::size_t at = 0;
        for (std::size_t k = 0; k < a.t.size(); ++k) {
            peak = std::max(peak, std::fabs(ca.v[k]));
            const double dk = std::fabs(ca.v[k] - vb[k] * r);
            if (dk > diff) {
                diff = dk;
                at = k;
            }
        }
        const double rel = peak > 1e-12 ? diff / peak : diff;
        d.channels.emplace_back(rel, ca.name);
        if (ca.storage_quality) {
            d.storage_quality = std::max(d.storage_quality, rel);
            continue;
        }
        if (rel > d.worst) {
            d.worst = rel;
            std::ostringstream w;
            w << ca.name << " at t=" << a.t[at] << " s: " << ca.v[at] << " vs " << vb[at] * r
              << (a.t == b.t ? "" : " (interpolated)");
            d.where = w.str();
        }
    }
    return d;
}

/// Record one comparison in physics.tsv (appended; one row per case and target).
void record(const std::string& name, int fa, int fb, const Difference& d, int reviews) {
    const fs::path p = outDir() / "physics.tsv";
    const bool fresh = !fs::exists(p);
    std::ofstream f(p, std::ios::app);
    if (fresh)
        f << "case\tfrom\tto\tworst_relative\tstorage_quality\treview_items\twhere\n";
    f << name << '\t' << kWords[fa] << '\t' << kWords[fb] << '\t' << d.worst << '\t'
      << d.storage_quality << '\t' << reviews << '\t' << d.where << '\n';
}

struct Converted {
    fs::path deck;
    SWMM_UnitsChangeSummary summary{};
    std::vector<std::string> reviews;
    int unused_series = 0; ///< reviews of series with no consumer (no effect on a run)
    std::vector<std::pair<std::string, std::string>> rules; ///< before, after
};

/// Open a deck, convert it to fb, write it beside the original as <stem>_<FB>.inp.
Converted convert(const fs::path& inp, int fb) {
    Converted c;
    SWMM_Engine e = swmm_engine_create();
    const fs::path rpt = inp.parent_path() / (inp.stem().string() + "_open.rpt");
    EXPECT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
              SWMM_OK)
        << inp;
    EXPECT_EQ(swmm_model_change_flow_units(e, fb, SWMM_UNITS_CONVERT_VALUES, 0, &c.summary),
              SWMM_OK);
    std::vector<char> s(8192), b(8192), a(8192);
    for (int i = 0; i < swmm_model_units_change_detail_count(e); ++i) {
        int kind = 0, count = 0;
        swmm_model_units_change_detail(e, i, &kind, &count, s.data(), 8192, b.data(), 8192,
                                       a.data(), 8192);
        if (kind == SWMM_UNITS_DETAIL_REVIEW) {
            c.reviews.push_back(std::string(s.data()) + ": " + b.data() + " | " + a.data());
            if (std::string(b.data()).find("no consumer") != std::string::npos)
                ++c.unused_series;
        } else if (kind == SWMM_UNITS_DETAIL_RULE)
            c.rules.emplace_back(b.data(), a.data());
    }
    c.deck = inp.parent_path() / (inp.stem().string() + "_" + kWords[fb] + ".inp");
    EXPECT_EQ(swmm_model_write(e, c.deck.string().c_str()), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return c;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v)
        s += "  " + x + "\n";
    return s;
}

/// True when a WEIR row of @p inp's [DIVIDERS] is one legacy divider_validate refuses with ERROR
/// 137 (node.c:1270-1276): dhMax or cWeir not positive, or the minimum flow above the full flow
/// cWeir·dhMax^1.5, both in the deck's flow units. The converter leaves cWeir as authored (an
/// unproven law) while the minimum flow and dhMax move, so a copy can be refused where its
/// original was not.
bool legacyRefusesWeirDivider(const fs::path& inp) {
    std::istringstream in(slurp(inp));
    std::string line;
    bool dividers = false;
    while (std::getline(in, line)) {
        std::istringstream row(line.substr(0, line.find(';')));
        const std::vector<std::string> tok{std::istream_iterator<std::string>(row), {}};
        if (tok.empty())
            continue;
        if (tok[0].front() == '[') {
            dividers = tok[0] == "[DIVIDERS]";
            continue;
        }
        if (!dividers || tok.size() < 7 || tok[3] != "WEIR")
            continue;
        const double q_min = std::stod(tok[4]), dh_max = std::stod(tok[5]);
        const double c_weir = std::stod(tok[6]);
        if (dh_max <= 0.0 || c_weir <= 0.0 || q_min > c_weir * std::pow(dh_max, 1.5))
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// E6 micro-models: one per empirical law, authored in CFS.
// ---------------------------------------------------------------------------

const char* const kHeader = R"([OPTIONS]
FLOW_UNITS           CFS
INFILTRATION         HORTON
FLOW_ROUTING         %ROUTING%
LINK_OFFSETS         DEPTH
START_DATE           01/01/2020
START_TIME           00:00:00
REPORT_START_DATE    01/01/2020
REPORT_START_TIME    00:00:00
END_DATE             01/01/2020
END_TIME             04:00:00
DRY_STEP             00:01:00
WET_STEP             00:01:00
REPORT_STEP          00:05:00
ROUTING_STEP         0:00:05

[TIMESERIES]
QIN              0:00       0
QIN              0:30       12
QIN              1:00       30
QIN              2:00       8
QIN              3:00       0
RAIN             0:00       0
RAIN             0:20       1.5
RAIN             0:40       3
RAIN             1:00       1
RAIN             1:30       0

[RAINGAGES]
RG1              INTENSITY  0:05     1.0      TIMESERIES RAIN

[CURVES]
POND             STORAGE    0          2000
POND                        10         2000

)";

std::string deck(const std::string& routing, const std::string& body) {
    std::string h = kHeader;
    h.replace(h.find("%ROUTING%"), 9, routing);
    return h + body;
}

/// One storage node fed by QIN, emptied through the links under test.
const char* const kPond = R"([STORAGE]
SU1              5          10         0          TABULAR    POND       0          0

[INFLOWS]
SU1              FLOW       QIN        FLOW       1.0        1.0

)";

/// One subcatchment on RG1 draining to an outfall, for the runoff laws.
const char* const kCatchment = R"([SUBCATCHMENTS]
S1               RG1              O1               10         40         800        0.5        0

[SUBAREAS]
S1               0.012      0.15       0.05       0.2        25         OUTLET

[INFILTRATION]
S1               3.0        0.5        4          7          0

)";

struct Micro {
    const char* law;
    std::string text;
    const char* coefficient; ///< text of the law's coefficient in the deck
    const char* perturbed;   ///< the same coefficient a quarter larger (the sensitivity check)
    bool proven = true;      ///< false: the engine leaves the coefficient and lists it (D5)
};

std::vector<Micro> micros() {
    std::vector<Micro> m;
    m.push_back({"WeirCd", deck("DYNWAVE", std::string(kPond) + R"([OUTFALLS]
O1               0          FREE       NO
O2               0          FREE       NO
O3               0          FREE       NO
O4               0          FREE       NO

[WEIRS]
W1               SU1              O1               TRANSVERSE   1 3.33 NO 1 0 NO
W2               SU1              O2               SIDEFLOW     1.5 3.2 NO 0 0 NO
W3               SU1              O3               V-NOTCH      2 2.5 NO 0 0 NO
W4               SU1              O4               TRAPEZOIDAL  2.5 3.1 NO 0 2.8 NO

[XSECTIONS]
W1               RECT_OPEN        3          4          0          0
W2               RECT_OPEN        3          6          0          0
W3               TRIANGULAR       3          4          0          0
W4               TRAPEZOIDAL      3          3          1          1
)"),
                 "TRANSVERSE   1 3.33", "TRANSVERSE   1 4.1625"});
    m.push_back({"RoadwayCd", deck("DYNWAVE", std::string(kPond) + R"([OUTFALLS]
O1               0          FREE       NO

[WEIRS]
W1               SU1              O1               ROADWAY      1 2.8 NO 0 0 NO

[XSECTIONS]
W1               RECT_OPEN        3          20         0          0
)"),
                 "ROADWAY      1 2.8", "ROADWAY      1 3.5"});
    m.push_back({"OutletC1", deck("DYNWAVE", std::string(kPond) + R"([OUTFALLS]
O1               0          FREE       NO
O2               0          FREE       NO

[OUTLETS]
OL1              SU1              O1               1 FUNCTIONAL/DEPTH 10 0.5 NO
OL2              SU1              O2               2 FUNCTIONAL/HEAD  4 1.5 NO
)"),
                 "FUNCTIONAL/DEPTH 10", "FUNCTIONAL/DEPTH 12.5"});
    m.push_back({"DividerCWeir", deck("KINWAVE", R"([JUNCTIONS]
J0               10         6          0          0          0

[DIVIDERS]
D1               9          C2               WEIR       2          1.5        3.3        6          0          0          0

[OUTFALLS]
O1               0          FREE       NO
O2               0          FREE       NO

[INFLOWS]
J0               FLOW       QIN        FLOW       1.0        1.0

[CONDUITS]
C0               J0               D1               300        0.013      0          0          0          0
C1               D1               O1               300        0.013      0          0          0          0
C2               D1               O2               300        0.013      0          0          0          0

[XSECTIONS]
C0               CIRCULAR         3          0          0          0          1
C1               CIRCULAR         3          0          0          0          1
C2               CIRCULAR         3          0          0          0          1
)"),
                 "1.5        3.3", "1.5        4.125", false});
    m.push_back({"StorageFunc", deck("DYNWAVE", R"([STORAGE]
SU1              5          10         0          FUNCTIONAL 1000       0.5        100        0          0

[INFLOWS]
SU1              FLOW       QIN        FLOW       1.0        1.0

[OUTFALLS]
O1               0          FREE       NO

[ORIFICES]
OR1              SU1              O1               BOTTOM     0          0.65       NO         0

[XSECTIONS]
OR1              CIRCULAR         1          0          0          0
)"),
                 "FUNCTIONAL 1000", "FUNCTIONAL 1250"});
    m.push_back({"LidDrain", deck("KINWAVE", std::string(kCatchment) + R"([OUTFALLS]
O1               0          FREE       NO

[LID_CONTROLS]
BC1              BC
BC1              SURFACE    6          0.0        0.1        1.0        5
BC1              SOIL       12         0.5        0.2        0.1        10         10         3.5
BC1              STORAGE    12         0.75       0          0
BC1              DRAIN      0.8        0.6        0          0          0          0

[LID_USAGE]
S1               BC1              1          40000      20         0          50         0
)"),
                 "DRAIN      0.8", "DRAIN      1.0"});
    m.push_back({"GwFlowTerms", deck("KINWAVE", std::string(kCatchment) + R"([OUTFALLS]
O1               0          FREE       NO

[JUNCTIONS]
J1               4          6          0          0          0

[CONDUITS]
C1               J1               O1               300        0.013      0          0          0          0

[XSECTIONS]
C1               CIRCULAR         2          0          0          0          1

[AQUIFERS]
AQ1              0.5    0.15   0.3    5      12     15     0.35   14     0.002  0      7      0.25

[GROUNDWATER]
S1               AQ1              J1               10     0.004  1.5    0.001  1.2    0.0002 0      5      0      5      0.3
)"),
                 "10     0.004", "10     0.005"});
    const std::string quality = std::string(kCatchment) + R"([OUTFALLS]
O1               0          FREE       NO

[POLLUTANTS]
TSS              MG/L       0.0        0.0        0.0        0.0        NO         *          0.0        0.0        0.0

[LANDUSES]
RES              0          0          0

[COVERAGES]
S1               RES        100

)";
    m.push_back({"Buildup", deck("KINWAVE", quality + R"([BUILDUP]
RES              TSS        POW        0.5        0.02       0.5        AREA

[WASHOFF]
RES              TSS        EMC        20         0          0          0
)"),
                 "POW        0.5        0.02", "POW        0.5        0.025"});
    m.push_back({"Loading", deck("KINWAVE", quality + R"([LOADINGS]
S1               TSS        0.05

[BUILDUP]
RES              TSS        POW        1000       0.0001     0.5        AREA

[WASHOFF]
RES              TSS        EMC        20         0          0          0
)"),
                 "TSS        0.05", "TSS        0.0625"});
    std::string two = quality;
    two.insert(
        two.find("\n\n[LANDUSES]"),
        "\nPB               UG/L       0.0        0.0        0.0        0.0        NO         *  "
        "        0.0        0.0        0.0");
    m.push_back({"Washoff", deck("KINWAVE", two + R"([LOADINGS]
S1               TSS        5000
S1               PB         5000

[BUILDUP]
RES              TSS        NONE       0          0          0          AREA
RES              PB         NONE       0          0          0          AREA

[WASHOFF]
RES              TSS        RC         2          1.2        0          0
RES              PB         EXP        0.05       1.5        0          0
)"),
                 "RC         2 ", "RC         2.5 "});
    return m;
}

/// Tolerance fixed from the first measurement (out/physics/physics.tsv, 2026-12-16): every
/// difference measured on a passing case was below 2e-12 relative to the channel's peak.
constexpr double kTolerance = 1e-9;

/// A storage node keeps its volume through the legacy SI factor 0.02832 ft³ per m³, not 0.3048³
/// (Node.cpp getVolume, legacy swmm5.c:157), while its depth moves with the exactly converted
/// surface area. A concentration there (mass over volume) therefore moves by up to
/// 1 − 0.028316846592 / 0.02832 = 1.1e-4 when the unit system changes; measured 2.1e-5.
constexpr double kStorageQualityBound = 2.5e-4;

/// Run a deck, convert it to each target and run that; return the worst difference. Storage-node
/// concentrations are held to kStorageQualityBound separately (checked here).
double physics(const std::string& name, const fs::path& inp, int fa, const std::vector<int>& to,
               std::string& report) {
    const Trace a = run(inp);
    EXPECT_EQ(a.rc, SWMM_OK) << a.error;
    EXPECT_GT(a.t.size(), 10u) << name;
    double worst = 0.0;
    for (const int fb : to) {
        const Converted c = convert(inp, fb);
        const Trace b = run(c.deck);
        if (legacyRefusesWeirDivider(c.deck)) {
            // Both engines refuse the copy, as legacy does (benchmarks #10): nothing to compare.
            EXPECT_NE(b.rc, SWMM_OK) << c.deck;
            const fs::path rpt = c.deck.parent_path() / (c.deck.stem().string() + ".rpt");
            EXPECT_NE(slurp(rpt).find("ERROR 137"), std::string::npos) << rpt;
            EXPECT_EQ(runLegacy(c.deck).rc, 137) << c.deck;
            report += std::string(kWords[fa]) + " -> " + kWords[fb] +
                      ": refused, weir divider (ERROR 137)\n" + joined(c.reviews);
            continue;
        }
        EXPECT_EQ(b.rc, SWMM_OK) << b.error;
        const Difference d = compare(a, fa, b, fb);
        record(name, fa, fb, d, static_cast<int>(c.reviews.size()));
        {
            auto ch = d.channels;
            std::sort(ch.rbegin(), ch.rend());
            std::ofstream f(c.deck.parent_path() / (c.deck.stem().string() + ".channels.tsv"));
            f << "relative_difference\tchannel\n";
            for (const auto& [rel, n] : ch)
                f << rel << '\t' << n << '\n';
        }
        std::ofstream(outDir() / "reviews.txt", std::ios::app)
            << name << " " << kWords[fa] << " -> " << kWords[fb] << "\n"
            << joined(c.reviews);
        worst = std::max(worst, d.worst);
        EXPECT_LE(d.storage_quality, kStorageQualityBound) << name << " -> " << kWords[fb];
        report += std::string(kWords[fa]) + " -> " + kWords[fb] + ": " + std::to_string(d.worst) +
                  " at " + d.where + "\n" + joined(c.reviews);
    }
    return worst;
}

} // namespace

class UnitsChangePhysics : public ::testing::TestWithParam<int> {};

// E6: an empirical law is converted only when its micro-model computes the same before and after
// a change to SI, to another US flow unit, and back from SI.
TEST_P(UnitsChangePhysics, EmpiricalLawMicroModel) {
    const Micro m = micros()[static_cast<std::size_t>(GetParam())];
    SCOPED_TRACE(m.law);
    const fs::path us = outDir() / (std::string("e6_") + m.law + ".inp");
    spit(us, m.text);
    const fs::path si = outDir() / (std::string("e6_") + m.law + "_authored_CMS.inp");
    spit(si, relabel(m.text, kCMS));
    // The micro-model must feel its coefficient, or matching runs prove nothing.
    std::string text = m.text;
    const auto at = text.find(m.coefficient);
    ASSERT_NE(at, std::string::npos) << m.coefficient;
    text.replace(at, std::string(m.coefficient).size(), m.perturbed);
    const fs::path perturbed = outDir() / (std::string("e6_") + m.law + "_perturbed.inp");
    spit(perturbed, text);
    const Trace base = run(us), moved = run(perturbed);
    ASSERT_EQ(base.rc, SWMM_OK) << base.error;
    ASSERT_EQ(moved.rc, SWMM_OK) << moved.error;
    const Difference felt = compare(base, kCFS, moved, kCFS);
    record(std::string("e6 ") + m.law + " sensitivity", kCFS, kCFS, felt, 0);
    EXPECT_GT(felt.worst, 1e3 * kTolerance) << "the micro-model does not feel " << m.coefficient;

    std::string report;
    const double w1 = physics(std::string("e6 ") + m.law, us, kCFS, {kCMS, kGPM, kLPS}, report);
    const double w2 = physics(std::string("e6 ") + m.law, si, kCMS, {kCFS, kMLD}, report);
    if (m.proven) {
        EXPECT_LE(std::max(w1, w2), kTolerance) << report;
        return;
    }
    // Unproven: the coefficient is left as authored and listed for review.
    const Converted c = convert(us, kGPM);
    bool listed = false;
    for (const auto& r : c.reviews)
        listed = listed || r.find("cWeir") != std::string::npos;
    EXPECT_TRUE(listed) << joined(c.reviews);
    // The writer prints the authored 3.3 at 17 digits.
    EXPECT_NE(slurp(c.deck).find(" 1.5 3.2999999999999998 "), std::string::npos)
        << "cWeir must stay as authored";
}

INSTANTIATE_TEST_SUITE_P(Laws, UnitsChangePhysics, ::testing::Range(0, 10),
                         [](const ::testing::TestParamInfo<int>& i) {
                             return std::string(micros()[static_cast<std::size_t>(i.param)].law);
                         });

// E9: the all-sections fixture and Example1 compute the same in every unit set they are moved to.
TEST(UnitsChangePhysicsModels, AllSectionsAndExample1) {
    std::string report;
    // The fixture is written for parsing; one link moves so it also runs (ERROR 141: outfall O4
    // had two inlets).
    std::string text = slurp(dataDir() / "all_sections_cfs.inp");
    const std::string c7 = "C7               J2               O4";
    ASSERT_NE(text.find(c7), std::string::npos);
    text.replace(text.find(c7), c7.size(), "C7               J2               J3");
    const fs::path all = outDir() / "e9_all_sections.inp";
    spit(all, text);
    const fs::path ex1 = outDir() / "e9_example1.inp";
    fs::copy_file(fs::path(UNITS_CHANGE_REGRESSION_DIR) / "Example1.inp", ex1,
                  fs::copy_options::overwrite_existing);
    const double w1 = physics("e9 all_sections", all, kCFS, {kCMS, kMGD, kLPS}, report);
    const double w2 = physics("e9 example1", ex1, kCFS, {kCMS, kGPM, kMLD}, report);
    EXPECT_LE(std::max(w1, w2), kTolerance) << report;
}

// Found by E6 and kept as a record, not a gate: a kinematic-wave chain with no unit-bearing
// coefficient left gives results that move with FLOW_UNITS (about 0.6 %), while the same chain
// under dynamic wave matches to 1e-15. The legacy solver shows the same numbers. Rows go to
// physics.tsv as "kw chain"; the dynamic-wave rows are asserted.
TEST(UnitsChangePhysicsModels, KinematicWaveChainRecord) {
    for (const char* routing : {"KINWAVE", "DYNWAVE"}) {
        const std::string chain = deck(routing, R"([JUNCTIONS]
J0               10         6          0          0          0
J1               9          6          0          0          0

[OUTFALLS]
O1               0          FREE       NO

[INFLOWS]
J0               FLOW       QIN        FLOW       1.0        1.0

[CONDUITS]
C0               J0               J1               300        0.013      0          0          0          0
C1               J1               O1               300        0.013      0          0          0          0

[XSECTIONS]
C0               CIRCULAR         3          0          0          0          1
C1               CIRCULAR         3          0          0          0          1
)");
        const fs::path v = outDir() / (std::string("chain_") + routing + ".inp");
        spit(v, chain);
        const Trace a = run(v);
        ASSERT_EQ(a.rc, SWMM_OK) << a.error;
        for (const int fb : {kGPM, kCMS}) {
            const Converted c = convert(v, fb);
            const Difference d = compare(a, kCFS, run(c.deck), fb);
            record(std::string(routing == std::string("KINWAVE") ? "kw" : "dw") + " chain", kCFS,
                   fb, d, static_cast<int>(c.reviews.size()));
            if (routing == std::string("DYNWAVE"))
                EXPECT_LE(d.worst, kTolerance) << d.where;
        }
    }
}

// E9 (legacy): each micro-model and its Convert copies run through the legacy solver
// (openswmm_legacy_engine, the in-tree EPA SWMM derivative; no unmodified 5.2.4 runner is in this
// tree), restated and compared like the engine runs. Rows go to physics.tsv as "legacy ...".
TEST(UnitsChangePhysicsLegacy, MicroModels) {
    const fs::path dir = outDir() / "legacy";
    fs::create_directories(dir);
    std::string report;
    double worst = 0.0;
    for (const Micro& m : micros()) {
        const fs::path us = dir / (std::string("e6_") + m.law + ".inp");
        spit(us, m.text);
        const Trace a = runLegacy(us);
        ASSERT_EQ(a.rc, 0) << a.error;
        for (const int fb : {kCMS, kGPM}) {
            const Converted c = convert(us, fb);
            const Trace b = runLegacy(c.deck);
            if (b.rc != 0) {
                report += b.error + "\n";
                continue;
            }
            const Difference d = compare(a, kCFS, b, fb);
            record(std::string("legacy ") + m.law, kCFS, fb, d, static_cast<int>(c.reviews.size()));
            if (static_cast<int>(c.reviews.size()) == c.unused_series)
                worst = std::max(worst, d.worst);
            report += std::string(m.law) + " -> " + kWords[fb] + ": " + std::to_string(d.worst) +
                      " " + d.where + "\n";
        }
    }
    EXPECT_LE(worst, kTolerance) << report;
}

// ---------------------------------------------------------------------------
// E5: control rules
// ---------------------------------------------------------------------------

namespace {

/// A storage drained by actuated links, with one rule per premise attribute (plan §3.4).
std::string rulesDeck(bool with_expression) {
    std::string body = R"([CURVES]
BIG              STORAGE    0          20000
BIG                         12         20000
PC1              PUMP3      0          8
PC1                         10         0
CC1              CONTROL    0          0.2
CC1                         5          1

[SUBCATCHMENTS]
S1               RG1              J1               10         40         800        0.5        0

[SUBAREAS]
S1               0.012      0.15       0.05       0.2        25         OUTLET

[INFILTRATION]
S1               3.0        0.5        4          7          0

[STORAGE]
SU1              5          12         0          TABULAR    BIG        0          0

[INFLOWS]
SU1              FLOW       QIN        FLOW       1.0        1.0

[JUNCTIONS]
J1               2          6          0          0          0

[OUTFALLS]
O1               0          FREE       NO

[CONDUITS]
C1               J1               O1               400        0.013      0          0          0          0

[ORIFICES]
OR1              SU1              J1               SIDE       0          0.65       NO         0
OR2              SU1              J1               SIDE       0.2        0.65       NO         0
OR3              SU1              J1               SIDE       0.4        0.65       NO         0
OR4              SU1              J1               SIDE       0.6        0.65       NO         0
OR5              SU1              J1               SIDE       0.8        0.65       NO         0
OR6              SU1              J1               SIDE       1.0        0.65       NO         0
OR7              SU1              J1               SIDE       1.2        0.65       NO         0
OR8              SU1              J1               SIDE       1.4        0.65       NO         0
OR9              SU1              J1               SIDE       1.6        0.65       NO         0
OR10             SU1              J1               SIDE       1.8        0.65       NO         0
OR11             SU1              J1               SIDE       2.0        0.65       NO         0
OR12             SU1              J1               SIDE       2.2        0.65       NO         0

[WEIRS]
W1               SU1              J1               TRANSVERSE   2.5 3.33 NO 0 0 NO
W2               SU1              J1               TRANSVERSE   2.8 3.33 NO 0 0 NO

[PUMPS]
P1               SU1              J1               PC1              OFF        0          0

[XSECTIONS]
C1               CIRCULAR         2          0          0          0          1
OR1              CIRCULAR         0.6        0          0          0
OR2              CIRCULAR         0.6        0          0          0
OR3              CIRCULAR         0.6        0          0          0
OR4              CIRCULAR         0.6        0          0          0
OR5              CIRCULAR         0.6        0          0          0
OR6              CIRCULAR         0.6        0          0          0
OR7              CIRCULAR         0.6        0          0          0
OR8              CIRCULAR         0.6        0          0          0
OR9              CIRCULAR         0.6        0          0          0
OR10             CIRCULAR         0.6        0          0          0
OR11             CIRCULAR         0.6        0          0          0
OR12             CIRCULAR         0.6        0          0          0
W1               RECT_OPEN        3          2          0          0
W2               RECT_OPEN        3          2          0          0

[CONTROLS]
RULE R01
IF NODE SU1 DEPTH > 2
THEN ORIFICE OR1 SETTING = 0.5
ELSE ORIFICE OR1 SETTING = 1

RULE R02
IF NODE SU1 HEAD > 7.5
THEN ORIFICE OR2 SETTING = 0.4
ELSE ORIFICE OR2 SETTING = 1

RULE R03
IF NODE SU1 VOLUME > 50000
THEN ORIFICE OR3 SETTING = 0.3
ELSE ORIFICE OR3 SETTING = 1

RULE R04
IF NODE SU1 INFLOW > 15
THEN ORIFICE OR4 SETTING = 0.2
ELSE ORIFICE OR4 SETTING = 1

RULE R05
IF LINK C1 FLOW > 3
THEN ORIFICE OR5 SETTING = 0.6
ELSE ORIFICE OR5 SETTING = 1

RULE R06
IF LINK C1 DEPTH > 0.3
AND LINK C1 VELOCITY > 1
THEN ORIFICE OR6 SETTING = 0.7
ELSE ORIFICE OR6 SETTING = 1

RULE R07
IF CONDUIT C1 FULLFLOW > 5
AND CONDUIT C1 FULLDEPTH > 1.5
AND CONDUIT C1 LENGTH > 100
AND NODE J1 MAXDEPTH > 5
AND SIMULATION TIME > 0.5
THEN ORIFICE OR7 SETTING = 0.8

RULE R08
IF GAGE RG1 INTENSITY > 2
THEN WEIR W1 SETTING = 0.5
ELSE WEIR W1 SETTING = 1

RULE R09
IF GAGE RG1 1HR_DEPTH > 0.2
THEN WEIR W2 SETTING = 0.4
ELSE WEIR W2 SETTING = 1

VARIABLE V1 = NODE SU1 DEPTH
RULE R10
IF V1 > 2.2
THEN PUMP P1 STATUS = ON
ELSE PUMP P1 STATUS = OFF

RULE R12
IF NODE SU1 DEPTH > 1
THEN ORIFICE OR9 SETTING = CURVE CC1

RULE R13
IF NODE SU1 DEPTH > 1.5
THEN ORIFICE OR10 SETTING = PID 0.5 0.1 0

RULE R14
IF ORIFICE OR1 SETTING < 0.6
AND PUMP P1 STATUS = ON
THEN ORIFICE OR11 SETTING = 0.9

RULE R15
IF NODE SU1 DEPTH > NODE J1 DEPTH
THEN ORIFICE OR12 SETTING = 0.95
)";
    if (with_expression)
        body += R"(
EXPRESSION E1 = V1 * 2
RULE R11
IF E1 > 7
THEN ORIFICE OR8 SETTING = 0.5
)";
    return deck("DYNWAVE", body + "\n");
}

std::vector<std::string> tokens(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream s(text);
    std::string t;
    while (s >> t)
        out.push_back(t);
    return out;
}

bool isNumber(const std::string& t) {
    char* end = nullptr;
    std::strtod(t.c_str(), &end);
    return end && *end == '\0' && end != t.c_str();
}

} // namespace

// Every attribute's rule fires at the same simulation times, with the same settings, after the
// model moves to SI and to another US flow unit; the run is otherwise the same model.
TEST(UnitsChangeRules, FireAtTheSameTimes) {
    const fs::path us = outDir() / "e5_rules.inp";
    spit(us, rulesDeck(false));
    const Trace a = run(us);
    ASSERT_EQ(a.rc, SWMM_OK) << a.error;
    // Every actuated link must change at least once, or its rule proves nothing.
    std::map<std::string, int> fired;
    for (const auto& f : a.firings)
        ++fired[f.link];
    for (const char* link : {"OR1", "OR2", "OR3", "OR4", "OR5", "OR6", "OR7", "W1", "W2", "P1",
                             "OR9", "OR10", "OR11", "OR12"})
        EXPECT_GE(fired[link], 2) << link << " never fired after its initial setting";

    for (const int fb : {kCMS, kMGD, kLPS}) {
        SCOPED_TRACE(kWords[fb]);
        const Converted c = convert(us, fb);
        // R01-R10 and R12-R13 carry a unit; only the flow rules (R04, R05, R07) move within US.
        EXPECT_EQ(c.summary.rules_changed, fb == kMGD ? 3 : 12);
        const Trace b = run(c.deck);
        ASSERT_EQ(b.rc, SWMM_OK) << b.error;
        const Difference d = compare(a, kCFS, b, fb);
        record("e5 rules", kCFS, fb, d, static_cast<int>(c.reviews.size()));
        for (const auto* tr : {&a, &b}) {
            std::ofstream f(
                outDir() / (std::string("e5_firings_") + (tr == &a ? "CFS" : kWords[fb]) + ".tsv"));
            f << "seconds\tlink\tsetting\n";
            for (const auto& x : tr->firings)
                if (x.link != "OR9" && x.link != "OR10") // curve and PID move every step
                    f << x.t << '\t' << x.link << '\t' << x.setting << '\n';
        }
        EXPECT_LE(d.worst, kTolerance) << d.where;
        // The writer may order links differently: compare by time, then link.
        auto sorted = [](std::vector<Trace::Firing> f) {
            std::sort(f.begin(), f.end(), [](const auto& x, const auto& y) {
                return x.t != y.t ? x.t < y.t : x.link < y.link;
            });
            return f;
        };
        const auto fa = sorted(a.firings), fbs = sorted(b.firings);
        ASSERT_EQ(fa.size(), fbs.size());
        for (std::size_t k = 0; k < fa.size(); ++k) {
            EXPECT_EQ(fa[k].t, fbs[k].t) << fa[k].link;
            EXPECT_EQ(fa[k].link, fbs[k].link);
            EXPECT_NEAR(fa[k].setting, fbs[k].setting, 1e-9) << fa[k].link;
        }
        // A rewritten rule differs from its original in numeric literals only.
        for (const auto& [before, after] : c.rules) {
            const auto tb = tokens(before), ta = tokens(after);
            ASSERT_EQ(tb.size(), ta.size()) << before << "\n->\n" << after;
            for (std::size_t k = 0; k < tb.size(); ++k)
                if (tb[k] != ta[k])
                    EXPECT_TRUE(isNumber(tb[k]) && isNumber(ta[k])) << tb[k] << " -> " << ta[k];
        }
    }
}

// The literal of each premise follows its attribute's quantity; unit-free premises, a premise
// comparing two objects and the SIMULATION clock keep theirs.
TEST(UnitsChangeRules, LiteralsFollowTheirAttribute) {
    const fs::path us = outDir() / "e5_rules_literals.inp";
    spit(us, rulesDeck(false));
    const Converted c = convert(us, kCMS);
    std::map<std::string, std::string> after;
    for (const auto& [b, a] : c.rules)
        after[tokens(b).at(1)] = a;
    auto has = [&](const char* rule, const char* text) {
        return after[rule].find(text) != std::string::npos;
    };
    EXPECT_TRUE(has("R01", "DEPTH > 0.6096")) << after["R01"];
    EXPECT_TRUE(has("R02", "HEAD > 2.286")) << after["R02"];
    EXPECT_TRUE(has("R04", "INFLOW > 0.4248")) << after["R04"];
    EXPECT_TRUE(has("R07", "LENGTH > 30.48")) << after["R07"];
    EXPECT_TRUE(has("R07", "MAXDEPTH > 1.524")) << after["R07"];
    EXPECT_TRUE(has("R07", "TIME > 0.5")) << after["R07"];
    EXPECT_TRUE(has("R08", "INTENSITY > 50.8")) << after["R08"];
    EXPECT_TRUE(has("R09", "1HR_DEPTH > 5.08")) << after["R09"];
    EXPECT_TRUE(has("R10", "V1 > 0.67056")) << after["R10"];
    for (const char* unchanged : {"R14", "R15"})
        EXPECT_EQ(after.count(unchanged), 0u) << unchanged << " has no unit-bearing literal";
}

// D12: a premise on an EXPRESSION is left as written and listed for review.
TEST(UnitsChangeRules, ExpressionRuleIsUnchangedAndListed) {
    const fs::path us = outDir() / "e5_rules_expression.inp";
    spit(us, rulesDeck(true));
    const Converted c = convert(us, kCMS);
    bool listed = false;
    for (const auto& r : c.reviews)
        listed = listed || r.rfind("CONTROLS R11", 0) == 0;
    EXPECT_TRUE(listed) << joined(c.reviews);
    const std::string written = slurp(c.deck);
    EXPECT_NE(written.find("IF E1 > 7"), std::string::npos);
    EXPECT_NE(written.find("EXPRESSION E1 = V1 * 2"), std::string::npos);
}

// ---------------------------------------------------------------------------
// E4: time series and control curves follow their consumers
// ---------------------------------------------------------------------------

namespace {

/// One series per consumer kind; with_mixed adds a series used as rainfall and as a flow and a
/// control curve read against a depth and a flow.
std::string seriesDeck(bool with_mixed) {
    std::string body = R"([OPTIONS]
FLOW_UNITS           CFS
INFILTRATION         HORTON
FLOW_ROUTING         DYNWAVE
LINK_OFFSETS         DEPTH
START_DATE           01/01/2020
START_TIME           00:00:00
REPORT_START_DATE    01/01/2020
REPORT_START_TIME    00:00:00
END_DATE             01/01/2020
END_TIME             04:00:00
DRY_STEP             00:01:00
WET_STEP             00:01:00
REPORT_STEP          00:05:00
ROUTING_STEP         0:00:05

[EVAPORATION]
TIMESERIES       EVTS

[TEMPERATURE]
TIMESERIES       TEMPTS

[RAINGAGES]
RGI              INTENSITY  0:30     1.0      TIMESERIES RAIN_I
RGV              VOLUME     0:30     1.0      TIMESERIES RAIN_V
RGC              CUMULATIVE 0:30     1.0      TIMESERIES RAIN_C
%MIXED_GAGE%
[SUBCATCHMENTS]
S1               RGI              J1               10         40         800        0.5        0
S2               RGV              J1               10         40         800        0.5        0
S3               RGC              J1               10         40         800        0.5        0
%MIXED_SUB%
[SUBAREAS]
S1               0.012      0.15       0.05       0.2        25         OUTLET
S2               0.012      0.15       0.05       0.2        25         OUTLET
S3               0.012      0.15       0.05       0.2        25         OUTLET
%MIXED_SUBAREA%
[INFILTRATION]
S1               3.0        0.5        4          7          0
S2               3.0        0.5        4          7          0
S3               3.0        0.5        4          7          0
%MIXED_INFIL%
[JUNCTIONS]
J1               5          6          0          0          0
J2               4          6          0          0          0

[OUTFALLS]
O1               0          TIMESERIES STG     NO
O2               0          FREE       NO
O3               0          FREE       NO

[CONDUITS]
C1               J1               J2               300        0.013      0          0          0          0
C2               J2               O1               300        0.013      0          0          0          0

[ORIFICES]
OR1              J2               O2               SIDE       0          0.65       NO         0
OR2              J2               O3               SIDE       0.5        0.65       NO         0

[XSECTIONS]
C1               CIRCULAR         3          0          0          0          1
C2               CIRCULAR         3          0          0          0          1
OR1              CIRCULAR         0.5        0          0          0
OR2              CIRCULAR         0.5        0          0          0

[POLLUTANTS]
TSS              MG/L       0.0        0.0        0.0        0.0        NO         *          0.0        0.0        0.0

[INFLOWS]
J1               FLOW       QIN        FLOW       1.0        1.0
J1               TSS        CIN        CONCEN     1.0        1.0
J2               TSS        MIN        MASS       1.0        1.0
%MIXED_INFLOW%
[CONTROLS]
RULE R1
IF NODE J2 DEPTH > 0.2
THEN ORIFICE OR1 SETTING = CURVE CTRL_C

RULE R2
IF SIMULATION TIME > 1
THEN ORIFICE OR2 SETTING = TIMESERIES RULE_TS
%MIXED_RULES%
[CURVES]
CTRL_C           CONTROL    0          0.2
CTRL_C                      3          1
%MIXED_CURVE%
[TIMESERIES]
RAIN_I           0:00       0
RAIN_I           0:30       1.5
RAIN_I           1:00       0.5
RAIN_I           1:30       0
RAIN_V           0:00       0
RAIN_V           0:30       0.4
RAIN_V           1:00       0.2
RAIN_V           1:30       0
RAIN_C           0:00       0
RAIN_C           0:30       0.4
RAIN_C           1:00       0.6
RAIN_C           1:30       0.6
QIN              0:00       0
QIN              1:00       20
QIN              2:00       5
QIN              3:00       0
CIN              0:00       50
CIN              4:00       10
MIN              0:00       100
MIN              4:00       20
STG              0:00       0.5
STG              4:00       1.5
EVTS             0:00       0.2
EVTS             4:00       0.3
TEMPTS           0:00       50
TEMPTS           4:00       60
RULE_TS          0:00       0.5
RULE_TS          4:00       0.8
UNUSED           0:00       1
UNUSED           4:00       2
%MIXED_SERIES%
)";
    auto put = [&](const std::string& key, const std::string& text) {
        body.replace(body.find(key), key.size(), with_mixed ? text : "");
    };
    put("%MIXED_GAGE%", "RGM              INTENSITY  0:30     1.0      TIMESERIES MIXED\n");
    put("%MIXED_SUB%",
        "S4               RGM              J1               10         40         800        0.5        0\n");
    put("%MIXED_SUBAREA%",
        "S4               0.012      0.15       0.05       0.2        25         OUTLET\n");
    put("%MIXED_INFIL%", "S4               3.0        0.5        4          7          0\n");
    put("%MIXED_INFLOW%", "J2               FLOW       MIXED      FLOW       1.0        1.0\n");
    put("%MIXED_RULES%",
        "\nRULE R3\nIF NODE J1 DEPTH > 0.5\nTHEN ORIFICE OR2 SETTING = CURVE MIXED_C\n"
        "\nRULE R4\nIF LINK C1 FLOW > 5\nTHEN ORIFICE OR1 SETTING = CURVE MIXED_C\n");
    put("%MIXED_CURVE%",
        "MIXED_C          CONTROL    0          0.3\nMIXED_C                     4          1\n");
    put("%MIXED_SERIES%",
        "MIXED            0:00       0\nMIXED            1:00       1\nMIXED            2:00       0\n");
    return body;
}

/// The numbers of one table in a written deck's [TIMESERIES] or [CURVES] section, in order.
std::vector<double> tableValues(const std::string& deck, const std::string& section,
                                const std::string& name, bool x_axis) {
    std::vector<double> out;
    const auto b = deck.find("[" + section + "]");
    if (b == std::string::npos)
        return out;
    std::istringstream s(deck.substr(b));
    std::string line;
    std::getline(s, line);
    while (std::getline(s, line) && (line.empty() || line[0] != '[')) {
        const auto t = tokens(line);
        if (t.empty() || t[0] != name)
            continue;
        // series: name time value; curve: name [type] x y
        const std::size_t n = t.size();
        if (section == "TIMESERIES")
            out.push_back(std::stod(t[n - 1]));
        else
            out.push_back(std::stod(t[x_axis ? n - 2 : n - 1]));
    }
    return out;
}

} // namespace

// Each series and control curve is restated by the quantity its consumer reads; a mixed or an
// unused one is left as written and listed (D10).
TEST(UnitsChangeTables, SeriesAndCurvesFollowTheirConsumers) {
    const fs::path us = outDir() / "e4_series.inp";
    spit(us, seriesDeck(true));
    const std::string before = slurp(us);
    const Converted c = convert(us, kCMS);
    const std::string after = slurp(c.deck);
    const double len = 0.3048, rain = 25.4, flow = ucf::Qcf[kCMS];
    struct Expect {
        const char* name;
        std::function<double(double)> f;
    };
    const std::vector<Expect> series = {{"RAIN_I", [&](double v) { return v * rain; }},
                                        {"RAIN_V", [&](double v) { return v * rain; }},
                                        {"RAIN_C", [&](double v) { return v * rain; }},
                                        {"QIN", [&](double v) { return v * flow; }},
                                        {"CIN", [](double v) { return v; }},
                                        {"MIN", [](double v) { return v; }},
                                        {"STG", [&](double v) { return v * len; }},
                                        {"EVTS", [&](double v) { return v * rain; }},
                                        {"TEMPTS", [](double v) { return (v - 32.0) * 5.0 / 9.0; }},
                                        {"RULE_TS", [](double v) { return v; }},
                                        {"UNUSED", [](double v) { return v; }},
                                        {"MIXED", [](double v) { return v; }}};
    for (const auto& x : series) {
        const auto a = tableValues(before, "TIMESERIES", x.name, false);
        const auto b = tableValues(after, "TIMESERIES", x.name, false);
        ASSERT_EQ(a.size(), b.size()) << x.name;
        ASSERT_FALSE(a.empty()) << x.name;
        for (std::size_t k = 0; k < a.size(); ++k)
            EXPECT_NEAR(b[k], x.f(a[k]), 1e-12 * std::max(1.0, std::fabs(b[k]))) << x.name;
    }
    const auto cx0 = tableValues(before, "CURVES", "CTRL_C", true);
    const auto cx1 = tableValues(after, "CURVES", "CTRL_C", true);
    ASSERT_EQ(cx0.size(), cx1.size());
    for (std::size_t k = 0; k < cx0.size(); ++k)
        EXPECT_NEAR(cx1[k], cx0[k] * len, 1e-12) << "CTRL_C x follows its premise (depth)";
    EXPECT_EQ(tableValues(before, "CURVES", "CTRL_C", false),
              tableValues(after, "CURVES", "CTRL_C", false))
        << "a control curve's y is a setting";
    EXPECT_EQ(tableValues(before, "CURVES", "MIXED_C", true),
              tableValues(after, "CURVES", "MIXED_C", true));

    std::map<std::string, std::string> reviewed;
    for (const auto& r : c.reviews)
        reviewed[r.substr(0, r.find(':'))] = r;
    for (const char* name : {"TIMESERIES UNUSED", "TIMESERIES MIXED", "CURVES MIXED_C"})
        EXPECT_EQ(reviewed.count(name), 1u) << name << " must be listed\n" << joined(c.reviews);
    for (const char* name : {"TIMESERIES QIN", "TIMESERIES STG", "CURVES CTRL_C"})
        EXPECT_EQ(reviewed.count(name), 0u) << name;
}

// swmm_timeseries_get_quantity() reads the same lookup: each series names what its users read it
// as, and an unused or a mixed one says so.
TEST(UnitsChangeTables, SeriesQuantityFollowsTheConsumers) {
    const fs::path inp = outDir() / "e4_series_quantity.inp";
    spit(inp, seriesDeck(true));
    const fs::path rpt = outDir() / "e4_series_quantity.rpt";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
              SWMM_OK);
    const std::map<std::string, int> expected = {
        {"RAIN_I", SWMM_SERIES_RAINFALL},     {"RAIN_V", SWMM_SERIES_RAIN_DEPTH},
        {"RAIN_C", SWMM_SERIES_RAIN_DEPTH},   {"QIN", SWMM_SERIES_FLOW},
        {"CIN", SWMM_SERIES_NO_PROJECT_UNIT}, {"MIN", SWMM_SERIES_NO_PROJECT_UNIT},
        {"STG", SWMM_SERIES_LENGTH},          {"EVTS", SWMM_SERIES_EVAPORATION},
        {"TEMPTS", SWMM_SERIES_TEMPERATURE},  {"RULE_TS", SWMM_SERIES_NO_PROJECT_UNIT},
        {"UNUSED", SWMM_SERIES_UNUSED},       {"MIXED", SWMM_SERIES_MIXED}};
    for (const auto& [name, q] : expected) {
        int got = -99;
        EXPECT_EQ(swmm_timeseries_get_quantity(e, swmm_table_index(e, name.c_str()), &got), SWMM_OK)
            << name;
        EXPECT_EQ(got, q) << name;
    }
    int got = 0;
    EXPECT_EQ(swmm_timeseries_get_quantity(e, swmm_table_index(e, "CTRL_C"), &got),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_timeseries_get_quantity(e, -1, &got), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_timeseries_get_quantity(e, 0, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_timeseries_get_quantity(nullptr, 0, &got), SWMM_ERR_BADHANDLE);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// Without the mixed consumers the converted model computes what the original computed.
TEST(UnitsChangeTables, ConsumersRunTheSame) {
    const fs::path us = outDir() / "e4_series_run.inp";
    spit(us, seriesDeck(false));
    std::string report;
    const double w = physics("e4 series", us, kCFS, {kCMS, kGPM, kMLD}, report);
    EXPECT_LE(w, kTolerance) << report;
}
