/**
 * @file      test_units_change_symmetry.cpp
 * @brief     Every double getter/setter pair returns the number it was given, in all six flow units,
 *            and every double getter reads a parsed number the same under every flow-units label.
 *
 * @details Engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16 step E2. The pairs are read from the
 *          public headers (swmm_<object>_get_<name>(SWMM_Engine, int, double*) beside
 *          swmm_<object>_set_<name>(SWMM_Engine, int, double)) and looked up in the loaded engine,
 *          so a new pair is covered without editing this file. For each pair and flow unit the
 *          all-sections fixture is opened with FLOW_UNITS relabelled, the first object whose
 *          setter accepts a nearby value is set, and the getter must return that value exactly.
 *          Results: tests/unit/engine/data/units_change/out/symmetry/symmetry.tsv. A setter given an
 *          object of another type refuses it with SWMM_ERR_BADPARAM (#352; it used to return
 *          SWMM_OK and drop the value). Parse -> get: the fixture's numbers are read under each of
 *          the six FLOW_UNITS words and every double getter must return the same number under
 *          all six, since a deck's numbers are in its own units and a getter returns them in the
 *          same units; a getter that converts with another quantity's factor differs between
 *          labels (parse_get.tsv).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <algorithm>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#endif

#include <openswmm/engine/openswmm_engine.h>

namespace fs = std::filesystem;

namespace {

const char* const kWords[6] = {"CFS", "GPM", "MGD", "CMS", "LPS", "MLD"};

/// Pairs that fail today, each named with its engine issue. Empty since #352: the seven setters
/// that returned SWMM_OK for an object of another type and dropped the value now refuse it.
const std::map<std::string, std::string> kKnown = {};

fs::path outDir() {
    const fs::path d = fs::path(UNITS_CHANGE_OUT_DIR) / "symmetry";
    fs::create_directories(d);
    return d;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

struct Pair {
    std::string object; ///< e.g. "swmm_node"
    std::string name;   ///< e.g. "invert_elev"
};

/// Count functions declared exactly as int swmm_<object>_count(SWMM_Engine).
std::set<std::string> g_counters;

/// Every getter declared as int swmm_<object>_get_<name>(SWMM_Engine, int, double*).
std::set<std::pair<std::string, std::string>> g_getters;

/// Read the double getter/setter pairs (and the plain count functions) from the public headers.
std::vector<Pair> pairs() {
    std::string text;
    for (const auto& e : fs::directory_iterator(fs::path(UNITS_CHANGE_INCLUDE_DIR))) {
        if (e.path().extension() == ".h")
            text += slurp(e.path()) + "\n";
    }
    std::string flat;
    flat.reserve(text.size());
    bool space = false;
    for (char ch : text) {
        const bool ws = std::isspace(static_cast<unsigned char>(ch)) != 0;
        if (ws && space)
            continue;
        flat += ws ? ' ' : ch;
        space = ws;
    }
    // Each declaration, flattened: "SWMM_ENGINE_API int swmm_x_get_y(SWMM_Engine e, int i, double* v)".
    std::set<std::pair<std::string, std::string>> getters, setters;
    const std::string head = "SWMM_ENGINE_API int ";
    for (std::size_t at = flat.find(head); at != std::string::npos; at = flat.find(head, at + 1)) {
        const std::size_t open = flat.find('(', at);
        const std::size_t close = flat.find(')', open);
        if (open == std::string::npos || close == std::string::npos)
            break;
        const std::string name = flat.substr(at + head.size(), open - at - head.size());
        std::string args = flat.substr(open + 1, close - open - 1);
        args.erase(std::remove(args.begin(), args.end(), ' '), args.end());
        // args now "SWMM_Engineengine,intidx,double*value" (names vary)
        auto split = [](const std::string& x) {
            std::vector<std::string> parts;
            std::stringstream ss(x);
            std::string part;
            while (std::getline(ss, part, ','))
                parts.push_back(part);
            return parts;
        };
        const auto a3 = split(args);
        if (a3.size() == 1 && a3[0].rfind("SWMM_Engine", 0) == 0 && name.size() > 6 &&
            name.compare(name.size() - 6, 6, "_count") == 0)
            g_counters.insert(name);
        // The index is a plain int: "int*mode" (an output slot) is not an object index.
        if (a3.size() != 3 || a3[0].rfind("SWMM_Engine", 0) != 0 || a3[1].rfind("int", 0) != 0 ||
            a3[1].rfind("int*", 0) == 0)
            continue;
        const bool ptr = a3[2].rfind("double*", 0) == 0;
        const bool val = !ptr && a3[2].rfind("double", 0) == 0;
        for (const char* verb : {"_get_", "_set_"}) {
            const std::size_t v = name.find(verb);
            if (v == std::string::npos || name.rfind("swmm_", 0) != 0)
                continue;
            const auto key = std::make_pair(name.substr(0, v), name.substr(v + 5));
            if (std::string(verb) == "_get_" && ptr)
                getters.insert(key);
            if (std::string(verb) == "_set_" && val)
                setters.insert(key);
        }
    }
    g_getters = getters;
    std::vector<Pair> out;
    for (const auto& g : getters)
        if (setters.count(g))
            out.push_back({g.first, g.second});
    return out;
}

using Getter = int (*)(SWMM_Engine, int, double*);
using Setter = int (*)(SWMM_Engine, int, double);
using Counter = int (*)(SWMM_Engine);

template <class F> F lookup(const std::string& name) {
#ifdef _WIN32
    (void)name;
    return nullptr;
#else
    return reinterpret_cast<F>(dlsym(RTLD_DEFAULT, name.c_str()));
#endif
}

/// The fixture with its FLOW_UNITS word replaced (the same numbers read in other units).
fs::path authored(int fu) {
    std::string deck = slurp(fs::path(UNITS_CHANGE_DATA_DIR) / "all_sections_cfs.inp");
    const auto at = deck.find("FLOW_UNITS");
    const auto b = deck.find_first_not_of(" \t", at + 10);
    const auto e = deck.find_first_of(" \t\r\n", b);
    deck.replace(b, e - b, kWords[fu]);
    const fs::path p = outDir() / (std::string("authored_") + kWords[fu] + ".inp");
    std::ofstream(p, std::ios::binary) << deck;
    return p;
}

double ulps(double a, double b) {
    if (a == b)
        return 0.0;
    const double u = std::nextafter(std::fabs(a), INFINITY) - std::fabs(a);
    return std::fabs(a - b) / u;
}

} // namespace

TEST(UnitsChangeSymmetry, EveryDoublePairReturnsWhatWasSet) {
#ifdef _WIN32
    GTEST_SKIP() << "symbols are looked up with dlsym";
#else
    const auto list = pairs();
    ASSERT_GT(list.size(), 40u) << "the header scan found too few pairs";
    std::ofstream tsv(outDir() / "symmetry.tsv");
    fs::remove(outDir() / "progress.txt");
    tsv << "pair\tflow_units\tindex\tset\tgot\tulps\tstatus\n";
    std::map<std::string, std::string> failed; // pair -> first failure
    std::map<std::string, int> passes, misses; // pair -> objects that returned / lost the value
    int tested = 0;
    for (int fu = 0; fu < 6; ++fu) {
        const fs::path inp = authored(fu);
        for (const auto& p : list) {
            const std::string id = p.object + "_" + p.name;
            const auto get = lookup<Getter>(p.object + "_get_" + p.name);
            const auto set = lookup<Setter>(p.object + "_set_" + p.name);
            const auto count = g_counters.count(p.object + "_count")
                                   ? lookup<Counter>(p.object + "_count")
                                   : nullptr;
            if (!get || !set) {
                tsv << id << '\t' << kWords[fu] << "\t\t\t\t\tnot exported\n";
                continue;
            }
            SWMM_Engine e = swmm_engine_create();
            std::ofstream(outDir() / "progress.txt", std::ios::app)
                << kWords[fu] << ' ' << id << std::endl; // the last line names a crash
            const fs::path rpt = outDir() / (std::string("authored_") + kWords[fu] + ".rpt");
            ASSERT_EQ(
                swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                SWMM_OK);
            const int n = count ? std::min(count(e), 64) : 4;
            bool done = false;
            for (int i = 0; i < n; ++i) {
                double g = 0.0;
                if (get(e, i, &g) != SWMM_OK || !std::isfinite(g))
                    continue;
                for (const double v :
                     {g != 0.0 ? g * 1.25 : 0.5, g != 0.0 ? g * 0.8 : 0.25, 0.123456789012345}) {
                    if (set(e, i, v) != SWMM_OK)
                        continue;
                    double r = NAN;
                    get(e, i, &r);
                    const double u = ulps(v, r);
                    const bool ok = r == v;
                    tsv.precision(17);
                    tsv << id << '\t' << kWords[fu] << '\t' << i << '\t' << v << '\t' << r << '\t'
                        << u << '\t' << (ok ? "ok" : "MISMATCH") << '\n';
                    ++(ok ? passes[id] : misses[id]);
                    if (!ok && !failed.count(id)) {
                        std::ostringstream w;
                        w.precision(17);
                        w << kWords[fu] << " index " << i << ": set " << v << ", got " << r << " ("
                          << u << " ulps)";
                        failed[id] = w.str();
                    }
                    ++tested;
                    done = true;
                    break;
                }
            }
            if (!done)
                tsv << id << '\t' << kWords[fu] << "\t\t\t\t\tno object accepted a value\n";
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }
    EXPECT_GT(tested, 200);
    std::ofstream f(outDir() / "failures.txt");
    for (const auto& [id, why] : failed) {
        f << id << '\t' << why << '\t' << passes[id] << " objects returned the value, "
          << misses[id] << " accepted it and lost it\n";
        if (!kKnown.count(id))
            ADD_FAILURE() << id << ": " << why;
    }
#endif
}

// #352: a setter given an object of another type refuses it and stores nothing (it returned
// SWMM_OK and dropped the value). The fixture has every link type and every node type.
TEST(UnitsChangeSymmetry, SettersRefuseAnObjectOfAnotherType) {
    struct Case {
        const char* name;
        int (*set)(SWMM_Engine, int, double);
        int (*get)(SWMM_Engine, int, double*);
        bool node;              ///< a node setter, else a link setter
        std::set<int> accepted; ///< the object types that carry the value
    };
    const std::vector<Case> cases = {
        {"swmm_link_set_length",
         &swmm_link_set_length,
         &swmm_link_get_length,
         false,
         {SWMM_LINK_CONDUIT}},
        {"swmm_link_set_roughness",
         &swmm_link_set_roughness,
         &swmm_link_get_roughness,
         false,
         {SWMM_LINK_CONDUIT}},
        {"swmm_link_set_seep_rate",
         &swmm_link_set_seep_rate,
         &swmm_link_get_seep_rate,
         false,
         {SWMM_LINK_CONDUIT}},
        {"swmm_link_set_crest_height",
         &swmm_link_set_crest_height,
         &swmm_link_get_crest_height,
         false,
         {SWMM_LINK_WEIR, SWMM_LINK_OUTLET}},
        {"swmm_link_set_discharge_coeff",
         &swmm_link_set_discharge_coeff,
         &swmm_link_get_discharge_coeff,
         false,
         {SWMM_LINK_ORIFICE, SWMM_LINK_WEIR, SWMM_LINK_OUTLET}},
        {"swmm_link_set_end_contractions",
         &swmm_link_set_end_contractions,
         &swmm_link_get_end_contractions,
         false,
         {SWMM_LINK_WEIR}},
        {"swmm_node_set_storage_seep_rate",
         &swmm_node_set_storage_seep_rate,
         &swmm_node_get_storage_seep_rate,
         true,
         {SWMM_NODE_STORAGE}},
    };
    const fs::path inp = authored(0);
    for (const Case& k : cases) {
        SCOPED_TRACE(k.name);
        SWMM_Engine e = swmm_engine_create();
        const fs::path rpt = outDir() / "wrong_type.rpt";
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK);
        const int n = k.node ? swmm_node_count(e) : swmm_link_count(e);
        std::set<int> refused_types, accepted_types;
        for (int i = 0; i < n; ++i) {
            int type = -1;
            ASSERT_EQ(k.node ? swmm_node_get_type(e, i, &type) : swmm_link_get_type(e, i, &type),
                      SWMM_OK);
            double before = 0.0;
            k.get(e, i, &before);
            const int rc = k.set(e, i, 0.375);
            double after = NAN;
            k.get(e, i, &after);
            if (k.accepted.count(type)) {
                EXPECT_EQ(rc, SWMM_OK) << "index " << i << " type " << type;
                EXPECT_EQ(after, 0.375) << "index " << i;
                accepted_types.insert(type);
            } else {
                EXPECT_EQ(rc, SWMM_ERR_BADPARAM) << "index " << i << " type " << type;
                EXPECT_EQ(after, before) << "a refused set must store nothing, index " << i;
                refused_types.insert(type);
            }
        }
        EXPECT_EQ(accepted_types, k.accepted) << "the fixture lacks an accepted type";
        EXPECT_FALSE(refused_types.empty()) << "the fixture has no object of another type";
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

/// Getters whose SI reading is a fixed ratio of the US reading of the same numbers. Volume is
/// displayed through the legacy SI factor 0.02832 m3 per ft3 (UnitConversion.hpp Ucf VOLUME, as
/// EPA SWMM 5.2.4) while lengths use 0.3048 m per ft, so a volume built from an SI deck's lengths
/// reads 0.02832 / 0.3048^3 = 1.000111 times the US reading.
const std::map<std::string, double> kSiRatio = {
    {"swmm_link_get_volume", 0.02832 / (0.3048 * 0.3048 * 0.3048)},
};

// E2 parse -> get: the fixture's numbers read under each FLOW_UNITS word. A deck's numbers are in
// its own units and a getter returns them in the same units, so every double getter returns the
// same number under all six words. A getter or a reader that converts with another quantity's
// factor (a flow factor on a length, say) gives a different number under some word. Numbers
// derived at open (a slope from converted lengths) may differ by round-off, so the check is
// relative, 1e-12.
TEST(UnitsChangeSymmetry, ParsedNumbersReadTheSameUnderEveryFlowUnitsWord) {
#ifdef _WIN32
    GTEST_SKIP() << "symbols are looked up with dlsym";
#else
    (void)pairs(); // fills g_getters and g_counters
    ASSERT_GT(g_getters.size(), 100u) << "the header scan found too few getters";
    // values[getter][index] per flow units word; an index whose getter fails is left out.
    std::map<std::string, std::map<int, std::vector<double>>> values;
    for (int fu = 0; fu < 6; ++fu) {
        const fs::path inp = authored(fu);
        SWMM_Engine e = swmm_engine_create();
        const fs::path rpt = outDir() / (std::string("parse_get_") + kWords[fu] + ".rpt");
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK);
        for (const auto& [object, name] : g_getters) {
            const std::string id = object + "_get_" + name;
            const auto get = lookup<Getter>(id);
            if (!get)
                continue;
            const auto count =
                g_counters.count(object + "_count") ? lookup<Counter>(object + "_count") : nullptr;
            std::ofstream(outDir() / "progress.txt", std::ios::app)
                << kWords[fu] << ' ' << id << std::endl; // the last line names a crash
            const int n = count ? std::min(count(e), 64) : 4;
            for (int i = 0; i < n; ++i) {
                double g = NAN;
                if (get(e, i, &g) != SWMM_OK)
                    continue;
                auto& v = values[id][i];
                v.resize(6, NAN);
                v[static_cast<std::size_t>(fu)] = g;
            }
        }
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
    std::ofstream tsv(outDir() / "parse_get.tsv");
    tsv.precision(17);
    tsv << "getter\tindex";
    for (const char* w : kWords)
        tsv << '\t' << w;
    tsv << "\tstatus\n";
    int compared = 0;
    std::map<std::string, std::string> differs;
    for (const auto& [id, rows] : values) {
        const auto ratio = kSiRatio.find(id);
        for (const auto& [i, v] : rows) {
            bool same = true;
            for (std::size_t f = 0; f < v.size(); ++f) {
                const bool si = f >= 3; // kWords: CFS GPM MGD, then CMS LPS MLD
                const double want = v[0] * (si && ratio != kSiRatio.end() ? ratio->second : 1.0);
                same = same && ((std::isnan(v[f]) && std::isnan(want)) || v[f] == want ||
                                std::fabs(v[f] - want) <= 1e-12 * std::fabs(want));
            }
            tsv << id << '\t' << i;
            for (const double x : v)
                tsv << '\t' << x;
            tsv << '\t'
                << (!same                     ? "DIFFERS"
                    : ratio != kSiRatio.end() ? "SI ratio"
                                              : "same")
                << '\n';
            ++compared;
            if (!same && !differs.count(id)) {
                std::ostringstream w;
                w.precision(17);
                w << "index " << i << ":";
                for (std::size_t f = 0; f < v.size(); ++f)
                    w << ' ' << kWords[f] << '=' << v[f];
                differs[id] = w.str();
            }
        }
    }
    EXPECT_GT(compared, 500);
    for (const auto& [id, why] : differs)
        ADD_FAILURE() << id << " " << why;
#endif
}
