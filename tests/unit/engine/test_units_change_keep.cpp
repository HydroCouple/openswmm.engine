/**
 * @file      test_units_change_keep.cpp
 * @brief     swmm_model_change_flow_units with SWMM_UNITS_KEEP_VALUES.
 *
 * @details Engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16 step E8 (§4). Keep is "the same file
 *          with a different FLOW_UNITS line": the engine writes the model, changes that line and
 *          reopens on the same handle. A model opened from a GeoPackage or HDF5 container is
 *          refused (§4: Keep then moves to the caller, which writes, patches and reopens). Every
 *          deck and written file lands in tests/unit/engine/data/units_change/out/keep/.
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

constexpr int kCFS = 0, kCMS = 3;

fs::path dataDir() {
    return fs::path(UNITS_CHANGE_DATA_DIR);
}
fs::path outDir() {
    const fs::path d = fs::path(UNITS_CHANGE_OUT_DIR) / "keep";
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

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream s(text);
    std::string l;
    while (std::getline(s, l))
        out.push_back(l);
    return out;
}

/// The lines that differ, position by position (the texts must have the same line count).
std::vector<std::string> changedLines(const std::string& a, const std::string& b) {
    const auto la = lines(a), lb = lines(b);
    std::vector<std::string> out;
    if (la.size() != lb.size()) {
        out.push_back("line counts differ: " + std::to_string(la.size()) + " vs " +
                      std::to_string(lb.size()));
        return out;
    }
    for (std::size_t i = 0; i < la.size(); ++i)
        if (la[i] != lb[i])
            out.push_back("line " + std::to_string(i + 1) + ": '" + la[i] + "' -> '" + lb[i] + "'");
    return out;
}

std::string firstDetailSubject(SWMM_Engine e, int* kind) {
    if (swmm_model_units_change_detail_count(e) < 1)
        return {};
    std::vector<char> s(4096), b(4096), a(4096);
    int count = 0;
    EXPECT_EQ(swmm_model_units_change_detail(e, 0, kind, &count, s.data(), 4096, b.data(), 4096,
                                             a.data(), 4096),
              SWMM_OK);
    return s.data();
}

/// A copy of a fixture beside which the rewrite is made, so nothing lands in the data folder.
fs::path copyOf(const char* fixture, const std::string& name) {
    const fs::path p = outDir() / name;
    fs::copy_file(dataDir() / fixture, p, fs::copy_options::overwrite_existing);
    return p;
}

class UnitsChangeKeep : public ::testing::Test {
protected:
    SWMM_Engine e = nullptr;

    void open(const fs::path& model, const char* plugin = nullptr) {
        closeEngine();
        e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        const fs::path rpt = outDir() / (model.stem().string() + "_" +
                                         model.extension().string().substr(1) + ".rpt");
        ASSERT_EQ(
            swmm_engine_open(e, model.string().c_str(), rpt.string().c_str(), nullptr, plugin),
            SWMM_OK)
            << model;
    }
    void TearDown() override { closeEngine(); }
    void closeEngine() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
            e = nullptr;
        }
    }
    int keep(int fu, SWMM_UnitsChangeSummary* s, int dry_run = 0) {
        return swmm_model_change_flow_units(e, fu, SWMM_UNITS_KEEP_VALUES, dry_run, s);
    }
    std::string written(const std::string& name) {
        const fs::path p = outDir() / name;
        EXPECT_EQ(swmm_model_write(e, p.string().c_str()), SWMM_OK) << p;
        return slurp(p);
    }
};

} // namespace

// Keep rewrites the model with another FLOW_UNITS line and reopens it: the written model differs
// in that line only, the rewrite is gone, and the result opens without a warning.
TEST_F(UnitsChangeKeep, InpModelChangesTheFlowUnitsLineOnly) {
    const fs::path model = copyOf("all_sections_cfs.inp", "keep_model.inp");
    open(model);
    const int nodes = swmm_node_count(e), links = swmm_link_count(e);
    const std::string a = written("keep_before.inp");

    SWMM_UnitsChangeSummary dry{};
    ASSERT_EQ(keep(kCMS, &dry, 1), SWMM_OK);
    EXPECT_EQ(dry.reloaded, 0);
    EXPECT_GT(dry.values_changed, 0) << "a dry run counts the numbers read in the new units";
    const std::string d = written("keep_dry.inp");
    EXPECT_TRUE(a == d) << changedLines(a, d).front();

    SWMM_UnitsChangeSummary s{};
    ASSERT_EQ(keep(kCMS, &s), SWMM_OK);
    EXPECT_EQ(s.reloaded, 1);
    EXPECT_EQ(s.blocked, 0);
    EXPECT_EQ(s.values_changed, dry.values_changed);
    EXPECT_FALSE(fs::exists(outDir() / "keep_model.flow_units_keep.inp"))
        << "the rewrite is removed";
    EXPECT_EQ(swmm_node_count(e), nodes);
    EXPECT_EQ(swmm_link_count(e), links);

    const std::string b = written("keep_after.inp");
    EXPECT_EQ(slurp(model), slurp(dataDir() / "all_sections_cfs.inp"))
        << "Keep changes the open model, not the file it came from";

    // The reference: the model as written before, with its FLOW_UNITS line changed by hand,
    // opened and written by a fresh engine. Keep must give exactly that model. (The writer prints
    // an SI model's stored feet back with last-bit noise, e.g. 6 -> 6.0000000000000009, so the
    // comparison is with the reference's own write, not with the hand-edited text.)
    std::string patched = a;
    const auto at = patched.find("FLOW_UNITS           CFS");
    ASSERT_NE(at, std::string::npos);
    patched.replace(at, std::string("FLOW_UNITS           CFS").size(), "FLOW_UNITS           CMS");
    const auto changed = changedLines(a, patched);
    ASSERT_EQ(changed.size(), 1u);
    {
        std::ofstream(outDir() / "keep_reference.inp", std::ios::binary) << patched;
    }
    closeEngine();
    open(outDir() / "keep_reference.inp");
    const std::string r = written("keep_reference_by_engine.inp");
    const auto differ = changedLines(r, b);
    EXPECT_TRUE(differ.empty()) << differ.size() << " lines differ, first " << differ.front();

    closeEngine();
    open(outDir() / "keep_after.inp");
    std::string warnings;
    for (int i = 0; i < swmm_get_warning_count(e); ++i)
        warnings += std::string(swmm_get_warning_at(e, i)) + "\n";
    EXPECT_EQ(swmm_get_warning_count(e), 0) << warnings;
}

// D8: an undeclared mesh of an SI model keeps meaning metres, so Keep declares it.
TEST_F(UnitsChangeKeep, UndeclaredSiMeshIsDeclared) {
    open(copyOf("twod_cms.inp", "keep_twod.inp"));
    const std::string a = written("keep_twod_before.inp");
    ASSERT_EQ(a.find(";; UNITS: SI (m)"), std::string::npos);
    SWMM_UnitsChangeSummary s{};
    ASSERT_EQ(keep(kCFS, &s), SWMM_OK);
    EXPECT_EQ(s.reloaded, 1);
    std::string b = written("keep_twod_after.inp");
    const auto at = b.find(";; UNITS: SI (m)\n");
    ASSERT_NE(at, std::string::npos) << "the mesh must be declared in metres";
    b.erase(at, std::string(";; UNITS: SI (m)\n").size());
    const auto changed = changedLines(a, b);
    ASSERT_EQ(changed.size(), 1u) << (changed.empty() ? "" : changed[0]);
    EXPECT_NE(changed[0].find("FLOW_UNITS"), std::string::npos) << changed[0];
}

// A refused Keep (no .inp behind the model) changes nothing and says why.
TEST_F(UnitsChangeKeep, ApiBuiltModelIsRefused) {
    e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    SWMM_UnitsChangeSummary s{};
    EXPECT_EQ(keep(kCMS, &s), SWMM_ERR_BADPARAM);
    int kind = -1;
    EXPECT_EQ(firstDetailSubject(e, &kind), "KEEP");
    EXPECT_EQ(kind, SWMM_UNITS_DETAIL_REVIEW);
    EXPECT_EQ(s.reloaded, 0);
}

#ifdef UNITS_CHANGE_HAS_CONTAINERS
// §4: a model opened from a GeoPackage or HDF5 container is refused for Keep (the caller writes,
// patches and reopens); Convert works on it.
TEST_F(UnitsChangeKeep, ContainerModelsAreRefusedButConvert) {
    const std::pair<const char*, const char*> containers[] = {
        {".gpkg", "org.hydrocouple.openswmm.plugins.geopackage"},
        {".h5", "org.hydrocouple.openswmm.plugins.hdf5"}};
    for (const auto& [extension, plugin] : containers) {
        SCOPED_TRACE(extension);
        open(copyOf("all_sections_cfs.inp", "keep_container_source.inp"));
        const fs::path container = outDir() / (std::string("keep_container") + extension);
        std::error_code ec;
        fs::remove(container, ec);
        ASSERT_EQ(swmm_model_write_with_plugin(e, container.string().c_str(), plugin), SWMM_OK);
        open(container, plugin);
        const std::string a = written(std::string("keep_container_before") + extension + ".inp");

        SWMM_UnitsChangeSummary s{};
        EXPECT_EQ(keep(kCMS, &s), SWMM_ERR_BADPARAM);
        int kind = -1;
        EXPECT_EQ(firstDetailSubject(e, &kind), "KEEP");
        EXPECT_EQ(kind, SWMM_UNITS_DETAIL_REVIEW);
        EXPECT_EQ(s.reloaded, 0);
        const std::string b = written(std::string("keep_container_refused") + extension + ".inp");
        EXPECT_TRUE(a == b) << "a refused Keep changes nothing";

        ASSERT_EQ(swmm_model_change_flow_units(e, kCMS, SWMM_UNITS_CONVERT_VALUES, 0, &s), SWMM_OK);
        const std::string c = written(std::string("keep_container_converted") + extension + ".inp");
        EXPECT_NE(c.find("FLOW_UNITS           CMS"), std::string::npos);
    }
}
#endif
