/**
 * @file      test_units_change_table.cpp
 * @brief     Completeness guard for the units-change table (edit/UnitsChange.hpp).
 *
 * @details Engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16 step E1. Every section the engine
 *          reads or writes must be classified, either by table rows or as a section with no
 *          unit-bearing column. Every word the writer prints in a section's header, every key it
 *          prints in a key-value section and every key the section's parser accepts must be named
 *          by a row of that section. Every row must be needed: removing any one turns the guard
 *          red, except a row for the columns of one variant of a keyword row in a listed section
 *          (EveryRowIsNeeded), which is written to variant_rows.tsv instead. The scans, the table
 *          dump and every finding land in
 *          tests/unit/engine/data/units_change/out/table/ for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

#include "edit/UnitsChange.hpp"

namespace fs = std::filesystem;
namespace U = openswmm::edit::units;

namespace {

fs::path dataDir() {
    return fs::path(UNITS_CHANGE_DATA_DIR);
}
fs::path srcDir() {
    return fs::path(UNITS_CHANGE_SRC_DIR);
}
fs::path outDir() {
    const fs::path d = fs::path(UNITS_CHANGE_OUT_DIR) / "table";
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

std::string upper(std::string s) {
    for (char& ch : s)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return s;
}

bool isTag(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char ch) {
        return std::isupper(static_cast<unsigned char>(ch)) ||
               std::isdigit(static_cast<unsigned char>(ch)) || ch == '_';
    });
}

/// A header or column word as the guard compares it: '%' and '#' dropped, upper case; empty when
/// no letter or digit is left.
std::string word(std::string w) {
    w.erase(std::remove_if(w.begin(), w.end(), [](char ch) { return ch == '%' || ch == '#'; }),
            w.end());
    if (std::none_of(w.begin(), w.end(),
                     [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)); }))
        return {};
    return upper(w);
}

std::vector<std::string> split(const std::string& s) {
    std::istringstream in(s);
    std::vector<std::string> out;
    std::string w;
    while (in >> w)
        out.push_back(w);
    return out;
}

/// Section tags in the engine sources: parser registrations and writer section headers.
std::map<std::string, std::set<std::string>> scanTags() {
    static const char* kOpeners[] = {"register_builtin(", "register_custom(",
                                     "register_custom_views(", "sec(f, "};
    std::map<std::string, std::set<std::string>> tags; // tag -> where
    for (const auto& entry : fs::recursive_directory_iterator(srcDir())) {
        const auto ext = entry.path().extension();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".hpp"))
            continue;
        const std::string text = slurp(entry.path());
        const std::string where = fs::relative(entry.path(), srcDir()).string();
        for (const char* op : kOpeners) {
            for (auto at = text.find(op); at != std::string::npos; at = text.find(op, at + 1)) {
                auto q = at + std::string(op).size();
                while (q < text.size() && std::isspace(static_cast<unsigned char>(text[q])))
                    ++q;
                if (q >= text.size() || text[q] != '"')
                    continue;
                const auto end = text.find('"', q + 1);
                const std::string tag = text.substr(q + 1, end - q - 1);
                if (isTag(tag))
                    tags[tag].insert(where);
            }
        }
        // String-built headers: "\n[TAG]\n".
        for (auto at = text.find("\\n["); at != std::string::npos; at = text.find("\\n[", at + 1)) {
            const auto end = text.find(']', at);
            if (end == std::string::npos)
                continue;
            const std::string tag = text.substr(at + 3, end - at - 3);
            if (isTag(tag) && text.compare(end, 3, "]\\n") == 0)
                tags[tag].insert(where);
        }
    }
    return tags;
}

/// Upper-case string literals in one function or table of a source file: those right after one of
/// @p compares, or every literal when @p compares is empty.
std::set<std::string> scanKeys(const fs::path& file, const std::string& start,
                               const std::string& end, const std::vector<std::string>& compares) {
    const std::string text = slurp(file);
    const auto a = text.find(start);
    EXPECT_NE(a, std::string::npos) << start << " not found in " << file;
    if (a == std::string::npos)
        return {};
    const auto b = text.find(end, a + start.size());
    const std::string body = text.substr(a, b == std::string::npos ? std::string::npos : b - a);
    std::set<std::string> keys;
    if (compares.empty()) {
        for (auto q = body.find('"'); q != std::string::npos; q = body.find('"', q + 1)) {
            const auto e = body.find('"', q + 1);
            if (e == std::string::npos)
                break;
            const std::string lit = body.substr(q + 1, e - q - 1);
            if (isTag(lit))
                keys.insert(lit);
            q = e;
        }
        return keys;
    }
    for (const auto& cmp : compares)
        for (auto at = body.find(cmp); at != std::string::npos; at = body.find(cmp, at + 1)) {
            auto q = body.find('"', at + cmp.size());
            if (q == std::string::npos)
                break;
            // The literal must follow the comparison directly (spaces and an argument allowed).
            const std::string between = body.substr(at + cmp.size(), q - at - cmp.size());
            if (between.find_first_of(";{}\n") != std::string::npos)
                continue;
            const auto e = body.find('"', q + 1);
            const std::string key = body.substr(q + 1, e - q - 1);
            if (isTag(key))
                keys.insert(key);
        }
    return keys;
}

struct Requirement {
    std::string section, word, source;
    bool operator<(const Requirement& o) const {
        return std::tie(section, word) < std::tie(o.section, o.word);
    }
};

/// What a section must name: header words, key-value keys and parser keys.
std::set<Requirement> requirements() {
    std::set<Requirement> req;
    std::set<std::string> unitless;
    for (const auto& n : U::unitlessSections())
        unitless.insert(n.section);
    static const std::set<std::string> kKeyValue = {"OPTIONS", "2D_AQUIFER_OPTIONS"};

    // The writer's view: both fixtures written through the engine.
    for (const char* fixture : {"all_sections_cfs.inp", "twod_cms.inp"}) {
        SWMM_Engine e = swmm_engine_create();
        const fs::path rpt = outDir() / (fs::path(fixture).stem().string() + ".rpt");
        EXPECT_EQ(swmm_engine_open(e, (dataDir() / fixture).string().c_str(), rpt.string().c_str(),
                                   nullptr, nullptr),
                  SWMM_OK)
            << fixture;
        const fs::path written = outDir() / (fs::path(fixture).stem().string() + "_by_engine.inp");
        EXPECT_EQ(swmm_model_write(e, written.string().c_str()), SWMM_OK);
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        std::istringstream in(slurp(written));
        std::string line, section;
        bool header_seen = false;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (!line.empty() && line[0] == '[') {
                section = line.substr(1, line.find(']') - 1);
                header_seen = false;
                continue;
            }
            if (section.empty() || unitless.count(section))
                continue;
            if (line.rfind(";;", 0) == 0) {
                if (header_seen || line.rfind(";;-", 0) == 0)
                    continue;
                header_seen = true;
                for (const auto& w : split(line.substr(2)))
                    if (!word(w).empty())
                        req.insert({section, word(w), "header"});
                continue;
            }
            const auto t = split(line);
            if (t.empty() || line[0] == ';')
                continue;
            if (kKeyValue.count(section))
                req.insert({section, word(t[0]), "written key"});
            for (const auto& w : t)
                if (const auto eq = w.find('=');
                    eq != std::string::npos && eq > 0 && !word(w.substr(0, eq)).empty())
                    req.insert({section, word(w.substr(0, eq)), "written KEY="});
        }
    }

    // The parsers' view: every key a section accepts.
    const fs::path eng = srcDir();
    const auto keys = [&](const std::string& section, const fs::path& file,
                          const std::string& start, const std::string& end,
                          const std::vector<std::string>& compares) {
        for (const auto& k : scanKeys(file, start, end, compares))
            req.insert({section, k, "parser key"});
    };
    const fs::path oh = eng / "input/handlers/OptionsHandler.cpp";
    keys("OPTIONS", oh, "kOptionWords[]", "};", {});
    keys("OPTIONS", oh, "", "\x01", {"key == "});
    const fs::path ss = eng / "2d/subsurface/SubsurfaceSections.cpp";
    keys("2D_AQUIFER_OPTIONS", ss, "std::string parseAquiferOptionsLine(", "\n}\n",
         {"iequals(k, "});
    keys("2D_AQUIFER", ss, "std::string parseAquiferLine(", "\n}\n", {"iequals(", "== "});
    keys("2D_AQUIFER_NODE", ss, "std::string parseAquiferNodeLine(", "\n}\n", {"iequals(", "== "});
    keys("2D_AQUIFER_LINKS", ss, "std::string parseAquiferLinkLine(", "\n}\n", {"iequals(", "== "});
    keys("2D_AQUIFER_BOUNDARIES", ss, "std::string parseAquiferBoundaryLine(", "\n}\n",
         {"iequals(", "== "});
    keys("2D_NODE_COUPLING", eng / "core/NodeCoupling2D.cpp", "kKeyTokens[", "};", {});
    return req;
}

/// Section -> the words its rows name.
std::map<std::string, std::set<std::string>> covered(const std::vector<U::FieldRow>& rows) {
    std::map<std::string, std::set<std::string>> c;
    for (const auto& r : rows) {
        auto& words = c[r.section];
        for (const auto& w : split(r.column))
            if (!word(w).empty())
                words.insert(word(w));
    }
    return c;
}

/// Unclassified sections and unnamed words, given a table.
std::vector<std::string> findings(const std::vector<U::FieldRow>& rows,
                                  const std::map<std::string, std::set<std::string>>& tags,
                                  const std::set<Requirement>& req) {
    std::set<std::string> unitless;
    for (const auto& n : U::unitlessSections())
        unitless.insert(n.section);
    const auto cov = covered(rows);
    std::vector<std::string> out;
    for (const auto& [tag, where] : tags)
        if (!cov.count(tag) && !unitless.count(tag))
            out.push_back("section " + tag + " (" + *where.begin() + ")");
    for (const auto& r : req) {
        const auto it = cov.find(r.section);
        if (it == cov.end() || !it->second.count(r.word))
            out.push_back("[" + r.section + "] " + r.word + " (" + r.source + ")");
    }
    return out;
}

const char* quantityName(U::Quantity q) {
    static const char* kNames[] = {"None",          "Length",      "Area",
                                   "LandArea",      "Volume",      "Flow",
                                   "Velocity",      "RainDepth",   "Rainfall",
                                   "EvapRate",      "Temperature", "TemperatureDelta",
                                   "WindSpeed",     "Mass",        "MassPerLandArea",
                                   "FlowPerLength", "MeltCoeff",   "InverseRainDepth",
                                   "InverseLength", "GwFlow"};
    return kNames[static_cast<int>(q)];
}

} // namespace

// Every section the engine reads or writes is classified; no section is both.
TEST(UnitsChangeTable, EverySectionIsClassified) {
    const auto tags = scanTags();
    const auto& rows = U::fieldTable();
    std::set<std::string> unitless;
    for (const auto& n : U::unitlessSections()) {
        EXPECT_TRUE(unitless.insert(n.section).second) << "listed twice: " << n.section;
        EXPECT_NE(std::string(n.reason), "") << n.section;
    }
    const auto cov = covered(rows);
    {
        std::ofstream f(outDir() / "sections.tsv");
        f << "tag\tclass\tfound in\n";
        for (const auto& [tag, where] : tags) {
            const char* cls = cov.count(tag)        ? "table"
                              : unitless.count(tag) ? "unitless"
                                                    : "MISSING";
            f << tag << "\t" << cls << "\t";
            for (const auto& w : where)
                f << w << " ";
            f << "\n";
        }
    }
    {
        std::ofstream f(outDir() / "table.tsv");
        f << "section\tcolumn\tquantity\tapplies\tnote\n";
        for (const auto& r : rows)
            f << r.section << "\t" << r.column << "\t" << quantityName(r.quantity) << "\t"
              << (r.apply ? "yes" : "") << "\t" << r.note << "\n";
    }
    for (const auto& [tag, where] : tags)
        EXPECT_TRUE(cov.count(tag) || unitless.count(tag))
            << "[" << tag << "] is not classified (found in " << *where.begin() << ")";
    for (const auto& s : unitless)
        EXPECT_FALSE(cov.count(s)) << "[" << s << "] is both in the table and unitless";
    EXPECT_GT(tags.size(), 100u) << "the source scan found too few sections";
}

// A row that changes nothing says why; a row whose values another row converts says which.
TEST(UnitsChangeTable, EveryRowWithoutItsOwnConversionHasANote) {
    for (const auto& r : U::fieldTable()) {
        const bool own = r.apply != nullptr;
        if (!own || r.rule == U::Rule::None || r.rule == U::Rule::Review ||
            r.quantity == U::Quantity::None)
            EXPECT_NE(std::string(r.note), "") << r.section << " " << r.column;
    }
}

// Every header word, key-value key and parser key of a classified section is named by a row.
TEST(UnitsChangeTable, EveryColumnAndKeyIsNamed) {
    const auto req = requirements();
    {
        std::ofstream f(outDir() / "requirements.tsv");
        f << "section\tword\tsource\n";
        for (const auto& r : req)
            f << r.section << "\t" << r.word << "\t" << r.source << "\n";
    }
    const auto missing = findings(U::fieldTable(), scanTags(), req);
    std::ofstream f(outDir() / "uncovered.tsv");
    for (const auto& m : missing) {
        f << m << "\n";
        ADD_FAILURE() << m;
    }
}

// Removing any one row turns the guard red. The exception is a row for the columns of one variant
// of a keyword row (a storage shape, a divider type, a [TEMPERATURE] keyword): the writer's header
// calls them "Parameters" or prints none and the parser reads them by position, so no scan sees
// them. Such rows are allowed only in these sections and are listed for review.
TEST(UnitsChangeTable, EveryRowIsNeeded) {
    static const std::set<std::string> kVariantSections = {
        "RAINGAGES", "EVAPORATION", "TEMPERATURE", "ADJUSTMENTS", "SNOWPACKS", "LID_CONTROLS",
        "DIVIDERS",  "STORAGE",     "OUTLETS",     "TRANSECTS",   "INLETS",    "RDII_DECAY"};
    const auto tags = scanTags();
    const auto req = requirements();
    const auto& rows = U::fieldTable();
    ASSERT_TRUE(findings(rows, tags, req).empty()) << "the full table must pass first";
    std::ofstream variant(outDir() / "variant_rows.tsv");
    std::ofstream redundant(outDir() / "redundant.tsv");
    variant << "section\tcolumn\tquantity\tnote\n";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        std::vector<U::FieldRow> less = rows;
        less.erase(less.begin() + static_cast<std::ptrdiff_t>(i));
        if (!findings(less, tags, req).empty())
            continue;
        if (kVariantSections.count(rows[i].section)) {
            variant << rows[i].section << "\t" << rows[i].column << "\t"
                    << quantityName(rows[i].quantity) << "\t" << rows[i].note << "\n";
            continue;
        }
        redundant << rows[i].section << "\t" << rows[i].column << "\n";
        ADD_FAILURE() << "removing [" << rows[i].section << "] " << rows[i].column
                      << " leaves the guard green";
    }
}
