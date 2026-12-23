/**
 * @file      test_geopackage.cpp
 * @brief     Unit tests for GeoPackage round-trip: write + read all SWMM sections.
 *
 * @details Verifies that all SWMM input sections survive a write -> read
 *          round-trip through GeoPackage format. Each section has its own
 *          test case, plus integration tests for full model round-trip.
 *
 * @ingroup engine_tests
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdio>

#include "core/SimulationContext.hpp"
#include "data/NodeData.hpp"
#include "data/StorageGeometry.hpp"
#include "data/LinkData.hpp"
#include "data/SubcatchData.hpp"
#include "data/GageData.hpp"
#include "data/TableData.hpp"
#include "data/PollutantData.hpp"
#include "quality/PassiveStorageExchange.hpp"
#include "data/InflowData.hpp"
#include "input/geopackage/GeoPackageSchema.hpp"
#include "input/geopackage/GeoPackageWriter.hpp"
#include "input/geopackage/GeoPackageReader.hpp"
#include "input/geopackage/GpkgUtils.hpp"
#include "input/geopackage/GpkgGeometry.hpp"
#include "input/geopackage/GeoPackagePluginInfo.hpp"
#include "input/geopackage/GeoPackageInputPlugin.hpp"
#include "input/geopackage/GeoPackageOutputPlugin.hpp"
#include "input/geopackage/GeoPackageReportPlugin.hpp"

namespace fs = std::filesystem;
using namespace openswmm;
using namespace openswmm::gpkg;

// ============================================================================
// Test fixture: creates a temp .gpkg file, cleans up on tear-down
// ============================================================================

class GeoPackageTest : public ::testing::Test {
protected:
    std::string db_path_;

    /**
     * @brief Select and remove the fixed temporary GeoPackage fixture path.
     *
     * Uses temp_directory_path()/test_openswmm.gpkg and ignores remove status. Filesystem path errors
     * propagate; the fixed filename assumes no concurrent test process uses it. Does not create a
     * database yet.
     */
    void SetUp() override {
        db_path_ = (fs::temp_directory_path() / "test_openswmm.gpkg").string();
        // Remove any leftover from previous run
        std::remove(db_path_.c_str());
    }

    /**
     * @brief Remove the fixture GeoPackage path after each case.
     *
     * Ignores remove status; all owned database/statement objects must already be closed by their
     * scopes. Uses the fixed path established by SetUp and does not clean arbitrary sidecars.
     */
    void TearDown() override { std::remove(db_path_.c_str()); }

    // Helper: create a fresh database with schema
    /**
     * @brief Open the fixture database and create the maintained GeoPackage schema.
     *
     * Requires SetUp to establish db_path_. Database/schema exceptions propagate; performs persistent
     * file creation/schema mutations and no simulation.
     * @return Owning DbPtr from open_database after create_schema completes; its deleter closes the
     *     connection.
     */
    DbPtr create_db() {
        auto db = open_database(db_path_);
        create_schema(db.get());
        return db;
    }

    // Helper: build a minimal SimulationContext for testing
    /**
     * @brief Construct a rich in-memory context for GeoPackage persistence round trips.
     *
     * Includes EPSG:4326 metadata, coordinates/polygons and a link bend; coordinates are synthetic and
     * not geodetically validated. Uses internal hydraulic state values and authored persistence fields,
     * including nondefault S1 precipitation factors. Does not create a database, insert result rows or
     * run a simulation; not every production model array is initialized for arbitrary physics use.
     * @return Owned uninitialized context with GPM/DYNWAVE options, three junctions/outfall, three
     *     conduits, two subcatchments, gage/series, curve, TSS, land-use
     *     buildup/washoff/coverage/loading, pattern and tags.
     */
    SimulationContext build_test_context() {
        SimulationContext ctx{};

        // --- OPTIONS ---
        ctx.options.flow_units = FlowUnits::GPM;
        ctx.options.routing_model = RoutingModel::DYNWAVE;
        ctx.options.wet_step = 300.0;
        ctx.options.dry_step = 3600.0;
        ctx.options.routing_step = 5.0;
        ctx.options.report_step = 60.0;
        ctx.options.start_date = 35796.0;
        ctx.options.end_date = 35797.0;
        ctx.spatial.crs = "EPSG:4326";

        // --- JUNCTIONS (3 nodes) ---
        for (const auto& name : {"J1", "J2", "J3"}) {
            int idx = ctx.node_names.add(name);
            size_t n = static_cast<size_t>(idx + 1);
            ctx.nodes.type.resize(n);
            ctx.nodes.invert_elev.resize(n);
            ctx.nodes.full_depth.resize(n);
            ctx.nodes.init_depth.resize(n);
            ctx.nodes.sur_depth.resize(n);
            ctx.nodes.ponded_area.resize(n);

            ctx.nodes.type[idx] = NodeType::JUNCTION;
            ctx.nodes.invert_elev[idx] = 100.0 - idx * 2.0;
            ctx.nodes.full_depth[idx] = 6.0;
            ctx.nodes.init_depth[idx] = 0.0;
            ctx.nodes.sur_depth[idx] = 0.0;
            ctx.nodes.ponded_area[idx] = 0.0;
        }

        // --- OUTFALL ---
        {
            int idx = ctx.node_names.add("O1");
            size_t n = static_cast<size_t>(idx + 1);
            ctx.nodes.type.resize(n);
            ctx.nodes.invert_elev.resize(n);
            ctx.nodes.full_depth.resize(n);
            ctx.nodes.init_depth.resize(n);
            ctx.nodes.sur_depth.resize(n);
            ctx.nodes.ponded_area.resize(n);

            const int outfall_row =
                ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::OUTFALL);
            ctx.nodes.invert_elev[idx] = 90.0;
            ctx.nodes.full_depth[idx] = 0.0;
            ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(outfall_row)] =
                OutfallType::FREE;
        }

        // --- COORDINATES ---
        ctx.spatial.node_x = {1000.0, 2000.0, 3000.0, 4000.0};
        ctx.spatial.node_y = {5000.0, 5000.0, 5000.0, 5000.0};

        // --- CONDUITS (3 links) ---
        for (int i = 0; i < 3; ++i) {
            std::string name = "C" + std::to_string(i + 1);
            int idx = ctx.link_names.add(name);
            size_t n = static_cast<size_t>(idx + 1);
            ctx.links.type.resize(n);
            ctx.links.node1.resize(n);
            ctx.links.node2.resize(n);
            ctx.links.offset1.resize(n);
            ctx.links.offset2.resize(n);
            ctx.links.q0.resize(n);
            ctx.links.q_limit.resize(n);
            ctx.links.xsect_shape.resize(n);
            ctx.links.xsect_y_full.resize(n);
            ctx.links.xsect_a_full.resize(n);
            ctx.links.xsect_w_max.resize(n);
            ctx.links.xsect_geom1.resize(n);
            ctx.links.xsect_geom2.resize(n);
            ctx.links.xsect_geom3.resize(n);
            ctx.links.xsect_geom4.resize(n);
            ctx.links.xsect_curve.resize(n);
            ctx.links.has_flap_gate.resize(n);
            ctx.links.pump_curve_name.resize(n);
            ctx.links.xsect_y_bot.resize(n);
            ctx.spatial.link_vertices_x.resize(n);
            ctx.spatial.link_vertices_y.resize(n);
            ctx.spatial.link_x.resize(n);
            ctx.spatial.link_y.resize(n);

            // Phase 6: subtype config lives in the relational side-tables.
            const auto cr = static_cast<std::size_t>(
                ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::CONDUIT));
            auto& C = ctx.link_subtypes.conduits;
            ctx.links.node1[idx] = i;
            ctx.links.node2[idx] = i + 1;
            ctx.links.xsect_shape[idx] = XsectShape::CIRCULAR;
            ctx.links.xsect_y_full[idx] = 2.0;
            ctx.links.xsect_geom1[idx] =
                2.0; // raw [XSECTIONS] geom1 (diameter), persisted by the gpkg
            C.roughness[cr] = 0.013;
            C.length[cr] = 400.0;
            C.barrels[cr] = 1;
            ctx.links.xsect_curve[idx] = -1;
        }

        // --- VERTICES ---
        ctx.spatial.link_vertices_x[1] = {2500.0};
        ctx.spatial.link_vertices_y[1] = {5100.0};

        // --- SUBCATCHMENTS (2) ---
        for (int i = 0; i < 2; ++i) {
            std::string name = "S" + std::to_string(i + 1);
            int idx = ctx.subcatch_names.add(name);
            size_t n = static_cast<size_t>(idx + 1);
            ctx.subcatches.outlet_node.resize(n, -1);
            ctx.subcatches.outlet_subcatch.resize(n, -1);
            ctx.subcatches.outlet_name.resize(n);
            ctx.subcatches.gage.resize(n, -1);
            ctx.subcatches.area.resize(n);
            ctx.subcatches.width.resize(n);
            ctx.subcatches.slope.resize(n);
            ctx.subcatches.curb_length.resize(n);
            ctx.subcatches.frac_imperv.resize(n);
            ctx.subcatches.n_imperv.resize(n);
            ctx.subcatches.n_perv.resize(n);
            ctx.subcatches.ds_imperv.resize(n);
            ctx.subcatches.ds_perv.resize(n);
            ctx.subcatches.frac_imperv_no_store.resize(n);
            ctx.subcatches.subarea_routing.resize(n);
            ctx.subcatches.pct_routed.resize(n);
            ctx.subcatches.infil_model.resize(n);
            ctx.subcatches.infil_p1.resize(n);
            ctx.subcatches.infil_p2.resize(n);
            ctx.subcatches.infil_p3.resize(n);
            ctx.subcatches.infil_p4.resize(n);
            ctx.subcatches.infil_p5.resize(n);
            ctx.subcatches.rain_scale_factor.resize(n, 1.0);
            ctx.subcatches.snow_scale_factor.resize(n, 1.0);
            ctx.spatial.subcatch_polygon_x.resize(n);
            ctx.spatial.subcatch_polygon_y.resize(n);

            ctx.subcatches.outlet_node[idx] = i;
            // S1 gets non-default precip scale factors; S2 keeps 1.0.
            ctx.subcatches.rain_scale_factor[idx] = (i == 0) ? 0.5 : 1.0;
            ctx.subcatches.snow_scale_factor[idx] = (i == 0) ? 1.3 : 1.0;
            ctx.subcatches.area[idx] = 5.0;
            ctx.subcatches.width[idx] = 500.0;
            ctx.subcatches.slope[idx] = 0.01;
            ctx.subcatches.frac_imperv[idx] = 0.25;
            ctx.subcatches.n_imperv[idx] = 0.01;
            ctx.subcatches.n_perv[idx] = 0.1;
            ctx.subcatches.ds_imperv[idx] = 0.05;
            ctx.subcatches.ds_perv[idx] = 0.10;
            ctx.subcatches.infil_model[idx] = 0; // HORTON
            ctx.subcatches.infil_p1[idx] = 3.0;
            ctx.subcatches.infil_p2[idx] = 0.5;
            ctx.subcatches.infil_p3[idx] = 4.0;

            // Polygon
            ctx.spatial.subcatch_polygon_x[idx] = {0, 100, 100, 0, 0};
            ctx.spatial.subcatch_polygon_y[idx] = {0, 0, 100, 100, 0};
        }

        // --- RAIN GAGES ---
        {
            int idx = ctx.gage_names.add("RG1");
            size_t n = static_cast<size_t>(idx + 1);
            ctx.gages.rain_type.resize(n);
            ctx.gages.interval_sec.resize(n);
            ctx.gages.snow_factor.resize(n);
            ctx.gages.source.resize(n);
            ctx.gages.ts_index.resize(n, -1);
            ctx.spatial.gage_x.resize(n);
            ctx.spatial.gage_y.resize(n);

            ctx.gages.rain_type[idx] = 1;
            ctx.gages.interval_sec[idx] = 3600;
            ctx.gages.snow_factor[idx] = 1.0;
            ctx.gages.source[idx] = RainSource::TIMESERIES;
            ctx.spatial.gage_x[idx] = 1500.0;
            ctx.spatial.gage_y[idx] = 5500.0;
        }

        // --- TIMESERIES ---
        {
            int idx = ctx.tables.add("TS1", TableType::TIMESERIES);
            ctx.tables[idx].x = {0.0, 1.0, 2.0, 3.0};
            ctx.tables[idx].y = {0.5, 2.0, 1.5, 0.0};

            // Link gage to timeseries
            ctx.gages.ts_index[0] = idx;
        }

        // --- CURVES ---
        {
            int idx = ctx.tables.add("StorageCurve1", TableType::CURVE_CONTROL);
            ctx.tables[idx].x = {0.0, 2.0, 4.0};
            ctx.tables[idx].y = {100.0, 200.0, 500.0};
        }

        // --- POLLUTANTS ---
        {
            int idx = ctx.pollutant_names.add("TSS");
            size_t n = static_cast<size_t>(idx + 1);
            ctx.pollutants.units.resize(n);
            ctx.pollutants.c_rain.resize(n);
            ctx.pollutants.c_gw.resize(n);
            ctx.pollutants.c_rdii.resize(n);
            ctx.pollutants.c_dwf.resize(n);
            ctx.pollutants.c_inflow.resize(n);
            ctx.pollutants.init_conc.resize(n);
            ctx.pollutants.k_decay.resize(n);
            ctx.pollutants.snow_only.resize(n);
            ctx.pollutants.co_pollut.resize(n, -1);
            ctx.pollutants.co_frac.resize(n);

            ctx.pollutants.units[idx] = MassUnits::MG_PER_L;
            ctx.pollutants.c_rain[idx] = 12.5;
            ctx.pollutants.c_gw[idx] = 1.25;
            // Iteration 4 — the three previously-dropped fields.
            ctx.pollutants.c_rdii[idx] = 2.5;
            ctx.pollutants.c_dwf[idx] = 3.5;
            ctx.pollutants.c_inflow[idx] = 7.25; // [POLLUTANTS] Cinflow (#29)
            ctx.pollutants.init_conc[idx] = 4.5;
            ctx.pollutants.k_decay[idx] = 0.1;
        }

        // --- LAND USES + BUILDUP + WASHOFF + COVERAGES + LOADINGS ---
        // (iteration 4 — these tables were previously .gpkg-lossy)
        {
            ctx.landuse_names.add("Res");
            ctx.landuse_names.add("Com");
            ctx.landuses.resize(2);
            ctx.landuses.sweep_interval[0] = 7.0;
            ctx.landuses.sweep_removal[0] = 0.5;
            ctx.landuses.last_swept[0] = 2.0;
            ctx.landuses.sweep_interval[1] = 14.0;

            ctx.buildup.resize(2, 1);
            ctx.buildup.func_type[0] = 1; // Res/TSS POW
            ctx.buildup.coeff1[0] = 100.0;
            ctx.buildup.coeff2[0] = 2.0;
            ctx.buildup.coeff3[0] = 1.5;
            ctx.buildup.normalizer[0] = 0; // AREA
            ctx.buildup.func_type[1] = 3;  // Com/TSS SAT
            ctx.buildup.coeff1[1] = 50.0;
            ctx.buildup.normalizer[1] = 1; // CURB

            ctx.washoff.resize(2, 1);
            ctx.washoff.func_type[0] = 1; // Res/TSS EXP
            ctx.washoff.coeff[0] = 0.1;
            ctx.washoff.expon[0] = 1.2;
            ctx.washoff.sweep_effic[0] = 30.0;
            ctx.washoff.bmp_effic[0] = 15.0;

            ctx.subcatches.resize_coverage(2, 2);
            ctx.subcatches.coverage[0 * 2 + 0] = 60.0; // S1/Res
            ctx.subcatches.coverage[0 * 2 + 1] = 40.0; // S1/Com
            ctx.subcatches.coverage[1 * 2 + 0] = 25.0; // S2/Res
            ctx.subcatches.sweep_last_swept[0 * 2 + 0] = 1.0;

            ctx.subcatches.resize_quality(1);
            // [LOADINGS] is an initial surface BUILDUP per unit area, and
            // it lives in its own array — it used to be parked in `conc`,
            // the reported washoff concentration, where nothing could read
            // it back as a loading.
            ctx.subcatches.init_loading[0 * 1 + 0] = 1.5;  // S1/TSS loading
            ctx.subcatches.init_loading[1 * 1 + 0] = 2.25; // S2/TSS loading
        }

        // --- PATTERNS ---
        {
            ctx.patterns.add("DWF_Pattern", 0,
                             {1.0, 1.1, 1.2, 1.0, 0.9, 0.8, 0.7, 0.8, 0.9, 1.0, 1.1, 1.2});
        }

        // --- TAGS --- (now per-index on the SoA; resolve name → idx)
        {
            const int j1 = ctx.node_names.find("J1");
            if (j1 >= 0) {
                const auto u = static_cast<std::size_t>(j1);
                if (u >= ctx.nodes.tags.size())
                    ctx.nodes.tags.resize(u + 1);
                ctx.nodes.tags[u] = "upstream";
            }
            const int c1 = ctx.link_names.find("C1");
            if (c1 >= 0) {
                const auto u = static_cast<std::size_t>(c1);
                if (u >= ctx.links.tags.size())
                    ctx.links.tags.resize(u + 1);
                ctx.links.tags[u] = "trunk";
            }
            const int s1 = ctx.subcatch_names.find("S1");
            if (s1 >= 0) {
                const auto u = static_cast<std::size_t>(s1);
                if (u >= ctx.subcatches.tags.size())
                    ctx.subcatches.tags.resize(u + 1);
                ctx.subcatches.tags[u] = "residential";
            }
        }

        return ctx;
    }
};

// ============================================================================
// Schema tests
// ============================================================================

TEST_F(GeoPackageTest, CreateSchema) {
    auto db = create_db();

    // Verify GeoPackage metadata tables exist
    auto stmt = prepare(db.get(), "SELECT count(*) FROM gpkg_spatial_ref_sys");
    ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
    EXPECT_GE(column_int(stmt.get(), 0), 3); // At least 3 default SRS entries

    // Verify application tables exist
    auto stmt2 =
        prepare(db.get(), "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='nodes'");
    ASSERT_EQ(sqlite3_step(stmt2.get()), SQLITE_ROW);
    EXPECT_EQ(column_int(stmt2.get(), 0), 1);
}

TEST_F(GeoPackageTest, VariablesCatalog) {
    auto db = create_db();
    populate_default_variables(db.get());

    auto stmt = prepare(db.get(), "SELECT count(*) FROM variables");
    ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
    EXPECT_GE(column_int(stmt.get(), 0), 20); // At least 20 pre-defined variables
}

// Every open fills the catalog. Filling one whose labels are current writes nothing, so opening a
// file to read it does not change it.
TEST_F(GeoPackageTest, FillingACurrentCatalogWritesNothing) {
    auto db = create_db();
    populate_default_variables(db.get());
    const int before = sqlite3_total_changes(db.get());
    populate_default_variables(db.get());
    EXPECT_EQ(sqlite3_total_changes(db.get()), before);
}

// ============================================================================
// Geometry encoding/decoding tests
// ============================================================================

TEST_F(GeoPackageTest, PointRoundTrip) {
    auto blob = encode_point(42.5, -73.2, 4326);
    auto pt = decode_point(blob);
    EXPECT_DOUBLE_EQ(pt.x, 42.5);
    EXPECT_DOUBLE_EQ(pt.y, -73.2);
    EXPECT_EQ(pt.srs_id, 4326);
}

TEST_F(GeoPackageTest, LinestringRoundTrip) {
    std::vector<double> xs = {0.0, 1.0, 2.0, 3.0};
    std::vector<double> ys = {0.0, 1.0, 0.0, 1.0};
    auto blob = encode_linestring(xs, ys, 4326);
    auto ls = decode_linestring(blob);
    EXPECT_EQ(ls.xs.size(), 4u);
    EXPECT_EQ(ls.ys.size(), 4u);
    EXPECT_DOUBLE_EQ(ls.xs[0], 0.0);
    EXPECT_DOUBLE_EQ(ls.xs[3], 3.0);
    EXPECT_DOUBLE_EQ(ls.ys[1], 1.0);
}

TEST_F(GeoPackageTest, MultipolygonRoundTrip) {
    std::vector<double> xs = {0.0, 10.0, 10.0, 0.0, 0.0};
    std::vector<double> ys = {0.0, 0.0, 10.0, 10.0, 0.0};
    auto blob = encode_multipolygon(xs, ys, 4326);
    auto mp = decode_multipolygon(blob);
    EXPECT_EQ(mp.xs.size(), 5u);
    EXPECT_DOUBLE_EQ(mp.xs[0], 0.0);
    EXPECT_DOUBLE_EQ(mp.xs[1], 10.0);
}

TEST(GeoPackageMultipartGeometry, RetainsPartsHolesAndEmptyMembers) {
    // Independently assemble WKB: two disjoint polygons, with a hole in the
    // first. Ring winding deliberately matches, so nesting must be geometric.
    const std::vector<double> x{0, 100, 100, 0, 0, 20, 40, 40, 20, 20, 200, 250, 250, 200, 200};
    const std::vector<double> y{0, 0, 100, 100, 0, 20, 20, 40, 40, 20, 10, 10, 60, 60, 10};
    std::vector<uint8_t> blob;
    detail::write_gp_header(blob, 4326, 0, 0, 250, 100);
    detail::append_u8(blob, 1);
    detail::append_u32(blob, WKB_MULTIPOLYGON);
    detail::append_u32(blob, 3); // includes an empty polygon before the islands
    detail::append_u8(blob, 1);
    detail::append_u32(blob, WKB_POLYGON);
    detail::append_u32(blob, 0);
    for (int part = 0; part < 2; ++part) {
        detail::append_u8(blob, 1);
        detail::append_u32(blob, WKB_POLYGON);
        detail::append_u32(blob, part == 0 ? 2 : 1);
        for (int ring = part == 0 ? 0 : 2; ring < (part == 0 ? 2 : 3); ++ring) {
            detail::append_u32(blob, 5);
            for (int i = ring * 5; i < ring * 5 + 5; ++i) {
                detail::append_f64(blob, x[i]);
                detail::append_f64(blob, y[i]);
            }
        }
    }
    const auto decoded = decode_multipolygon(blob);
    EXPECT_EQ(decoded.xs, x);
    EXPECT_EQ(decoded.ys, y);
    const auto encoded = encode_multipolygon(x, y, 4326);
    size_t offset = 45; // GP XY header (40), WKB order/type (5)
    EXPECT_EQ(detail::read_val<uint32_t>(encoded.data(), offset), 2u);
    offset += 5;
    EXPECT_EQ(detail::read_val<uint32_t>(encoded.data(), offset), 2u); // hole retained
    const auto roundtrip = decode_multipolygon(encoded);
    EXPECT_EQ(roundtrip.xs, x);
    EXPECT_EQ(roundtrip.ys, y);
    EXPECT_TRUE(polygon::contains(x, y, 5, 5));
    EXPECT_FALSE(polygon::contains(x, y, 30, 30));
    EXPECT_TRUE(polygon::contains(x, y, 225, 30));
    EXPECT_FALSE(polygon::contains(x, y, 150, 30));
    auto truncated = blob;
    truncated.pop_back();
    EXPECT_THROW(decode_multipolygon(truncated), std::runtime_error);
}

TEST_F(GeoPackageTest, MultipartSubcatchmentSurvivesSaveReopen) {
    auto ctx_out = build_test_context();
    const auto sub = ctx_out.subcatch_names.find("S1");
    ASSERT_GE(sub, 0);
    ctx_out.spatial.subcatch_polygon_x[sub] = {0,  100, 100, 0,   0,   20,  40, 40,
                                               20, 20,  200, 250, 250, 200, 200};
    ctx_out.spatial.subcatch_polygon_y[sub] = {0,  0,  100, 100, 0,  20, 20, 40,
                                               40, 20, 10,  10,  60, 60, 10};
    const fs::path retained = fs::current_path() / "multipart_geometry";
    fs::create_directories(retained);
    const auto path = (retained / "subcatchment.gpkg").string();
    std::remove(path.c_str());
    ASSERT_EQ(write_to_file(path, ctx_out, "test_run"), 0);
    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(path, ctx_in, "test_run"), 0);
    const auto loaded = ctx_in.subcatch_names.find("S1");
    ASSERT_GE(loaded, 0);
    EXPECT_EQ(ctx_in.spatial.subcatch_polygon_x[loaded], ctx_out.spatial.subcatch_polygon_x[sub]);
    EXPECT_EQ(ctx_in.spatial.subcatch_polygon_y[loaded], ctx_out.spatial.subcatch_polygon_y[sub]);
}

// ============================================================================
// Section round-trip tests
// ============================================================================

TEST_F(GeoPackageTest, OptionsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    EXPECT_EQ(ctx_in.options.flow_units, ctx_out.options.flow_units);
    EXPECT_EQ(ctx_in.options.routing_model, ctx_out.options.routing_model);
    EXPECT_DOUBLE_EQ(ctx_in.options.wet_step, ctx_out.options.wet_step);
    EXPECT_DOUBLE_EQ(ctx_in.options.dry_step, ctx_out.options.dry_step);
    EXPECT_DOUBLE_EQ(ctx_in.options.routing_step, ctx_out.options.routing_step);
    EXPECT_DOUBLE_EQ(ctx_in.options.report_step, ctx_out.options.report_step);
    EXPECT_EQ(ctx_in.spatial.crs, "EPSG:4326");
}

// Every finite volume option survives a GeoPackage save and reopen. Before
// the shared row list (core/FvOptionRows.hpp) the writer stored the pressure
// closure alone, so a reopened project ran on the solver's defaults: the
// backend, the order, the time stepping choices and the mesh resolution were
// all lost. Each field is set away from its default so a dropped key shows.
// The file is kept beside the test binary for inspection.
TEST_F(GeoPackageTest, FvOptionsSurviveSaveReopen) {
    const fs::path folder = fs::current_path() / "gpkg_fv_options_roundtrip";
    fs::create_directories(folder);
    const std::string path = (folder / "fv_options.gpkg").string();
    std::remove(path.c_str());

    auto ctx_out = build_test_context();
    // Read back through the [OPTIONS] parser, which also finishes the section
    // (a report start not given is reset to the start date). The options read
    // before it must survive that.
    ctx_out.options.report_start = ctx_out.options.start_date + 0.25;
    auto& fvo = ctx_out.options.fv;
    fvo.cell_length = 12.5;
    fvo.min_cells = 7;
    fvo.cfl = 0.375;
    fvo.riemann = openswmm::fv::RiemannSolver::HLL;
    fvo.order = 2;
    fvo.limiter = openswmm::fv::Limiter::SUPERBEE;
    fvo.scalar_scheme = openswmm::fv::ScalarScheme::QUICKEST_ULTIMATE;
    fvo.time_integration = openswmm::fv::TimeIntegration::RK2;
    fvo.slot_celerity = 61.25;
    fvo.pressurized_implicit = true;
    fvo.node_feedback_dt = true;
    fvo.pressure_closure = 1;
    fvo.dispersion = 3.5;
    fvo.structure_coupling = openswmm::fv::StructureCoupling::ROUTING_STEP;
    fvo.compaction = false;
    fvo.backend = openswmm::fv::Backend::CUDA;
    fvo.min_parallel_cells = 12345;
    fvo.lts = false;
    fvo.lts_max_tiers = 3;
    fvo.cfl_census_interval = 4;
    ASSERT_EQ(write_to_file(path, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(path, ctx_in, "test_run"), 0);
    const auto& got = ctx_in.options.fv;
    EXPECT_DOUBLE_EQ(got.cell_length, 12.5);
    EXPECT_EQ(got.min_cells, 7);
    EXPECT_DOUBLE_EQ(got.cfl, 0.375);
    EXPECT_EQ(got.riemann, openswmm::fv::RiemannSolver::HLL);
    EXPECT_EQ(got.order, 2);
    EXPECT_EQ(got.limiter, openswmm::fv::Limiter::SUPERBEE);
    EXPECT_EQ(got.scalar_scheme, openswmm::fv::ScalarScheme::QUICKEST_ULTIMATE);
    EXPECT_EQ(got.time_integration, openswmm::fv::TimeIntegration::RK2);
    EXPECT_DOUBLE_EQ(got.slot_celerity, 61.25);
    EXPECT_TRUE(got.pressurized_implicit);
    EXPECT_TRUE(got.node_feedback_dt);
    EXPECT_EQ(got.pressure_closure, 1);
    EXPECT_DOUBLE_EQ(got.dispersion, 3.5);
    EXPECT_EQ(got.structure_coupling, openswmm::fv::StructureCoupling::ROUTING_STEP);
    EXPECT_FALSE(got.compaction);
    EXPECT_EQ(got.backend, openswmm::fv::Backend::CUDA);
    EXPECT_EQ(got.min_parallel_cells, 12345);
    EXPECT_FALSE(got.lts);
    EXPECT_EQ(got.lts_max_tiers, 3);
    EXPECT_EQ(got.cfl_census_interval, 4);
    EXPECT_DOUBLE_EQ(ctx_in.options.report_start, ctx_out.options.report_start);
    EXPECT_DOUBLE_EQ(ctx_in.options.start_date, ctx_out.options.start_date);
    EXPECT_EQ(ctx_in.options.routing_model, ctx_out.options.routing_model);
    EXPECT_TRUE(ctx_in.warnings.empty()) << ctx_in.warnings.front();
}

// A GeoPackage written before the finite volume rows existed carries none of
// them and must open on the defaults, as it always did.
TEST_F(GeoPackageTest, FileWithoutFvRowsOpensOnDefaults) {
    const fs::path folder = fs::current_path() / "gpkg_fv_options_roundtrip";
    fs::create_directories(folder);
    const std::string path = (folder / "no_fv_rows.gpkg").string();
    std::remove(path.c_str());

    auto ctx_out = build_test_context();
    ctx_out.options.fv.backend = openswmm::fv::Backend::OMP;
    ASSERT_EQ(write_to_file(path, ctx_out, "test_run"), 0);
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db,
                               "DELETE FROM options WHERE key LIKE 'FV\\_%' ESCAPE '\\' "
                               "AND key <> 'FV_PRESSURE_CLOSURE'",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        EXPECT_GT(sqlite3_changes(db), 10);
        sqlite3_close(db);
    }
    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(path, ctx_in, "test_run"), 0);
    const openswmm::fv::FvOptions defaults{};
    EXPECT_EQ(ctx_in.options.fv.backend, defaults.backend);
    EXPECT_EQ(ctx_in.options.fv.order, defaults.order);
    EXPECT_EQ(ctx_in.options.fv.lts, defaults.lts);
}

// Climate settings ([TEMPERATURE]/[WINDSPEED]/SNOWMELT/ADC) round-trip,
// including snow_elev and snow_dtlong (added to the climate_settings schema).
TEST_F(GeoPackageTest, ClimateSettingsRoundTrip) {
    auto ctx_out = build_test_context();
    ctx_out.options.temp_source = 1; // TIMESERIES
    ctx_out.options.temp_ts_name = "TempTS";
    ctx_out.options.temp_units = 2; // degF (newly round-tripped)
    ctx_out.options.wind_type = 0;  // MONTHLY
    for (int i = 0; i < 12; ++i)
        ctx_out.options.wind_speed[i] = i + 1;
    ctx_out.options.snow_divt = 32.5;
    ctx_out.options.snow_ati_wt = 0.45;
    ctx_out.options.snow_nrg_ratio = 0.55;
    ctx_out.options.snow_lat = 40.5;
    ctx_out.options.snow_elev = 100.0;   // newly round-tripped
    ctx_out.options.snow_dtlong = 240.0; // newly round-tripped (minutes)
    for (int i = 0; i < 10; ++i)
        ctx_out.options.adc_imperv[i] = 1.0 - i * 0.1;

    ASSERT_EQ(write_to_file(db_path_, ctx_out, "clim"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "clim"), 0);

    EXPECT_EQ(ctx_in.options.temp_source, 1);
    EXPECT_EQ(ctx_in.options.temp_ts_name, "TempTS");
    EXPECT_EQ(ctx_in.options.temp_units, 2);
    EXPECT_EQ(ctx_in.options.wind_type, 0);
    EXPECT_DOUBLE_EQ(ctx_in.options.wind_speed[11], 12.0);
    EXPECT_DOUBLE_EQ(ctx_in.options.snow_divt, 32.5);
    EXPECT_DOUBLE_EQ(ctx_in.options.snow_ati_wt, 0.45);
    EXPECT_DOUBLE_EQ(ctx_in.options.snow_nrg_ratio, 0.55);
    EXPECT_DOUBLE_EQ(ctx_in.options.snow_lat, 40.5);
    EXPECT_DOUBLE_EQ(ctx_in.options.snow_elev, 100.0);
    EXPECT_DOUBLE_EQ(ctx_in.options.snow_dtlong, 240.0);
    EXPECT_DOUBLE_EQ(ctx_in.options.adc_imperv[0], 1.0);
}

// The site latitude defaults to SWMM 5's 40 degrees. Until 2026-12-08 it defaulted to 0 and the
// writer stored 0 for an unset latitude; a row without snow_lat_revision is such a row, and its 0
// reads as unset. A latitude the row sets is kept, 0 included once the row is revised.
TEST_F(GeoPackageTest, LatitudeDefaultsTo40AndAnOlderZeroReadsAsUnset) {
    const fs::path folder = fs::current_path() / "gpkg_latitude_roundtrip";
    fs::create_directories(folder);
    const std::string path = (folder / "latitude.gpkg").string();
    auto stored = [&](double latitude, const char* edit) {
        std::remove(path.c_str());
        auto ctx_out = build_test_context();
        ctx_out.options.snow_lat = latitude;
        EXPECT_EQ(write_to_file(path, ctx_out, "clim"), 0);
        if (edit) {
            sqlite3* db = nullptr;
            EXPECT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
            EXPECT_EQ(sqlite3_exec(db, edit, nullptr, nullptr, nullptr), SQLITE_OK) << edit;
            sqlite3_close(db);
        }
        SimulationContext ctx_in{};
        EXPECT_EQ(read_from_file(path, ctx_in, "clim"), 0);
        return ctx_in.options.snow_lat;
    };
    EXPECT_EQ(SimulationOptions{}.snow_lat, 40.0);
    EXPECT_EQ(stored(40.0, nullptr), 40.0);
    EXPECT_EQ(stored(0.0, nullptr), 0.0);
    const char* older = "UPDATE climate_settings SET snow_lat_revision = NULL";
    EXPECT_EQ(stored(0.0, older), 40.0);
    EXPECT_EQ(stored(45.5, older), 45.5);
    EXPECT_EQ(stored(0.0, "ALTER TABLE climate_settings DROP COLUMN snow_lat_revision"), 40.0);
}

TEST_F(GeoPackageTest, JunctionsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    EXPECT_EQ(ctx_in.node_names.size(), 4); // J1, J2, J3, O1

    int j1 = ctx_in.node_names.find("J1");
    ASSERT_GE(j1, 0);
    EXPECT_EQ(ctx_in.nodes.type[j1], NodeType::JUNCTION);
    EXPECT_DOUBLE_EQ(ctx_in.nodes.invert_elev[j1], 100.0);
    EXPECT_DOUBLE_EQ(ctx_in.nodes.full_depth[j1], 6.0);
}

// A link whose end node is not in the model is ERROR 209 with the node's name, as the .inp reader
// reports it, so a model check that opens the GeoPackage catches it. The file stays under
// data/gpkg_findings_out/ for review.
TEST_F(GeoPackageTest, LinkToAMissingNodeIsError209) {
    const fs::path dir = "gpkg_findings_out";
    fs::create_directories(dir);
    const std::string path = (dir / "link_to_missing_node.gpkg").string();
    fs::remove(path);
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(path, ctx_out, "test_run"), 0);
    {
        auto db = open_database(path);
        exec(db.get(), "UPDATE links SET from_node = 'NO_UPSTREAM' WHERE link_id = 'C1'");
        exec(db.get(), "UPDATE links SET to_node = 'NO_DOWNSTREAM' WHERE link_id = 'C2'");
    }

    SimulationContext ctx_in{};
    read_from_file(path, ctx_in, "test_run");
    std::string all;
    for (const auto& e : ctx_in.errors)
        all += e + "\n";
    EXPECT_THAT(all, ::testing::HasSubstr("ERROR 209"));
    EXPECT_THAT(all, ::testing::HasSubstr("NO_UPSTREAM"));
    EXPECT_THAT(all, ::testing::HasSubstr("NO_DOWNSTREAM"));
}

// Virtual junctions are JUNCTION-typed, so without dedicated columns a .gpkg
// round-trip silently demoted them to plain junctions. The rendering-only rim
// depth (the optional [VIRTUAL_JUNCTIONS] MaxDepth) rides along with the flag.
TEST_F(GeoPackageTest, VirtualJunctionFlagAndRimRoundTrip) {
    auto ctx_out = build_test_context();
    const int j2 = ctx_out.node_names.find("J2");
    ASSERT_GE(j2, 0);
    const auto u2 = static_cast<std::size_t>(j2);
    const auto n = static_cast<std::size_t>(ctx_out.node_names.size());
    ctx_out.nodes.is_virtual.resize(n, 0);
    ctx_out.nodes.rim_depth.resize(n, 0.0);
    ctx_out.nodes.is_virtual[u2] = 1;
    ctx_out.nodes.rim_depth[u2] = 4.25;

    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    const int in2 = ctx_in.node_names.find("J2");
    ASSERT_GE(in2, 0);
    const auto ui2 = static_cast<std::size_t>(in2);
    EXPECT_EQ(ctx_in.nodes.is_virtual[ui2], 1);
    EXPECT_DOUBLE_EQ(ctx_in.nodes.rim_depth[ui2], 4.25);

    const int in1 = ctx_in.node_names.find("J1");
    ASSERT_GE(in1, 0);
    EXPECT_EQ(ctx_in.nodes.is_virtual[static_cast<std::size_t>(in1)], 0);
    EXPECT_DOUBLE_EQ(ctx_in.nodes.rim_depth[static_cast<std::size_t>(in1)], 0.0);
}

// [STREETS], [INLETS] and both inlet-placement grammars round-trip. A model
// with an inlet junction re-reads with its usage row, so rule 633 holds.
TEST_F(GeoPackageTest, StreetsInletsAndInletUsageRoundTrip) {
    auto ctx_out = build_test_context();

    auto& S = ctx_out.streets;
    S.names.push_back("ST1");
    S.t_crown.push_back(20.0);
    S.h_curb.push_back(0.5);
    S.sx.push_back(4.0);
    S.n_road.push_back(0.016);
    S.gutter_depres.push_back(0.167);
    S.gutter_width.push_back(2.0);
    S.sides.push_back(2);
    S.back_width.push_back(10.0);
    S.back_slope.push_back(4.0);
    S.back_n.push_back(0.02);

    auto& I = ctx_out.inlets;
    const int combo = I.add_row("Combo1", "COMBO");
    {
        const auto u = static_cast<std::size_t>(combo);
        I.length[u] = 2.0;
        I.width[u] = 2.0;
        I.grate_type[u] = "P_BAR-50";
        I.curb_length[u] = 3.0;
        I.curb_height[u] = 0.5;
        I.curb_throat[u] = 0;
        I.comments[u] = "combination inlet";
    }
    const int custom = I.add_row("Custom1", "CUSTOM");
    I.curve_id[static_cast<std::size_t>(custom)] = "CAP1";

    const int c1 = ctx_out.link_names.find("C1");
    const int j1 = ctx_out.node_names.find("J1");
    const int j2 = ctx_out.node_names.find("J2");
    const int j3 = ctx_out.node_names.find("J3");
    ASSERT_TRUE(c1 >= 0 && j1 >= 0 && j2 >= 0 && j3 >= 0);

    // Conduit-hosted placement on C1, two 25 %-clogged inlets, ON_SAG, capture J3.
    {
        const int r = ctx_out.inlet_usages.add_row(c1, -1, combo, j3);
        const auto ur = static_cast<std::size_t>(r);
        ctx_out.inlet_usages.num_inlets[ur] = 2;
        ctx_out.inlet_usages.pct_clogged[ur] = 25.0;
        ctx_out.inlet_usages.flow_limit[ur] = 1.5;
        ctx_out.inlet_usages.local_depress[ur] = 0.1;
        ctx_out.inlet_usages.local_width[ur] = 1.0;
        ctx_out.inlet_usages.placement[ur] = 2;
    }
    // Inlet junction J2 (usage hosted by the node), capture J1.
    {
        const auto n = static_cast<std::size_t>(ctx_out.node_names.size());
        ctx_out.nodes.is_virtual.resize(n, 0);
        ctx_out.nodes.is_inlet.resize(n, 0);
        ctx_out.nodes.rim_depth.resize(n, 0.0);
        const auto u2 = static_cast<std::size_t>(j2);
        ctx_out.nodes.is_virtual[u2] = 1;
        ctx_out.nodes.is_inlet[u2] = 1;
        ctx_out.nodes.rim_depth[u2] = 0.5;
        ctx_out.inlet_usages.add_row(-1, j2, custom, j1);
    }

    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);
    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    ASSERT_EQ(ctx_in.streets.count(), 1);
    EXPECT_EQ(ctx_in.streets.names[0], "ST1");
    EXPECT_DOUBLE_EQ(ctx_in.streets.t_crown[0], 20.0);
    EXPECT_DOUBLE_EQ(ctx_in.streets.sx[0], 4.0);
    EXPECT_DOUBLE_EQ(ctx_in.streets.gutter_depres[0], 0.167);
    EXPECT_EQ(ctx_in.streets.sides[0], 2);
    EXPECT_DOUBLE_EQ(ctx_in.streets.back_n[0], 0.02);

    ASSERT_EQ(ctx_in.inlets.count(), 2);
    EXPECT_EQ(ctx_in.inlets.names[0], "Combo1");
    EXPECT_EQ(ctx_in.inlets.inlet_type[0], "COMBO");
    EXPECT_DOUBLE_EQ(ctx_in.inlets.length[0], 2.0);
    EXPECT_EQ(ctx_in.inlets.grate_type[0], "P_BAR-50");
    EXPECT_DOUBLE_EQ(ctx_in.inlets.curb_length[0], 3.0);
    EXPECT_DOUBLE_EQ(ctx_in.inlets.curb_height[0], 0.5);
    EXPECT_EQ(ctx_in.inlets.curb_throat[0], 0);
    EXPECT_EQ(ctx_in.inlets.comments[0], "combination inlet");
    EXPECT_EQ(ctx_in.inlets.inlet_type[1], "CUSTOM");
    EXPECT_EQ(ctx_in.inlets.curve_id[1], "CAP1");

    ASSERT_EQ(ctx_in.inlet_usages.count(), 2);
    const int in_c1 = ctx_in.link_names.find("C1");
    const int in_j2 = ctx_in.node_names.find("J2");
    ASSERT_TRUE(in_c1 >= 0 && in_j2 >= 0);
    const int rl = ctx_in.inlet_usages.find_by_link(in_c1);
    ASSERT_GE(rl, 0);
    {
        const auto ur = static_cast<std::size_t>(rl);
        EXPECT_EQ(ctx_in.inlet_usages.node_host[ur], -1);
        EXPECT_EQ(ctx_in.inlet_usages.design_index[ur], 0);
        EXPECT_EQ(ctx_in.node_names.name_of(ctx_in.inlet_usages.node_index[ur]), "J3");
        EXPECT_EQ(ctx_in.inlet_usages.num_inlets[ur], 2);
        EXPECT_EQ(ctx_in.inlet_usages.pct_clogged[ur], 25.0);
        EXPECT_DOUBLE_EQ(ctx_in.inlet_usages.flow_limit[ur], 1.5);
        EXPECT_DOUBLE_EQ(ctx_in.inlet_usages.local_depress[ur], 0.1);
        EXPECT_DOUBLE_EQ(ctx_in.inlet_usages.local_width[ur], 1.0);
        EXPECT_EQ(ctx_in.inlet_usages.placement[ur], 2);
    }
    const int rn = ctx_in.inlet_usages.find_by_node_host(in_j2);
    ASSERT_GE(rn, 0);
    {
        const auto ur = static_cast<std::size_t>(rn);
        EXPECT_EQ(ctx_in.inlet_usages.link_index[ur], -1);
        EXPECT_EQ(ctx_in.inlet_usages.design_index[ur], 1);
        EXPECT_EQ(ctx_in.node_names.name_of(ctx_in.inlet_usages.node_index[ur]), "J1");
        EXPECT_EQ(ctx_in.inlet_usages.placement[ur], 0);
    }
    EXPECT_EQ(ctx_in.nodes.is_inlet[static_cast<std::size_t>(in_j2)], 1);
    EXPECT_DOUBLE_EQ(ctx_in.nodes.rim_depth[static_cast<std::size_t>(in_j2)], 0.5);
}

// A .gpkg written before those two columns existed must still open, with no
// virtual junctions and no rim depths — exactly how it behaved before.
TEST_F(GeoPackageTest, LegacyGpkgWithoutVirtualColumnsOpens) {
    using namespace openswmm::gpkg;

    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "legacy"), 0);
    {
        DbPtr db = open_database(db_path_);
        for (const char* col : {"is_virtual", "rim_depth"})
            exec(db.get(), std::string("ALTER TABLE nodes DROP COLUMN ") + col);
    }

    SimulationContext in{};
    ASSERT_EQ(read_from_file(db_path_, in, "legacy"), 0)
        << "reader must tolerate a .gpkg that predates the virtual-junction columns";
    const int j2 = in.node_names.find("J2");
    ASSERT_GE(j2, 0);
    EXPECT_EQ(in.nodes.is_virtual[static_cast<std::size_t>(j2)], 0);
    EXPECT_DOUBLE_EQ(in.nodes.rim_depth[static_cast<std::size_t>(j2)], 0.0);
}

TEST_F(GeoPackageTest, OutfallRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int o1 = ctx_in.node_names.find("O1");
    ASSERT_GE(o1, 0);
    EXPECT_EQ(ctx_in.nodes.type[o1], NodeType::OUTFALL);
    EXPECT_EQ(ctx_in.node_subtypes.outfalls
                  .bc_type[static_cast<std::size_t>(ctx_in.node_subtypes.outfall_row(o1))],
              OutfallType::FREE);
    EXPECT_DOUBLE_EQ(ctx_in.nodes.invert_elev[o1], 90.0);
}

// Relational node child tables (storages/outfalls/dividers): full lossless field
// set round-trip, incl. the divider subtype (no QA model exercises dividers) and
// the fields the flat schema used to drop (storage seep/evap/exfil, outfall
// route_to, divider cd/max_depth/curve/link).
TEST_F(GeoPackageTest, NodeSubtypeChildTablesRoundTrip) {
    SimulationContext ctx{};
    ctx.options.flow_units = FlowUnits::CFS; // US: no unit conversion in play
    ctx.spatial.crs = "EPSG:4326";

    auto add_node = [&](const char* nm) {
        int idx = ctx.node_names.add(nm);
        const auto n = static_cast<std::size_t>(idx + 1);
        ctx.nodes.type.resize(n);
        ctx.nodes.invert_elev.resize(n);
        ctx.nodes.full_depth.resize(n);
        ctx.nodes.init_depth.resize(n);
        ctx.nodes.sur_depth.resize(n);
        ctx.nodes.ponded_area.resize(n);
        ctx.nodes.type[static_cast<std::size_t>(idx)] = NodeType::JUNCTION;
        return idx;
    };
    add_node("J1");
    const int st = add_node("ST1");
    const int of = add_node("OF1");
    const int dv = add_node("DV1");
    ctx.spatial.node_x = {0.0, 1.0, 2.0, 3.0};
    ctx.spatial.node_y = {0.0, 0.0, 0.0, 0.0};

    // A subcatchment for the outfall route_to target.
    {
        int s = ctx.subcatch_names.add("S1");
        const auto n = static_cast<std::size_t>(s + 1);
        ctx.subcatches.outlet_node.resize(n, -1);
        ctx.subcatches.outlet_subcatch.resize(n, -1);
        ctx.subcatches.outlet_name.resize(n);
    }

    auto& S = ctx.node_subtypes.storages;
    const auto sr =
        static_cast<std::size_t>(ctx.node_subtypes.set_node_type(ctx.nodes, st, NodeType::STORAGE));
    S.curve_name[sr] = "StoreCurve";
    S.a[sr] = 1.5;
    S.b[sr] = 0.6;
    S.c[sr] = 2.5;
    S.seep_rate[sr] = 0.1;
    S.evap_frac[sr] = 0.2;
    S.exfil_suction[sr] = 3.0;
    S.exfil_ksat[sr] = 0.05;
    S.exfil_imd[sr] = 0.3;

    auto& O = ctx.node_subtypes.outfalls;
    const auto orr =
        static_cast<std::size_t>(ctx.node_subtypes.set_node_type(ctx.nodes, of, NodeType::OUTFALL));
    O.bc_type[orr] = OutfallType::FIXED;
    O.param[orr] = 12.5;
    O.has_flap_gate[orr] = 1;
    O.route_to[orr] = ctx.subcatch_names.find("S1");

    auto& D = ctx.node_subtypes.dividers;
    const auto dr =
        static_cast<std::size_t>(ctx.node_subtypes.set_node_type(ctx.nodes, dv, NodeType::DIVIDER));
    D.method[dr] = DividerType::WEIR;
    D.cutoff[dr] = 1.1;
    D.cd[dr] = 0.9;
    D.max_depth[dr] = 4.0;
    D.curve_name[dr] = "DivCurve";
    D.link_name[dr] = "DivLink";

    ASSERT_EQ(write_to_file(db_path_, ctx, "r"), 0);
    SimulationContext in{};
    ASSERT_EQ(read_from_file(db_path_, in, "r"), 0);

    const int ist = in.node_names.find("ST1");
    const auto uis = static_cast<std::size_t>(in.node_subtypes.storage_row(ist));
    ASSERT_GE(in.node_subtypes.storage_row(ist), 0);
    const auto& IS = in.node_subtypes.storages;
    EXPECT_EQ(IS.curve_name[uis], "StoreCurve");
    EXPECT_DOUBLE_EQ(IS.a[uis], 1.5);
    EXPECT_DOUBLE_EQ(IS.b[uis], 0.6);
    EXPECT_DOUBLE_EQ(IS.c[uis], 2.5);
    EXPECT_DOUBLE_EQ(IS.seep_rate[uis], 0.1);
    EXPECT_DOUBLE_EQ(IS.evap_frac[uis], 0.2);
    EXPECT_DOUBLE_EQ(IS.exfil_suction[uis], 3.0);
    EXPECT_DOUBLE_EQ(IS.exfil_ksat[uis], 0.05);
    EXPECT_DOUBLE_EQ(IS.exfil_imd[uis], 0.3);

    const int iof = in.node_names.find("OF1");
    const auto uio = static_cast<std::size_t>(in.node_subtypes.outfall_row(iof));
    ASSERT_GE(in.node_subtypes.outfall_row(iof), 0);
    const auto& IO = in.node_subtypes.outfalls;
    EXPECT_EQ(IO.bc_type[uio], OutfallType::FIXED);
    EXPECT_DOUBLE_EQ(IO.param[uio], 12.5);
    EXPECT_EQ(IO.has_flap_gate[uio], 1);
    EXPECT_EQ(IO.route_to[uio], in.subcatch_names.find("S1")); // name -> index resolved

    const int idv = in.node_names.find("DV1");
    const auto uid = static_cast<std::size_t>(in.node_subtypes.divider_row(idv));
    ASSERT_GE(in.node_subtypes.divider_row(idv), 0);
    const auto& ID = in.node_subtypes.dividers;
    EXPECT_EQ(ID.method[uid], DividerType::WEIR);
    EXPECT_DOUBLE_EQ(ID.cutoff[uid], 1.1);
    EXPECT_DOUBLE_EQ(ID.cd[uid], 0.9);
    EXPECT_DOUBLE_EQ(ID.max_depth[uid], 4.0);
    EXPECT_EQ(ID.curve_name[uid], "DivCurve");
    EXPECT_EQ(ID.link_name[uid], "DivLink");
}

// Storage shapes (STORAGE_SHAPES_PLAN check 5, .gpkg side): the geometric shapes
// carry a `shape` keyword plus raw dimensions p1/p2/p3 in the storages table. Write
// all four, read them back, and assert the shape, the raw dimensions AND the derived
// area coefficients survive — the .gpkg must be as lossless as the .inp.
TEST_F(GeoPackageTest, StorageShapeChildTableRoundTrip) {
    SimulationContext ctx{};
    ctx.options.flow_units = FlowUnits::CFS; // US: no unit conversion in play
    ctx.spatial.crs = "EPSG:4326";

    struct Case {
        const char* name;
        StorageShape shape;
        double p1, p2, p3;
    };
    const Case cases[] = {
        {"SCYL", StorageShape::CYLINDRICAL, 30.0, 20.0, 0.0},
        {"SCON", StorageShape::CONICAL, 30.0, 20.0, 2.5},
        {"SPAR", StorageShape::PARABOLOID, 30.0, 20.0, 8.0},
        {"SPYR", StorageShape::PYRAMIDAL, 30.0, 20.0, 2.5},
    };

    for (const auto& cse : cases) {
        const int idx = ctx.node_names.add(cse.name);
        const auto n = static_cast<std::size_t>(idx + 1);
        ctx.nodes.type.resize(n);
        ctx.nodes.invert_elev.resize(n);
        ctx.nodes.full_depth.resize(n);
        ctx.nodes.init_depth.resize(n);
        ctx.nodes.sur_depth.resize(n);
        ctx.nodes.ponded_area.resize(n);
        ctx.spatial.node_x.push_back(static_cast<double>(idx));
        ctx.spatial.node_y.push_back(0.0);

        auto& S = ctx.node_subtypes.storages;
        const auto sr = static_cast<std::size_t>(
            ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::STORAGE));
        S.shape[sr] = cse.shape;
        S.p1[sr] = cse.p1;
        S.p2[sr] = cse.p2;
        S.p3[sr] = cse.p3;
        double a = 0, b = 0, c = 0;
        ASSERT_TRUE(storage_shape_coeffs(cse.shape, cse.p1, cse.p2, cse.p3, a, b, c));
        S.a[sr] = a;
        S.b[sr] = b;
        S.c[sr] = c;
    }

    ASSERT_EQ(write_to_file(db_path_, ctx, "shp"), 0);
    SimulationContext in{};
    ASSERT_EQ(read_from_file(db_path_, in, "shp"), 0);

    for (const auto& cse : cases) {
        const int idx = in.node_names.find(cse.name);
        ASSERT_GE(in.node_subtypes.storage_row(idx), 0) << cse.name;
        const auto ur = static_cast<std::size_t>(in.node_subtypes.storage_row(idx));
        const auto& S = in.node_subtypes.storages;
        EXPECT_EQ(S.shape[ur], cse.shape) << cse.name << ": shape not preserved";
        EXPECT_DOUBLE_EQ(S.p1[ur], cse.p1) << cse.name;
        EXPECT_DOUBLE_EQ(S.p2[ur], cse.p2) << cse.name;
        EXPECT_DOUBLE_EQ(S.p3[ur], cse.p3) << cse.name;
        double a = 0, b = 0, c = 0;
        ASSERT_TRUE(storage_shape_coeffs(cse.shape, cse.p1, cse.p2, cse.p3, a, b, c));
        EXPECT_DOUBLE_EQ(S.a[ur], a) << cse.name << ": coeff a";
        EXPECT_DOUBLE_EQ(S.b[ur], b) << cse.name << ": coeff b";
        EXPECT_DOUBLE_EQ(S.c[ur], c) << cse.name << ": coeff c";
    }
}

// A .gpkg written before the shape columns existed does not have them at all —
// SELECTing them fails with "no such column", not NULL. The reader probes with
// column_exists() and falls back to the pre-shape rule (curve_name set => TABULAR,
// else FUNCTIONAL). Simulate that legacy file by dropping the four columns from a
// freshly written db, then assert the read still succeeds with the fallback shape.
TEST_F(GeoPackageTest, LegacyGpkgWithoutShapeColumnsFallsBack) {
    using namespace openswmm::gpkg;

    SimulationContext ctx{};
    ctx.options.flow_units = FlowUnits::CFS;
    ctx.spatial.crs = "EPSG:4326";

    // Two curve-less storages (would-be FUNCTIONAL) and one with a curve (TABULAR).
    auto add_storage = [&](const char* nm, const char* curve) {
        const int idx = ctx.node_names.add(nm);
        const auto n = static_cast<std::size_t>(idx + 1);
        ctx.nodes.type.resize(n);
        ctx.nodes.invert_elev.resize(n);
        ctx.nodes.full_depth.resize(n);
        ctx.nodes.init_depth.resize(n);
        ctx.nodes.sur_depth.resize(n);
        ctx.nodes.ponded_area.resize(n);
        ctx.spatial.node_x.push_back(static_cast<double>(idx));
        ctx.spatial.node_y.push_back(0.0);
        auto& S = ctx.node_subtypes.storages;
        const auto sr = static_cast<std::size_t>(
            ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::STORAGE));
        // Write it as a geometric shape so, if the fallback DIDN'T fire, the columns
        // we drop would otherwise have said PYRAMIDAL — proving the fallback is real.
        S.shape[sr] = StorageShape::PYRAMIDAL;
        S.p1[sr] = 30.0;
        S.p2[sr] = 20.0;
        S.p3[sr] = 2.5;
        S.a[sr] = 250.0;
        S.b[sr] = 25.0;
        S.c[sr] = 600.0;
        if (curve)
            S.curve_name[sr] = curve;
    };
    add_storage("SFUN", nullptr);
    add_storage("STAB", "SomeCurve");

    ASSERT_EQ(write_to_file(db_path_, ctx, "legacy"), 0);

    // Drop the post-shipping columns to mimic a pre-shape file (DROP COLUMN needs
    // SQLite >= 3.35, which the vendored build has).
    {
        DbPtr db = open_database(db_path_);
        for (const char* col : {"shape", "p1", "p2", "p3"})
            exec(db.get(), std::string("ALTER TABLE storages DROP COLUMN ") + col);
    }

    SimulationContext in{};
    ASSERT_EQ(read_from_file(db_path_, in, "legacy"), 0)
        << "reader must tolerate a .gpkg that predates the shape columns";

    const auto& S = in.node_subtypes.storages;
    const int ifun = in.node_names.find("SFUN");
    const auto ufun = static_cast<std::size_t>(in.node_subtypes.storage_row(ifun));
    EXPECT_EQ(S.shape[ufun], StorageShape::FUNCTIONAL)
        << "curve-less legacy storage must fall back to FUNCTIONAL";

    const int itab = in.node_names.find("STAB");
    const auto utab = static_cast<std::size_t>(in.node_subtypes.storage_row(itab));
    EXPECT_EQ(S.shape[utab], StorageShape::TABULAR)
        << "curved legacy storage must fall back to TABULAR";
}

// A .gpkg written before the precip scale-factor columns existed must still
// open, with the reader defaulting both factors to 1.0 (a true no-op).
TEST_F(GeoPackageTest, LegacyGpkgWithoutScaleColumnsDefaultsToOne) {
    auto ctx_out = build_test_context(); // S1 has non-default factors
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "legacy"), 0);

    {
        DbPtr db = open_database(db_path_);
        for (const char* col : {"rain_scale_factor", "snow_scale_factor"})
            exec(db.get(), std::string("ALTER TABLE subcatchments DROP COLUMN ") + col);
    }

    SimulationContext in{};
    ASSERT_EQ(read_from_file(db_path_, in, "legacy"), 0)
        << "reader must tolerate a .gpkg that predates the scale columns";

    const int s1 = in.subcatch_names.find("S1");
    ASSERT_GE(s1, 0);
    EXPECT_DOUBLE_EQ(in.subcatches.rain_scale_factor[s1], 1.0)
        << "missing column must default to 1.0, not 0.0";
    EXPECT_DOUBLE_EQ(in.subcatches.snow_scale_factor[s1], 1.0);
}

// A .gpkg written before a subcatchment could repeat an LID control keyed lid_usage by
// (simulation, subcatchment, LID); opening it drops that key and keeps its rows in order.
TEST_F(GeoPackageTest, LegacyLidUsageKeyGivesWayToRepeatedUnits) {
    {
        DbPtr db = open_database(db_path_);
        exec(db.get(), "CREATE TABLE lid_usage (fid INTEGER PRIMARY KEY AUTOINCREMENT, "
                       "simulation_id TEXT NOT NULL, subcatch_id TEXT NOT NULL, "
                       "lid_id TEXT NOT NULL, number INTEGER, area REAL, width REAL, "
                       "init_sat REAL, from_imperv REAL, to_perv INTEGER DEFAULT 0, "
                       "rpt_file TEXT, drain_to TEXT, from_perv REAL DEFAULT 0.0, "
                       "UNIQUE(simulation_id, subcatch_id, lid_id))");
        exec(db.get(), "INSERT INTO lid_usage (simulation_id, subcatch_id, lid_id, number) "
                       "VALUES ('older', 'S1', 'BC', 1)");
    }
    auto db = create_db();
    EXPECT_NO_THROW(exec(db.get(), "INSERT INTO lid_usage (simulation_id, subcatch_id, lid_id, "
                                   "number) VALUES ('older', 'S1', 'BC', 2)"));
    auto stmt = prepare(db.get(), "SELECT number FROM lid_usage WHERE simulation_id = 'older' "
                                  "ORDER BY fid");
    std::vector<int> numbers;
    while (sqlite3_step(stmt.get()) == SQLITE_ROW)
        numbers.push_back(column_int(stmt.get(), 0));
    EXPECT_EQ(numbers, (std::vector<int>{1, 2}));
}

// Phase 7: relational link child tables (conduits/pumps/orifices/weirs/outlets):
// lossless field-set round-trip with the param1/param2 -> NAMED column mapping.
// Emphasis on weir + outlet (no QA model exercises them) and the TABULAR outlet
// rating-curve NAME path; pump/orifice are covered by extran6/extran3 parity too.
TEST_F(GeoPackageTest, LinkSubtypeChildTablesRoundTrip) {
    SimulationContext ctx{};
    ctx.options.flow_units = FlowUnits::CFS; // US: no unit conversion in play
    ctx.spatial.crs = "EPSG:4326";

    auto add_node = [&](const char* nm) {
        int idx = ctx.node_names.add(nm);
        const auto n = static_cast<std::size_t>(idx + 1);
        ctx.nodes.type.resize(n);
        ctx.nodes.invert_elev.resize(n);
        ctx.nodes.full_depth.resize(n);
        ctx.nodes.init_depth.resize(n);
        ctx.nodes.sur_depth.resize(n);
        ctx.nodes.ponded_area.resize(n);
        ctx.nodes.type[static_cast<std::size_t>(idx)] = NodeType::JUNCTION;
        return idx;
    };
    for (const char* nm : {"N0", "N1", "N2", "N3", "N4", "N5"})
        add_node(nm);
    ctx.spatial.node_x = {0.0, 1.0, 2.0, 3.0, 4.0, 5.0};
    ctx.spatial.node_y = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};

    auto add_link = [&](const char* nm, LinkType t, int n1, int n2) {
        int idx = ctx.link_names.add(nm);
        const auto n = static_cast<std::size_t>(idx + 1);
        ctx.links.type.resize(n);
        ctx.links.node1.resize(n);
        ctx.links.node2.resize(n);
        ctx.links.offset1.resize(n);
        ctx.links.offset2.resize(n);
        ctx.links.q0.resize(n);
        ctx.links.q_limit.resize(n);
        ctx.links.direction.resize(n, 1);
        ctx.links.xsect_shape.resize(n);
        ctx.links.xsect_geom1.resize(n);
        ctx.links.xsect_geom2.resize(n);
        ctx.links.xsect_geom3.resize(n);
        ctx.links.xsect_geom4.resize(n);
        ctx.links.xsect_curve.resize(n, -1);
        ctx.links.has_flap_gate.resize(n);
        ctx.links.pump_curve_name.resize(n);
        ctx.spatial.link_vertices_x.resize(n);
        ctx.spatial.link_vertices_y.resize(n);
        ctx.spatial.link_x.resize(n);
        ctx.spatial.link_y.resize(n);
        const int row = ctx.link_subtypes.set_link_type(ctx.links, idx, t);
        ctx.links.node1[idx] = n1;
        ctx.links.node2[idx] = n2;
        return std::make_pair(idx, static_cast<std::size_t>(row));
    };

    auto [pi, pr] = add_link("PMP", LinkType::PUMP, 0, 1);
    ctx.links.pump_curve_name[pi] = "PumpCurve";
    {
        auto& P = ctx.link_subtypes.pumps;
        P.init_state[pr] = 1;
        P.startup[pr] = 2.5;
        P.shutoff[pr] = 1.5;
    }

    auto [oi, orr] = add_link("ORF", LinkType::ORIFICE, 1, 2);
    {
        auto& O = ctx.link_subtypes.orifices;
        O.orifice_type[orr] = 1.0; // SIDE
        O.cd[orr] = 0.65;
        O.orate[orr] = 3600.0;
    }

    auto [wi, wr] = add_link("WER", LinkType::WEIR, 2, 3);
    {
        auto& W = ctx.link_subtypes.weirs;
        W.weir_type[wr] = 3.0; // TRAPEZOIDAL
        W.cd[wr] = 3.33;
        W.crest_height[wr] = 1.25;
        W.end_contractions[wr] = 2.0;
    }

    auto [fi, fr] = add_link("OLF", LinkType::OUTLET, 3, 4);
    {
        auto& U = ctx.link_subtypes.outlets;
        U.outlet_type[fr] = 0.0; // FUNCTIONAL/HEAD
        U.coeff[fr] = 2.5;
        U.expon[fr] = 0.6;
        U.crest_height[fr] = 0.75;
    }

    auto [ti, tr] = add_link("OLT", LinkType::OUTLET, 4, 5);
    ctx.links.pump_curve_name[ti] = "RatingCurve"; // TABULAR rating-curve NAME
    {
        auto& U = ctx.link_subtypes.outlets;
        U.outlet_type[tr] = 3.0; // TABULAR/DEPTH
        U.crest_height[tr] = 0.5;
    }

    ASSERT_EQ(write_to_file(db_path_, ctx, "r"), 0);
    SimulationContext in{};
    ASSERT_EQ(read_from_file(db_path_, in, "r"), 0);

    const int ipmp = in.link_names.find("PMP");
    ASSERT_GE(in.link_subtypes.pump_row(ipmp), 0);
    const auto upr = static_cast<std::size_t>(in.link_subtypes.pump_row(ipmp));
    EXPECT_EQ(in.links.type[ipmp], LinkType::PUMP);
    EXPECT_EQ(in.links.pump_curve_name[ipmp], "PumpCurve");
    EXPECT_EQ(in.link_subtypes.pumps.init_state[upr], 1);
    EXPECT_DOUBLE_EQ(in.link_subtypes.pumps.startup[upr], 2.5);
    EXPECT_DOUBLE_EQ(in.link_subtypes.pumps.shutoff[upr], 1.5);

    const int iorf = in.link_names.find("ORF");
    ASSERT_GE(in.link_subtypes.orifice_row(iorf), 0);
    const auto uor = static_cast<std::size_t>(in.link_subtypes.orifice_row(iorf));
    EXPECT_DOUBLE_EQ(in.link_subtypes.orifices.orifice_type[uor], 1.0); // SIDE round-trips
    EXPECT_DOUBLE_EQ(in.link_subtypes.orifices.cd[uor], 0.65);
    EXPECT_DOUBLE_EQ(in.link_subtypes.orifices.orate[uor], 3600.0);

    const int iwer = in.link_names.find("WER");
    ASSERT_GE(in.link_subtypes.weir_row(iwer), 0);
    const auto uwr = static_cast<std::size_t>(in.link_subtypes.weir_row(iwer));
    EXPECT_DOUBLE_EQ(in.link_subtypes.weirs.weir_type[uwr], 3.0); // TRAPEZOIDAL round-trips
    EXPECT_DOUBLE_EQ(in.link_subtypes.weirs.cd[uwr], 3.33);
    EXPECT_DOUBLE_EQ(in.link_subtypes.weirs.crest_height[uwr], 1.25);
    EXPECT_DOUBLE_EQ(in.link_subtypes.weirs.end_contractions[uwr], 2.0);

    const int iolf = in.link_names.find("OLF");
    ASSERT_GE(in.link_subtypes.outlet_row(iolf), 0);
    const auto ufr = static_cast<std::size_t>(in.link_subtypes.outlet_row(iolf));
    EXPECT_DOUBLE_EQ(in.link_subtypes.outlets.outlet_type[ufr], 0.0); // FUNCTIONAL/HEAD
    EXPECT_DOUBLE_EQ(in.link_subtypes.outlets.coeff[ufr], 2.5);
    EXPECT_DOUBLE_EQ(in.link_subtypes.outlets.expon[ufr], 0.6);
    EXPECT_DOUBLE_EQ(in.link_subtypes.outlets.crest_height[ufr], 0.75);

    const int iolt = in.link_names.find("OLT");
    ASSERT_GE(in.link_subtypes.outlet_row(iolt), 0);
    const auto utr = static_cast<std::size_t>(in.link_subtypes.outlet_row(iolt));
    EXPECT_DOUBLE_EQ(in.link_subtypes.outlets.outlet_type[utr], 3.0); // TABULAR/DEPTH
    EXPECT_EQ(in.links.pump_curve_name[iolt], "RatingCurve"); // rating-curve NAME round-trips
}

TEST_F(GeoPackageTest, CoordinatesRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int j1 = ctx_in.node_names.find("J1");
    ASSERT_GE(j1, 0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.node_x[j1], 1000.0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.node_y[j1], 5000.0);
}

TEST_F(GeoPackageTest, ConduitsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    EXPECT_EQ(ctx_in.link_names.size(), 3);

    int c1 = ctx_in.link_names.find("C1");
    ASSERT_GE(c1, 0);
    EXPECT_EQ(ctx_in.links.type[c1], LinkType::CONDUIT);
    EXPECT_EQ(ctx_in.links.xsect_shape[c1], XsectShape::CIRCULAR);
    EXPECT_DOUBLE_EQ(ctx_in.links.xsect_y_full[c1], 2.0);
    const auto ccr = static_cast<std::size_t>(ctx_in.link_subtypes.conduit_row(c1));
    EXPECT_DOUBLE_EQ(ctx_in.link_subtypes.conduits.roughness[ccr], 0.013);
    EXPECT_DOUBLE_EQ(ctx_in.link_subtypes.conduits.length[ccr], 400.0);
}

TEST_F(GeoPackageTest, LinkConnectivity) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int c1 = ctx_in.link_names.find("C1");
    ASSERT_GE(c1, 0);
    // C1 goes from J1 (idx 0) to J2 (idx 1)
    int from_idx = ctx_in.links.node1[c1];
    int to_idx = ctx_in.links.node2[c1];
    EXPECT_EQ(ctx_in.node_names.name_of(from_idx), "J1");
    EXPECT_EQ(ctx_in.node_names.name_of(to_idx), "J2");
}

TEST_F(GeoPackageTest, VerticesRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int c2 = ctx_in.link_names.find("C2");
    ASSERT_GE(c2, 0);
    ASSERT_EQ(ctx_in.spatial.link_vertices_x[c2].size(), 1u);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.link_vertices_x[c2][0], 2500.0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.link_vertices_y[c2][0], 5100.0);
}

TEST_F(GeoPackageTest, VerticesFollowNodeToNodeOrder) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    // Store C2 geometry in reverse direction: node2 -> interior -> node1.
    auto db = open_database(db_path_);
    auto rev_geom = encode_linestring(std::vector<double>{3000.0, 2500.0, 2000.0},
                                      std::vector<double>{5000.0, 5100.0, 5000.0}, 4326);
    auto upd =
        prepare(db.get(), "UPDATE links SET geom = ? WHERE simulation_id = ? AND link_id = ?");
    bind_blob(upd.get(), 1, rev_geom.data(), static_cast<int>(rev_geom.size()));
    bind_text(upd.get(), 2, "test_run");
    bind_text(upd.get(), 3, "C2");
    ASSERT_EQ(sqlite3_step(upd.get()), SQLITE_DONE);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int c2 = ctx_in.link_names.find("C2");
    ASSERT_GE(c2, 0);
    ASSERT_EQ(ctx_in.spatial.link_vertices_x[c2].size(), 1u);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.link_vertices_x[c2][0], 2500.0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.link_vertices_y[c2][0], 5100.0);
}

TEST_F(GeoPackageTest, VertexBuffersAreRebuiltOnRead) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    // C1 has no interior vertices in the stored geometry.
    SimulationContext ctx_in{};
    ctx_in.spatial.link_vertices_x.resize(1);
    ctx_in.spatial.link_vertices_y.resize(1);
    ctx_in.spatial.link_vertices_x[0] = {123.0, 456.0};
    ctx_in.spatial.link_vertices_y[0] = {789.0, 987.0};

    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int c1 = ctx_in.link_names.find("C1");
    ASSERT_GE(c1, 0);
    EXPECT_TRUE(ctx_in.spatial.link_vertices_x[c1].empty());
    EXPECT_TRUE(ctx_in.spatial.link_vertices_y[c1].empty());
}

TEST_F(GeoPackageTest, SubcatchmentsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    EXPECT_EQ(ctx_in.subcatch_names.size(), 2);

    int s1 = ctx_in.subcatch_names.find("S1");
    ASSERT_GE(s1, 0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.area[s1], 5.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.width[s1], 500.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.slope[s1], 0.01);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.frac_imperv[s1], 0.25);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.n_imperv[s1], 0.01);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.n_perv[s1], 0.1);

    // Precipitation scale factors round-trip; S2 keeps the 1.0 default.
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.rain_scale_factor[s1], 0.5);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.snow_scale_factor[s1], 1.3);
    int s2 = ctx_in.subcatch_names.find("S2");
    ASSERT_GE(s2, 0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.rain_scale_factor[s2], 1.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.snow_scale_factor[s2], 1.0);
}

TEST_F(GeoPackageTest, PavementRegenerationRoundTrip) {
    auto model = build_test_context();
    model.lid_names.add("PP");
    model.lid_controls.names.push_back("PP");
    model.lid_controls.lid_type.push_back("PP");
    model.lid_controls.pavement.push_back({6, 0.25, 0, 2, 5, 0.125, 0.625});
    ASSERT_EQ(write_to_file(db_path_, model, "test_run"), 0);

    SimulationContext loaded;
    ASSERT_EQ(read_from_file(db_path_, loaded, "test_run"), 0);
    ASSERT_EQ(loaded.lid_controls.pavement.size(), 1u);
    EXPECT_EQ(loaded.lid_controls.pavement.front(), model.lid_controls.pavement.front());
}

TEST_F(GeoPackageTest, RainBarrelCoveredRoundTrip) {
    auto model = build_test_context();
    model.lid_names.add("RB");
    model.lid_controls.names.push_back("RB");
    model.lid_controls.lid_type.push_back("RB");
    model.lid_controls.storage.push_back({36, 0.75, 0, 0, 1});
    ASSERT_EQ(write_to_file(db_path_, model, "test_run"), 0);

    SimulationContext loaded;
    ASSERT_EQ(read_from_file(db_path_, loaded, "test_run"), 0);
    ASSERT_EQ(loaded.lid_controls.storage.size(), 1u);
    EXPECT_EQ(loaded.lid_controls.storage.front(), model.lid_controls.storage.front());
}

TEST_F(GeoPackageTest, InfiltrationRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int s1 = ctx_in.subcatch_names.find("S1");
    ASSERT_GE(s1, 0);
    EXPECT_EQ(ctx_in.subcatches.infil_model[s1], 0); // HORTON
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.infil_p1[s1], 3.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.infil_p2[s1], 0.5);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.infil_p3[s1], 4.0);
}

TEST_F(GeoPackageTest, PolygonsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int s1 = ctx_in.subcatch_names.find("S1");
    ASSERT_GE(s1, 0);
    ASSERT_GE(ctx_in.spatial.subcatch_polygon_x[s1].size(), 4u);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.subcatch_polygon_x[s1][0], 0.0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.subcatch_polygon_x[s1][1], 100.0);
}

TEST_F(GeoPackageTest, PolygonBuffersAreRebuiltOnRead) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    // Remove S2 geometry from DB so reader should leave an empty polygon,
    // not stale values from a prior context state.
    auto db = open_database(db_path_);
    auto upd =
        prepare(db.get(),
                "UPDATE subcatchments SET geom = NULL WHERE simulation_id = ? AND subcatch_id = ?");
    bind_text(upd.get(), 1, "test_run");
    bind_text(upd.get(), 2, "S2");
    ASSERT_EQ(sqlite3_step(upd.get()), SQLITE_DONE);

    SimulationContext ctx_in{};
    ctx_in.spatial.subcatch_polygon_x.resize(2);
    ctx_in.spatial.subcatch_polygon_y.resize(2);
    ctx_in.spatial.subcatch_polygon_x[1] = {9.0, 8.0, 7.0};
    ctx_in.spatial.subcatch_polygon_y[1] = {6.0, 5.0, 4.0};

    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int s2 = ctx_in.subcatch_names.find("S2");
    ASSERT_GE(s2, 0);
    EXPECT_TRUE(ctx_in.spatial.subcatch_polygon_x[s2].empty());
    EXPECT_TRUE(ctx_in.spatial.subcatch_polygon_y[s2].empty());
}

TEST_F(GeoPackageTest, RainGagesRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    EXPECT_EQ(ctx_in.gage_names.size(), 1);
    int rg = ctx_in.gage_names.find("RG1");
    ASSERT_GE(rg, 0);
    EXPECT_EQ(ctx_in.gages.rain_type[rg], 1);
    EXPECT_EQ(ctx_in.gages.interval_sec[rg], 3600);
    EXPECT_DOUBLE_EQ(ctx_in.gages.snow_factor[rg], 1.0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.gage_x[rg], 1500.0);
    EXPECT_DOUBLE_EQ(ctx_in.spatial.gage_y[rg], 5500.0);
}

TEST_F(GeoPackageTest, TimeseriesRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int ts = ctx_in.find_timeseries("TS1");
    ASSERT_GE(ts, 0);
    EXPECT_EQ(ctx_in.tables[ts].type, TableType::TIMESERIES);
    ASSERT_EQ(ctx_in.tables[ts].x.size(), 4u);
    EXPECT_DOUBLE_EQ(ctx_in.tables[ts].y[0], 0.5);
    EXPECT_DOUBLE_EQ(ctx_in.tables[ts].y[1], 2.0);
}

// A series authored as elapsed time must come back as one: without the flags
// it reloads as absolute dates and stops following START_DATE.
TEST_F(GeoPackageTest, TimeseriesRelativeFlagsRoundTrip) {
    auto ctx_out = build_test_context();
    int ts_out = ctx_out.find_timeseries("TS1");
    ASSERT_GE(ts_out, 0);
    ctx_out.tables[ts_out].n_relative = 2;
    ctx_out.tables[ts_out].rel_anchor = 36000.25;
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);
    int ts = ctx_in.find_timeseries("TS1");
    ASSERT_GE(ts, 0);
    EXPECT_EQ(ctx_in.tables[ts].n_relative, 2);
    EXPECT_DOUBLE_EQ(ctx_in.tables[ts].rel_anchor, 36000.25);
    EXPECT_EQ(ctx_in.tables[ts].x, ctx_out.tables[ts_out].x);
}

// A FILE-backed series is embedded once, from its file. Cached rows used to be
// written as well, in a second timestamp encoding, and the series reloaded empty.
TEST_F(GeoPackageTest, FileBackedTimeseriesIsStoredOnce) {
    const fs::path src = fs::temp_directory_path() / "test_openswmm_ts_file.dat";
    {
        std::ofstream o(src);
        o << "01/01/2026 00:00 0.10\n01/01/2026 01:00 0.05\n";
    }
    auto ctx_out = build_test_context();
    int ts_out = ctx_out.find_timeseries("TS1");
    ASSERT_GE(ts_out, 0);
    ctx_out.tables[ts_out].file_path = src.string();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);
    {
        auto db = open_database(db_path_, SQLITE_OPEN_READONLY);
        auto stmt = prepare(db.get(), "SELECT source, COUNT(*) FROM input_timeseries "
                                      "WHERE series_id='TS1' GROUP BY source");
        ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
        EXPECT_EQ(column_text(stmt.get(), 0), "imported_from_file");
        EXPECT_EQ(column_int(stmt.get(), 1), 2);
        EXPECT_EQ(sqlite3_step(stmt.get()), SQLITE_DONE);
    }
    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);
    int ts = ctx_in.find_timeseries("TS1");
    ASSERT_GE(ts, 0);
    EXPECT_FALSE(ctx_in.tables[ts].file_path.empty());
    EXPECT_TRUE(ctx_in.tables[ts].x.empty()); // rows live in the materialised file
    std::remove(src.string().c_str());
}

// A saved project whose rows were moved to a run (the GUI's save-in-place test does this)
// keeps its own, now empty, "default" row. Opening reads the run's model, not the empty one.
TEST_F(GeoPackageTest, OpenSkipsAnEmptyProjectRowForTheModelThatHasRows) {
    auto saved_ctx = build_test_context();
    GeoPackageInputPlugin writer;
    ASSERT_EQ(writer.write(db_path_, saved_ctx), 0);
    {
        auto db = open_database(db_path_);
        exec(db.get(), "PRAGMA foreign_keys=OFF");
        std::vector<std::string> tables;
        {
            auto list = prepare(db.get(), "SELECT m.name FROM sqlite_master m JOIN "
                                          "pragma_table_info(m.name) p ON p.name='simulation_id' "
                                          "WHERE m.type='table' AND m.name<>'simulations'");
            while (sqlite3_step(list.get()) == SQLITE_ROW)
                tables.push_back(column_text(list.get(), 0));
        }
        for (const auto& table : tables)
            exec(db.get(), "UPDATE " + table + " SET simulation_id='run_1'");
        exec(db.get(), "INSERT INTO simulations (simulation_id, name, created_at, engine_version) "
                       "VALUES ('run_1', 'run_1', '2026-11-11T00:00:00Z', 'test')");
    }
    SimulationContext ctx{};
    GeoPackageInputPlugin reader;
    ASSERT_EQ(reader.read(db_path_, ctx), 0);
    EXPECT_GT(ctx.n_nodes(), 0);
}

// Save writes the model under "default", marked as a model; a run's snapshot has
// a run row. Reopening must load the saved model.
TEST_F(GeoPackageTest, SavedModelWinsOverRunSnapshotOnOpen) {
    auto run_ctx = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, run_ctx, "run_1"), 0);
    {
        auto db = open_database(db_path_);
        exec(db.get(), "UPDATE simulations SET status='completed' WHERE simulation_id='run_1'");
    }
    GeoPackageInputPlugin plugin;
    {
        // Only the run snapshot exists: it is still what opens.
        SimulationContext ctx{};
        GeoPackageInputPlugin reader;
        ASSERT_EQ(reader.read(db_path_, ctx), 0);
        EXPECT_DOUBLE_EQ(ctx.tables[ctx.find_timeseries("TS1")].y[0], 0.5);
    }
    auto saved_ctx = build_test_context();
    saved_ctx.tables[saved_ctx.find_timeseries("TS1")].y[0] = 9.0;
    ASSERT_EQ(plugin.write(db_path_, saved_ctx), 0);

    SimulationContext ctx{};
    GeoPackageInputPlugin reader;
    ASSERT_EQ(reader.read(db_path_, ctx), 0);
    int ts = ctx.find_timeseries("TS1");
    ASSERT_GE(ts, 0);
    EXPECT_DOUBLE_EQ(ctx.tables[ts].y[0], 9.0);
}

TEST_F(GeoPackageTest, CurvesRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    int sc = ctx_in.find_curve("StorageCurve1");
    ASSERT_GE(sc, 0);
    EXPECT_NE(ctx_in.tables[sc].type, TableType::TIMESERIES);
    ASSERT_EQ(ctx_in.tables[sc].x.size(), 3u);
    EXPECT_DOUBLE_EQ(ctx_in.tables[sc].x[0], 0.0);
    EXPECT_DOUBLE_EQ(ctx_in.tables[sc].y[0], 100.0);
    EXPECT_DOUBLE_EQ(ctx_in.tables[sc].y[2], 500.0);
}

TEST_F(GeoPackageTest, PollutantsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    EXPECT_EQ(ctx_in.pollutant_names.size(), 1);
    int tss = ctx_in.pollutant_names.find("TSS");
    ASSERT_GE(tss, 0);
    EXPECT_EQ(ctx_in.pollutants.units[tss], MassUnits::MG_PER_L);
    EXPECT_DOUBLE_EQ(ctx_in.pollutants.c_rain[tss], 12.5);
    EXPECT_DOUBLE_EQ(ctx_in.pollutants.c_gw[tss], 1.25);
    // Iteration 4 — Crdii/Cdwf/Cinit no longer drop on a .gpkg round-trip.
    EXPECT_DOUBLE_EQ(ctx_in.pollutants.c_rdii[tss], 2.5);
    EXPECT_DOUBLE_EQ(ctx_in.pollutants.c_dwf[tss], 3.5);
    EXPECT_DOUBLE_EQ(ctx_in.pollutants.c_inflow[tss], 7.25);
    EXPECT_DOUBLE_EQ(ctx_in.pollutants.init_conc[tss], 4.5);
}

TEST_F(GeoPackageTest, QualityTablesRoundTrip) {
    // Iteration 4 — landuses / buildup / washoff / coverages / loadings.
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    ASSERT_EQ(ctx_in.landuse_names.size(), 2);
    const int res = ctx_in.landuse_names.find("Res");
    const int com = ctx_in.landuse_names.find("Com");
    ASSERT_GE(res, 0);
    ASSERT_GE(com, 0);
    EXPECT_DOUBLE_EQ(ctx_in.landuses.sweep_interval[res], 7.0);
    EXPECT_DOUBLE_EQ(ctx_in.landuses.sweep_removal[res], 0.5);
    EXPECT_DOUBLE_EQ(ctx_in.landuses.last_swept[res], 2.0);
    EXPECT_DOUBLE_EQ(ctx_in.landuses.sweep_interval[com], 14.0);

    const int np = ctx_in.pollutant_names.size();
    ASSERT_EQ(np, 1);
    ASSERT_EQ(ctx_in.buildup.n_landuses, 2);
    ASSERT_EQ(ctx_in.buildup.n_pollutants, 1);
    EXPECT_EQ(ctx_in.buildup.func_type[res * np + 0], 1); // POW
    EXPECT_DOUBLE_EQ(ctx_in.buildup.coeff1[res * np + 0], 100.0);
    EXPECT_DOUBLE_EQ(ctx_in.buildup.coeff2[res * np + 0], 2.0);
    EXPECT_DOUBLE_EQ(ctx_in.buildup.coeff3[res * np + 0], 1.5);
    EXPECT_EQ(ctx_in.buildup.normalizer[res * np + 0], 0);
    EXPECT_EQ(ctx_in.buildup.func_type[com * np + 0], 3); // SAT
    EXPECT_EQ(ctx_in.buildup.normalizer[com * np + 0], 1);

    ASSERT_EQ(ctx_in.washoff.n_landuses, 2);
    EXPECT_EQ(ctx_in.washoff.func_type[res * np + 0], 1); // EXP
    EXPECT_DOUBLE_EQ(ctx_in.washoff.coeff[res * np + 0], 0.1);
    EXPECT_DOUBLE_EQ(ctx_in.washoff.expon[res * np + 0], 1.2);
    EXPECT_DOUBLE_EQ(ctx_in.washoff.sweep_effic[res * np + 0], 30.0);
    EXPECT_DOUBLE_EQ(ctx_in.washoff.bmp_effic[res * np + 0], 15.0);
    EXPECT_EQ(ctx_in.washoff.func_type[com * np + 0], 0); // NONE

    const int s1 = ctx_in.subcatch_names.find("S1");
    const int s2 = ctx_in.subcatch_names.find("S2");
    ASSERT_GE(s1, 0);
    ASSERT_GE(s2, 0);
    const int nLu = ctx_in.subcatches.coverage_n_landuses;
    ASSERT_EQ(nLu, 2);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.coverage[s1 * nLu + res], 60.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.coverage[s1 * nLu + com], 40.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.coverage[s2 * nLu + res], 25.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.coverage[s2 * nLu + com], 0.0);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.sweep_last_swept[s1 * nLu + res], 1.0);

    ASSERT_EQ(ctx_in.subcatches.conc_n_pollutants, 1);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.init_loading[s1 * np + 0], 1.5);
    EXPECT_DOUBLE_EQ(ctx_in.subcatches.init_loading[s2 * np + 0], 2.25);
}

TEST_F(GeoPackageTest, PatternsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    // Find pattern by name (PatternData.names is a plain vector)
    int pat = -1;
    for (int k = 0; k < static_cast<int>(ctx_in.patterns.names.size()); ++k) {
        if (ctx_in.patterns.names[k] == "DWF_Pattern") {
            pat = k;
            break;
        }
    }
    ASSERT_GE(pat, 0);
    EXPECT_EQ(ctx_in.patterns.types[pat], 0); // MONTHLY
    ASSERT_EQ(ctx_in.patterns.factors[pat].size(), 12u);
    EXPECT_DOUBLE_EQ(ctx_in.patterns.factors[pat][0], 1.0);
    EXPECT_DOUBLE_EQ(ctx_in.patterns.factors[pat][2], 1.2);
}

TEST_F(GeoPackageTest, TagsRoundTrip) {
    auto ctx_out = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx_out, "test_run"), 0);

    SimulationContext ctx_in{};
    ASSERT_EQ(read_from_file(db_path_, ctx_in, "test_run"), 0);

    {
        const int j1 = ctx_in.node_names.find("J1");
        ASSERT_GE(j1, 0);
        EXPECT_EQ(ctx_in.nodes.tags[static_cast<std::size_t>(j1)], "upstream");
        const int c1 = ctx_in.link_names.find("C1");
        ASSERT_GE(c1, 0);
        EXPECT_EQ(ctx_in.links.tags[static_cast<std::size_t>(c1)], "trunk");
        const int s1 = ctx_in.subcatch_names.find("S1");
        ASSERT_GE(s1, 0);
        EXPECT_EQ(ctx_in.subcatches.tags[static_cast<std::size_t>(s1)], "residential");
    }
}

// ============================================================================
// Network topology query test
// ============================================================================

TEST_F(GeoPackageTest, TopologyTablesPopulated) {
    auto ctx_out = build_test_context();
    {
        auto db = create_db();
        write_model(db.get(), ctx_out, "test_run");
    }

    auto db = open_database(db_path_, SQLITE_OPEN_READONLY);

    // Check node_links
    auto stmt =
        prepare(db.get(), "SELECT count(*) FROM node_links WHERE simulation_id = 'test_run'");
    ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
    EXPECT_EQ(column_int(stmt.get(), 0), 3); // 3 conduits

    // Check subcatch_routing
    auto stmt2 =
        prepare(db.get(), "SELECT count(*) FROM subcatch_routing WHERE simulation_id = 'test_run'");
    ASSERT_EQ(sqlite3_step(stmt2.get()), SQLITE_ROW);
    EXPECT_EQ(column_int(stmt2.get(), 0), 2); // 2 subcatchments

    // Verify upstream trace works
    auto stmt3 = prepare(
        db.get(),
        "SELECT from_node FROM node_links WHERE simulation_id = 'test_run' AND to_node = 'J2'");
    ASSERT_EQ(sqlite3_step(stmt3.get()), SQLITE_ROW);
    EXPECT_EQ(column_text(stmt3.get(), 0), "J1");
}

// ============================================================================
// Multi-simulation coexistence test
// ============================================================================

TEST_F(GeoPackageTest, MultipleSimulationRuns) {
    auto ctx = build_test_context();

    // Write two runs to the same file
    {
        auto db = open_database(db_path_);
        create_schema(db.get());
        write_model(db.get(), ctx, "run_a");
        write_model(db.get(), ctx, "run_b");
    }

    // Verify both coexist
    auto db = open_database(db_path_, SQLITE_OPEN_READONLY);
    auto stmt = prepare(db.get(), "SELECT count(DISTINCT simulation_id) FROM nodes");
    ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
    EXPECT_EQ(column_int(stmt.get(), 0), 2);

    // Read run_a
    SimulationContext ctx_a{};
    ASSERT_EQ(read_model(db.get(), ctx_a, "run_a"), 0);
    EXPECT_EQ(ctx_a.node_names.size(), 4);

    // Read run_b
    SimulationContext ctx_b{};
    ASSERT_EQ(read_model(db.get(), ctx_b, "run_b"), 0);
    EXPECT_EQ(ctx_b.node_names.size(), 4);
}

// A caller may name its partition like the one a save stages in (#400): that partition is saved
// directly, and a save over it keeps its model.
TEST_F(GeoPackageTest, APartitionNamedLikeTheSaveStagingKeepsItsModel) {
    auto ctx = build_test_context();
    {
        auto db = open_database(db_path_);
        create_schema(db.get());
        write_model(db.get(), ctx, "save:staging");
        write_model(db.get(), ctx, "save:staging");
    }
    auto db = open_database(db_path_, SQLITE_OPEN_READONLY);
    SimulationContext read{};
    ASSERT_EQ(read_model(db.get(), read, "save:staging"), 0);
    EXPECT_EQ(read.node_names.size(), 4);
}

// ============================================================================
// GeoPackage metadata test
// ============================================================================

TEST_F(GeoPackageTest, FeatureTablesRegistered) {
    auto ctx = build_test_context();
    ASSERT_EQ(write_to_file(db_path_, ctx, "test_run"), 0);

    auto db = open_database(db_path_, SQLITE_OPEN_READONLY);

    // Check gpkg_contents
    auto stmt = prepare(db.get(), "SELECT count(*) FROM gpkg_contents c JOIN sqlite_master m ON "
                                  "m.name = c.table_name WHERE c.data_type = 'features' AND "
                                  "m.type = 'table'");
    ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
    // nodes, links, subcatchments, storage_polygons, rain_gages
    EXPECT_EQ(column_int(stmt.get(), 0), 5);
    // and the views of the saved model alone
    auto views = prepare(db.get(), "SELECT c.table_name FROM gpkg_contents c JOIN sqlite_master "
                                   "m ON m.name = c.table_name WHERE c.data_type = 'features' "
                                   "AND m.type = 'view' ORDER BY c.table_name");
    std::vector<std::string> view_names;
    while (sqlite3_step(views.get()) == SQLITE_ROW)
        view_names.push_back(column_text(views.get(), 0));
    EXPECT_EQ(view_names,
              (std::vector<std::string>{"links_current", "nodes_current", "rain_gages_current",
                                        "subcatchments_current"}));

    // Check gpkg_geometry_columns
    auto stmt2 =
        prepare(db.get(),
                "SELECT geometry_type_name FROM gpkg_geometry_columns WHERE table_name = 'nodes'");
    ASSERT_EQ(sqlite3_step(stmt2.get()), SQLITE_ROW);
    EXPECT_EQ(column_text(stmt2.get(), 0), "POINT");

    auto stmt3 =
        prepare(db.get(),
                "SELECT geometry_type_name FROM gpkg_geometry_columns WHERE table_name = 'links'");
    ASSERT_EQ(sqlite3_step(stmt3.get()), SQLITE_ROW);
    EXPECT_EQ(column_text(stmt3.get(), 0), "LINESTRING");

    auto stmt4 = prepare(
        db.get(),
        "SELECT geometry_type_name FROM gpkg_geometry_columns WHERE table_name = 'subcatchments'");
    ASSERT_EQ(sqlite3_step(stmt4.get()), SQLITE_ROW);
    EXPECT_EQ(column_text(stmt4.get(), 0), "MULTIPOLYGON");

    // Storage footprints are a layer of their own.
    auto stmt5 = prepare(db.get(), "SELECT geometry_type_name FROM gpkg_geometry_columns "
                                   "WHERE table_name = 'storage_polygons'");
    ASSERT_EQ(sqlite3_step(stmt5.get()), SQLITE_ROW);
    EXPECT_EQ(column_text(stmt5.get(), 0), "MULTIPOLYGON");
}

// ============================================================================
// Plugin component info tests
// ============================================================================

TEST(GeoPackagePluginInfoTest, Metadata) {
    auto& info = GeoPackagePluginInfo::instance();

    EXPECT_EQ(info.id(), "org.hydrocouple.openswmm.plugins.geopackage");
    EXPECT_EQ(info.caption(), "GeoPackage I/O Plugin");
    EXPECT_FALSE(info.description().empty());
    EXPECT_EQ(info.version(), "1.0.0");
    EXPECT_EQ(info.vendor(), "HydroCouple");
    EXPECT_FALSE(info.url().empty());
    EXPECT_EQ(info.license_type(), "Apache-2.0");
    EXPECT_FALSE(info.license_text().empty());
    EXPECT_TRUE(info.has_input());
    EXPECT_TRUE(info.has_output());
    EXPECT_TRUE(info.has_report());

    auto tags = info.tags();
    EXPECT_GE(tags.size(), 3u);
    EXPECT_NE(std::find(tags.begin(), tags.end(), "geopackage"), tags.end());
    EXPECT_NE(std::find(tags.begin(), tags.end(), "sqlite"), tags.end());
    EXPECT_NE(std::find(tags.begin(), tags.end(), "spatial"), tags.end());
}

TEST(GeoPackagePluginInfoTest, RegistrationInitiallyFalse) {
    // Note: singleton state persists across tests. This test may need to run
    // before RegisterSucceeds if ordering matters. GTest runs in declaration order.
    // We re-check after register below.
    auto& info = GeoPackagePluginInfo::instance();
    // After the RegisterSucceeds test runs, this will be true.
    // Just verify the method exists and returns a bool.
    (void)info.registered();
}

TEST(GeoPackagePluginInfoTest, RegisterSucceeds) {
    auto& info = GeoPackagePluginInfo::instance();

    RegistrationInfo reg;
    reg.license_key = "OPEN-2026-GPKG";
    reg.organization = "Test Org";
    reg.contact_email = "test@example.com";
    reg.deployment_id = "unit-test-001";

    bool result = info.register_plugin(reg);
    EXPECT_TRUE(result);
    EXPECT_TRUE(info.registered());

    EXPECT_EQ(info.registration_info().organization, "Test Org");
    EXPECT_EQ(info.registration_info().license_key, "OPEN-2026-GPKG");
    EXPECT_EQ(info.registration_info().deployment_id, "unit-test-001");
}

TEST(GeoPackagePluginInfoTest, FactoryCreatesInputPlugin) {
    auto& info = GeoPackagePluginInfo::instance();
    auto* plugin = info.create_input_plugin();
    ASSERT_NE(plugin, nullptr);

    // Verify it's a GeoPackageInputPlugin
    auto* gpkg_plugin = dynamic_cast<GeoPackageInputPlugin*>(plugin);
    EXPECT_NE(gpkg_plugin, nullptr);

    delete plugin;
}

TEST(GeoPackagePluginInfoTest, FactoryCreatesOutputPlugin) {
    auto& info = GeoPackagePluginInfo::instance();
    auto* plugin = info.create_output_plugin();
    ASSERT_NE(plugin, nullptr);
    delete plugin;
}

TEST(GeoPackagePluginInfoTest, FactoryCreatesReportPlugin) {
    auto& info = GeoPackagePluginInfo::instance();
    auto* plugin = info.create_report_plugin();
    ASSERT_NE(plugin, nullptr);
    delete plugin;
}

// Slice RC.2 hid the `openswmm_plugin_info` C export from the engine SHARED
// (visibility=hidden + no public header declaration) to plug the dlsym leak
// that PluginFactory::discover() was inadvertently picking up. The symbol
// is still emitted into the openswmm_geopackage STATIC archive that this
// test links, so a local forward declaration is sufficient to call it from
// the test executable without re-exporting it for third-party consumers.
/**
 * @brief Borrow the hidden GeoPackage compatibility-factory metadata singleton.
 *
 * This local declaration permits the statically linked test to call the hidden symbol; supported
 * engine discovery uses the registered built-in factory. No new component is allocated.
 * @return Non-owning IPluginComponentInfo pointer to the GeoPackage singleton; never delete.
 */
extern "C" openswmm::IPluginComponentInfo* openswmm_plugin_info(void);

TEST(GeoPackagePluginInfoTest, CExportFunction) {
    // Verify the C export returns the same singleton
    auto* exported = openswmm_plugin_info();
    ASSERT_NE(exported, nullptr);
    EXPECT_EQ(exported->id(), "org.hydrocouple.openswmm.plugins.geopackage");
    EXPECT_EQ(exported, &GeoPackagePluginInfo::instance());
}

// ============================================================================
// C API tests
// ============================================================================

#include <openswmm/engine/openswmm_geopackage.h>

class GeoPackageCApiTest : public ::testing::Test {
protected:
    std::string db_path_;

    /**
     * @brief Create the fixed temporary C API GeoPackage fixture using the C++ writer.
     *
     * Selects temp_directory_path()/test_capi.gpkg, ignores prior-file removal status, builds the
     * minimal context and calls write_to_file with run_1. Writer/filesystem exceptions propagate; the
     * fixed name assumes exclusive test-process use. Does not preinsert simulation result rows.
     */
    void SetUp() override {
        db_path_ = (fs::temp_directory_path() / "test_capi.gpkg").string();
        std::remove(db_path_.c_str());
        // Create and populate a GeoPackage via the C++ API so the C API can read it
        auto ctx = build_test_context_for_capi();
        write_to_file(db_path_, ctx, "run_1");
    }

    /**
     * @brief Remove the C API fixture database after its case.
     *
     * Ignores removal status; database/read handles must be released by their owning scopes before
     * cleanup. Does not clean arbitrary auxiliary files.
     */
    void TearDown() override { std::remove(db_path_.c_str()); }

    // Minimal context with results pre-inserted for read tests
    /**
     * @brief Build the minimal two-junction/one-conduit C API readback context.
     *
     * Despite older ordinary comments, this builder creates neither an outfall nor result rows.
     * Intended for persistence/read API tests, with only the explicit model fields populated; does not
     * run the engine.
     * @return Owned uninitialized context with numeric flow-unit code 1, EPSG:4326 metadata, J1/J2
     *     coordinates and one 400 ft circular conduit.
     */
    SimulationContext build_test_context_for_capi() {
        SimulationContext ctx{};
        ctx.options.flow_units = static_cast<FlowUnits>(1);
        ctx.spatial.crs = "EPSG:4326";

        // 2 junctions + 1 outfall
        for (const auto& name : {"J1", "J2"}) {
            int idx = ctx.node_names.add(name);
            ctx.nodes.type.resize(idx + 1);
            ctx.nodes.invert_elev.resize(idx + 1);
            ctx.nodes.full_depth.resize(idx + 1);
            ctx.nodes.init_depth.resize(idx + 1);
            ctx.nodes.sur_depth.resize(idx + 1);
            ctx.nodes.ponded_area.resize(idx + 1);
            ctx.nodes.type[idx] = NodeType::JUNCTION;
            ctx.nodes.invert_elev[idx] = 100.0 - idx * 2.0;
            ctx.nodes.full_depth[idx] = 6.0;
        }
        ctx.spatial.node_x = {1000.0, 2000.0};
        ctx.spatial.node_y = {5000.0, 5000.0};

        // 1 conduit
        {
            int idx = ctx.link_names.add("C1");
            ctx.links.type.resize(idx + 1);
            ctx.links.node1.resize(idx + 1);
            ctx.links.node2.resize(idx + 1);
            ctx.links.offset1.resize(idx + 1);
            ctx.links.offset2.resize(idx + 1);
            ctx.links.q0.resize(idx + 1);
            ctx.links.q_limit.resize(idx + 1);
            ctx.links.xsect_shape.resize(idx + 1);
            ctx.links.xsect_y_full.resize(idx + 1);
            ctx.links.xsect_a_full.resize(idx + 1);
            ctx.links.xsect_w_max.resize(idx + 1);
            ctx.links.xsect_curve.resize(idx + 1, -1);
            ctx.links.has_flap_gate.resize(idx + 1);
            ctx.links.pump_curve_name.resize(idx + 1);
            ctx.links.xsect_y_bot.resize(idx + 1);
            ctx.spatial.link_vertices_x.resize(idx + 1);
            ctx.spatial.link_vertices_y.resize(idx + 1);
            ctx.spatial.link_x.resize(idx + 1);
            ctx.spatial.link_y.resize(idx + 1);
            const auto cr = static_cast<std::size_t>(
                ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::CONDUIT));
            auto& C = ctx.link_subtypes.conduits;
            ctx.links.node1[idx] = 0;
            ctx.links.node2[idx] = 1;
            ctx.links.xsect_shape[idx] = XsectShape::CIRCULAR;
            ctx.links.xsect_y_full[idx] = 2.0;
            C.roughness[cr] = 0.013;
            C.length[cr] = 400.0;
        }

        return ctx;
    }
};

TEST_F(GeoPackageCApiTest, OpenClose) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);
    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, OpenNullPath) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(nullptr);
    EXPECT_EQ(gpkg, nullptr);
}

TEST_F(GeoPackageCApiTest, Registration) {
    int rc = swmm_gpkg_register("TEST-KEY", "Test Org", "test@test.com", "deploy-1");
    EXPECT_EQ(rc, 1);
    EXPECT_EQ(swmm_gpkg_is_registered(), 1);
}

TEST_F(GeoPackageCApiTest, ReadModelCounts) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    EXPECT_EQ(swmm_gpkg_node_count(gpkg, "run_1"), 2);
    EXPECT_EQ(swmm_gpkg_link_count(gpkg, "run_1"), 1);
    EXPECT_EQ(swmm_gpkg_topology_edge_count(gpkg, "run_1"), 1);
    EXPECT_GE(swmm_gpkg_variable_count(gpkg), 20);

    // Non-existent simulation
    EXPECT_EQ(swmm_gpkg_node_count(gpkg, "nonexistent"), 0);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, TransactionCommit) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    EXPECT_EQ(swmm_gpkg_begin(gpkg), SWMM_GPKG_OK);

    int sid = swmm_gpkg_create_observed_series(gpkg, "test_series_txn", "depth", "NODE", "J1",
                                               "Test", "m");
    EXPECT_GE(sid, 0);

    EXPECT_EQ(swmm_gpkg_write_observed_value(gpkg, sid, "2026-01-01T00:00:00Z", 1.0, "A"),
              SWMM_GPKG_OK);

    EXPECT_EQ(swmm_gpkg_commit(gpkg), SWMM_GPKG_OK);

    // Verify persisted
    EXPECT_EQ(swmm_gpkg_observed_value_count(gpkg, sid), 1);

    swmm_gpkg_close(gpkg);
}

// A variable an observed series creates carries the given units in both labels.
TEST_F(GeoPackageCApiTest, AnObservedVariableCarriesItsUnitsInBothLabels) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);
    EXPECT_GE(swmm_gpkg_create_observed_series(gpkg, "turbidity_series", "turbidity", "NODE", "J1",
                                               "Sensor", "NTU"),
              0);
    EXPECT_EQ(swmm_gpkg_query_int(gpkg, "SELECT count(*) FROM variables WHERE name = 'turbidity' "
                                        "AND units = 'NTU' AND units_us = 'NTU'"),
              1);
    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, TransactionRollback) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    int sid = swmm_gpkg_create_observed_series(gpkg, "test_series_rb", "depth", "NODE", "J1",
                                               "Test", "m");
    EXPECT_GE(sid, 0);

    EXPECT_EQ(swmm_gpkg_begin(gpkg), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_write_observed_value(gpkg, sid, "2026-01-01T00:00:00Z", 99.0, nullptr),
              SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_rollback(gpkg), SWMM_GPKG_OK);

    // Should have 0 values after rollback
    EXPECT_EQ(swmm_gpkg_observed_value_count(gpkg, sid), 0);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, BulkWriteObservedValues) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    int sid =
        swmm_gpkg_create_observed_series(gpkg, "bulk_flow", "flow", "LINK", "C1", "Sensor", "CMS");
    EXPECT_GE(sid, 0);

    // Prepare vectors
    const char* timestamps[] = {"2026-01-15T08:00:00Z", "2026-01-15T09:00:00Z",
                                "2026-01-15T10:00:00Z", "2026-01-15T11:00:00Z",
                                "2026-01-15T12:00:00Z"};
    double values[] = {1.5, 2.3, 1.8, 3.1, 2.7};
    const char* flags[] = {"A", "A", "P", "A", "E"};

    // Bulk write in a transaction
    EXPECT_EQ(swmm_gpkg_begin(gpkg), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_write_observed_values(gpkg, sid, timestamps, values, flags, 5),
              SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_commit(gpkg), SWMM_GPKG_OK);

    EXPECT_EQ(swmm_gpkg_observed_value_count(gpkg, sid), 5);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, BulkWriteNullFlags) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    int sid = swmm_gpkg_create_observed_series(gpkg, "noflag_series", "depth", "NODE", "J1",
                                               "Sensor", "m");
    EXPECT_GE(sid, 0);

    const char* timestamps[] = {"2026-01-01T00:00:00Z", "2026-01-01T01:00:00Z"};
    double values[] = {0.5, 0.7};

    EXPECT_EQ(swmm_gpkg_begin(gpkg), SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_write_observed_values(gpkg, sid, timestamps, values, nullptr, 2),
              SWMM_GPKG_OK);
    EXPECT_EQ(swmm_gpkg_commit(gpkg), SWMM_GPKG_OK);

    EXPECT_EQ(swmm_gpkg_observed_value_count(gpkg, sid), 2);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, BulkReadObservedValues) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    // Write some data
    int sid =
        swmm_gpkg_create_observed_series(gpkg, "read_test", "flow", "LINK", "C1", "Gauge", "CMS");
    EXPECT_GE(sid, 0);

    const char* timestamps[] = {"2026-03-01T00:00:00Z", "2026-03-01T01:00:00Z",
                                "2026-03-01T02:00:00Z"};
    double write_vals[] = {10.0, 20.0, 30.0};

    swmm_gpkg_begin(gpkg);
    swmm_gpkg_write_observed_values(gpkg, sid, timestamps, write_vals, nullptr, 3);
    swmm_gpkg_commit(gpkg);

    // Bulk read back
    double read_vals[3] = {};
    char ts_buf[3 * 32] = {}; // 3 timestamps, 32 chars each
    int n = swmm_gpkg_read_observed_values(gpkg, sid, ts_buf, 32, read_vals, 3);
    EXPECT_EQ(n, 3);
    EXPECT_DOUBLE_EQ(read_vals[0], 10.0);
    EXPECT_DOUBLE_EQ(read_vals[1], 20.0);
    EXPECT_DOUBLE_EQ(read_vals[2], 30.0);
    EXPECT_STREQ(ts_buf + 0 * 32, "2026-03-01T00:00:00Z");
    EXPECT_STREQ(ts_buf + 1 * 32, "2026-03-01T01:00:00Z");
    EXPECT_STREQ(ts_buf + 2 * 32, "2026-03-01T02:00:00Z");

    // Read without timestamps (NULL)
    double read_vals2[3] = {};
    int n2 = swmm_gpkg_read_observed_values(gpkg, sid, nullptr, 0, read_vals2, 3);
    EXPECT_EQ(n2, 3);
    EXPECT_DOUBLE_EQ(read_vals2[2], 30.0);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, ReadResultTimeseries) {
    // First insert some results via the C++ API (simulating engine output)
    {
        auto db = open_database(db_path_);
        // Create a simulation entry
        exec(
            db.get(),
            "INSERT OR REPLACE INTO simulations (simulation_id, name, created_at, engine_version, status) "
            "VALUES ('run_1', 'test', '2026-01-01', '6.0.0', 'completed')");
        // Insert result rows
        auto var_stmt = prepare(
            db.get(),
            "SELECT variable_id FROM variables WHERE name = 'depth' AND object_type = 'NODE'");
        ASSERT_EQ(sqlite3_step(var_stmt.get()), SQLITE_ROW);
        int vid = column_int(var_stmt.get(), 0);

        auto ins = prepare(
            db.get(),
            "INSERT INTO result_timeseries (simulation_id, object_type, object_id, variable_id, elapsed_time, value) "
            "VALUES ('run_1', 'NODE', 'J1', ?, ?, ?)");
        double test_times[] = {0.0, 60.0, 120.0, 180.0};
        double test_values[] = {0.0, 0.5, 1.2, 0.8};
        for (int i = 0; i < 4; ++i) {
            sqlite3_reset(ins.get());
            sqlite3_clear_bindings(ins.get());
            bind_int(ins.get(), 1, vid);
            bind_double(ins.get(), 2, test_times[i]);
            bind_double(ins.get(), 3, test_values[i]);
            sqlite3_step(ins.get());
        }
    }

    // Read via C API
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    // Count first
    int count = swmm_gpkg_result_ts_count(gpkg, "run_1", "NODE", "J1", "depth");
    EXPECT_EQ(count, 4);

    // Bulk read
    double times[10] = {};
    double values[10] = {};
    int n = swmm_gpkg_read_result_ts(gpkg, "run_1", "NODE", "J1", "depth", times, values, 10);
    EXPECT_EQ(n, 4);
    EXPECT_DOUBLE_EQ(times[0], 0.0);
    EXPECT_DOUBLE_EQ(times[2], 120.0);
    EXPECT_DOUBLE_EQ(values[1], 0.5);
    EXPECT_DOUBLE_EQ(values[3], 0.8);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, ReadSummary) {
    // Insert a summary value via C++ API
    {
        auto db = open_database(db_path_);
        exec(
            db.get(),
            "INSERT OR REPLACE INTO simulations (simulation_id, name, created_at, engine_version, status) "
            "VALUES ('run_1', 'test', '2026-01-01', '6.0.0', 'completed')");
        auto var_stmt = prepare(
            db.get(),
            "SELECT variable_id FROM variables WHERE name = 'max_depth' AND object_type = 'NODE'");
        ASSERT_EQ(sqlite3_step(var_stmt.get()), SQLITE_ROW);
        int vid = column_int(var_stmt.get(), 0);

        auto ins = prepare(db.get(), "INSERT OR REPLACE INTO result_summary "
                                     "(simulation_id, object_type, object_id, variable_id, value) "
                                     "VALUES ('run_1', 'NODE', 'J1', ?, 3.14)");
        bind_int(ins.get(), 1, vid);
        sqlite3_step(ins.get());
    }

    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    double val = 0.0;
    EXPECT_EQ(swmm_gpkg_read_summary(gpkg, "run_1", "NODE", "J1", "max_depth", &val), SWMM_GPKG_OK);
    EXPECT_DOUBLE_EQ(val, 3.14);

    // Non-existent variable
    double val2 = 0.0;
    EXPECT_EQ(swmm_gpkg_read_summary(gpkg, "run_1", "NODE", "J1", "nonexistent", &val2),
              SWMM_GPKG_ERR);

    swmm_gpkg_close(gpkg);
}

TEST_F(GeoPackageCApiTest, QueryHelpers) {
    SWMM_Gpkg gpkg = swmm_gpkg_open(db_path_.c_str());
    ASSERT_NE(gpkg, nullptr);

    int vars = swmm_gpkg_variable_count(gpkg);
    EXPECT_GE(vars, 20);

    int nodes =
        swmm_gpkg_query_int(gpkg, "SELECT count(*) FROM nodes WHERE simulation_id = 'run_1'");
    EXPECT_EQ(nodes, 2);

    swmm_gpkg_close(gpkg);
}

// ============================================================================
// Species variables — quality results reaching the GeoPackage
//
// `populate_default_variables()` carries a FIXED list of hydraulic variables.
// Species names are model-dependent and so cannot live there, and nothing
// registered them: every `lookup_variable(species_name, ...)` in update()
// returned −1 and every species row was dropped on the floor. Not just water
// age — POLLUTANTS TOO. A user reading a .gpkg saw a complete hydraulic
// record and no quality at all, with no error anywhere.
//
// Observation paths (each falsifiable on its own):
//  - SpeciesAreRegisteredAsVariables: the registration itself, per object
//    type, with the age row's units read back (the .out cannot express HOURS;
//    the GeoPackage's free-text units column can, so it must).
//  - SpeciesRowsReachResultTimeseries: the DEFECT gate — a species value put
//    into a snapshot must come back out of result_timeseries. Reads through
//    the join a consumer would use, not through the plugin's own cache.
//  - IgnoreQualityRegistersNoSpecies: the bypass leg.
//  - SpeciesCollidingWithHydraulicVariableFailsPrepare: the trap. `variables`
//    is UNIQUE(name, object_type), so a pollutant named "depth" would resolve
//    to the HYDRAULIC depth variable and write concentrations into its
//    series. The gate asserts the failure AND that the hydraulic row is
//    untouched.
// ============================================================================

namespace {

/// One `variables` row, or `found == false`.
struct SpeciesVarRow {
    bool found = false;
    std::string category;
    std::string units;
};

/**
 * @brief Query variable category/units for a bound species/object-type pair.
 *
 * Owns local connection/statement lifetimes. Helper database/prepare/bind exceptions propagate;
 * sqlite3_step errors are treated like no row and have no separate status. Does not modify
 * model/result tables.
 *
 * @param[in] path Database path opened through the fixture database helper.
 * @param[in] name Variable name bound as SQL parameter 1.
 * @param[in] obj_type Object type bound as SQL parameter 2.
 * @return Owned first matching category/units with found=true, otherwise default found=false.
 */
SpeciesVarRow query_species_variable(const std::string& path, const std::string& name,
                                     const std::string& obj_type) {
    SpeciesVarRow row;
    auto db = open_database(path);
    auto stmt = prepare(db.get(),
                        "SELECT category, units FROM variables WHERE name = ? AND object_type = ?");
    bind_text(stmt.get(), 1, name);
    bind_text(stmt.get(), 2, obj_type);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        row.found = true;
        row.category = column_text(stmt.get(), 0);
        row.units = column_text(stmt.get(), 1);
    }
    return row;
}

/**
 * @brief Count rows labelled QUALITY in the persisted variables table.
 *
 * Owns local connection/statement; database/prepare errors can propagate. Query errors are not
 * separately distinguished from the sentinel; no table mutation occurs.
 *
 * @param[in] path Database path containing the variables table, opened through fixture helpers.
 * @return Count from the first SQL row, or -1 when sqlite3_step does not return a row.
 */
int count_quality_variables(const std::string& path) {
    auto db = open_database(path);
    auto stmt = prepare(db.get(), "SELECT count(*) FROM variables WHERE category = 'QUALITY'");
    return sqlite3_step(stmt.get()) == SQLITE_ROW ? column_int(stmt.get(), 0) : -1;
}

} // namespace

TEST_F(GeoPackageTest, SpeciesAreRegisteredAsVariables) {
    SimulationContext ctx = build_test_context();
    // What SWMMEngine::open() builds: pollutants, then the reserved age row.
    ctx.reported_species_names = {"TSS", "__WATER_AGE__"};

    GeoPackageOutputPlugin plugin;
    ASSERT_EQ(plugin.initialize({db_path_, "run_species"}, nullptr), 0);
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    // 2 species x 3 object types. Asserted as a COUNT first so a partial
    // registration reads as "3 of 6" rather than as a confusing miss below.
    EXPECT_EQ(count_quality_variables(db_path_), 6);

    for (const char* obj : {"NODE", "LINK", "SUBCATCH"}) {
        auto tss = query_species_variable(db_path_, "TSS", obj);
        EXPECT_TRUE(tss.found) << "TSS unregistered for " << obj << " — every " << obj
                               << " TSS row will be dropped";
        EXPECT_EQ(tss.category, "QUALITY");
        EXPECT_EQ(tss.units, "mg/L");

        auto age = query_species_variable(db_path_, "__WATER_AGE__", obj);
        EXPECT_TRUE(age.found) << "water age unregistered for " << obj;
        // The units razor. The binary .out has no HOURS slot in its 3-value
        // concentration enum, which is why the NAME carries the meaning
        // there. Here the column is free text, so hours can simply be said.
        EXPECT_EQ(age.units, "hours") << "the age variable reports '" << age.units
                                      << "' — a consumer would read hours as a concentration";
    }
}

TEST_F(GeoPackageTest, SpeciesRowsReachResultTimeseries) {
    SimulationContext ctx = build_test_context();
    ctx.reported_species_names = {"TSS", "__WATER_AGE__"};

    GeoPackageOutputPlugin plugin;
    ASSERT_EQ(plugin.initialize({db_path_, "run_species"}, nullptr), 0);
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);

    // A snapshot carrying ONLY quality: update()'s hydraulic writes are each
    // size-guarded, so leaving those vectors empty keeps the gate pointed at
    // the species path alone.
    const int nN = ctx.node_names.size();
    ASSERT_GT(nN, 0);
    const std::vector<std::string>& node_ids = ctx.node_names.names();

    SimulationSnapshot snap{};
    snap.sim_time = 60.0;
    snap.node_count = nN;
    snap.pollut_count = 2; // the REPORTED stride
    snap.node_ids = &node_ids;
    snap.pollut_names = &ctx.reported_species_names;
    snap.node_quality.assign(static_cast<std::size_t>(nN) * 2, 0.0);
    snap.node_quality[0] = 42.0; // node 0, TSS
    snap.node_quality[1] = 2.5;  // node 0, age (hours)

    ASSERT_EQ(plugin.update(snap), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    // Read back the way a consumer does: join result_timeseries to variables
    // BY NAME. Before species were registered this query returned no rows.
    auto db = open_database(db_path_);
    auto stmt =
        prepare(db.get(), "SELECT rt.value FROM result_timeseries rt "
                          "JOIN variables v ON v.variable_id = rt.variable_id "
                          "WHERE v.name = ? AND v.object_type = 'NODE' AND rt.object_id = ?");
    bind_text(stmt.get(), 1, std::string("TSS"));
    bind_text(stmt.get(), 2, node_ids[0]);
    ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW)
        << "no TSS row for " << node_ids[0]
        << " — the species timeseries never reached the GeoPackage";
    EXPECT_DOUBLE_EQ(sqlite3_column_double(stmt.get(), 0), 42.0);

    auto stmt2 =
        prepare(db.get(), "SELECT rt.value FROM result_timeseries rt "
                          "JOIN variables v ON v.variable_id = rt.variable_id "
                          "WHERE v.name = ? AND v.object_type = 'NODE' AND rt.object_id = ?");
    bind_text(stmt2.get(), 1, std::string("__WATER_AGE__"));
    bind_text(stmt2.get(), 2, node_ids[0]);
    ASSERT_EQ(sqlite3_step(stmt2.get()), SQLITE_ROW) << "no water-age row";
    EXPECT_DOUBLE_EQ(sqlite3_column_double(stmt2.get(), 0), 2.5);
}

// A species is in the same units in a US and an SI run, so both catalog labels name them. A file
// written before the catalog had units_us gets the US label at its next run.
TEST_F(GeoPackageTest, SpeciesCarryTheirUnitsInBothLabels) {
    SimulationContext ctx = build_test_context();
    ctx.reported_species_names = {"TSS", "__WATER_AGE__"};
    auto run = [&](const char* id) {
        GeoPackageOutputPlugin plugin;
        ASSERT_EQ(plugin.initialize({db_path_, id}, nullptr), 0);
        ASSERT_EQ(plugin.validate(ctx), 0);
        ASSERT_EQ(plugin.prepare(ctx), 0);
        ASSERT_EQ(plugin.finalize(ctx), 0);
    };
    auto labeledInBoth = [&] {
        auto db = open_database(db_path_);
        auto stmt = prepare(db.get(), "SELECT count(*) FROM variables WHERE category = 'QUALITY' "
                                      "AND units_us IS units");
        return sqlite3_step(stmt.get()) == SQLITE_ROW ? column_int(stmt.get(), 0) : -1;
    };

    run("run_species");
    EXPECT_EQ(labeledInBoth(), 6);
    {
        auto db = open_database(db_path_);
        exec(db.get(), "UPDATE variables SET units_us = NULL WHERE category = 'QUALITY'");
    }
    ASSERT_EQ(labeledInBoth(), 0);
    run("run_species_again");
    EXPECT_EQ(labeledInBoth(), 6);
}

TEST_F(GeoPackageTest, IgnoreQualityRegistersNoSpeciesVariables) {
    SimulationContext ctx = build_test_context();
    ctx.reported_species_names = {"TSS", "__WATER_AGE__"};
    ctx.options.ignore_quality = true; // mirrors DefaultOutputPlugin's bypass

    GeoPackageOutputPlugin plugin;
    ASSERT_EQ(plugin.initialize({db_path_, "run_ignore"}, nullptr), 0);
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    EXPECT_EQ(count_quality_variables(db_path_), 0);
}

TEST_F(GeoPackageTest, SpeciesCollidingWithHydraulicVariableFailsPrepare) {
    SimulationContext ctx = build_test_context();
    // "depth" is a built-in NODE/LINK variable. UNIQUE(name, object_type)
    // means an ignored insert would leave lookup_variable("depth", "NODE")
    // pointing at the HYDRAULIC row, and concentrations would be written into
    // the depth series — a corrupted result rather than a missing one.
    ctx.reported_species_names = {"depth"};

    GeoPackageOutputPlugin plugin;
    ASSERT_EQ(plugin.initialize({db_path_, "run_collide"}, nullptr), 0);
    ASSERT_EQ(plugin.validate(ctx), 0);
    EXPECT_EQ(plugin.prepare(ctx), -1)
        << "a species colliding with a built-in variable must not be accepted";
    EXPECT_NE(std::string(plugin.last_error_message()).find("depth"), std::string::npos)
        << "the error must name the colliding species: " << plugin.last_error_message();

    // And the hydraulic variable it collided with must be untouched.
    //
    // Why this refuses rather than skipping the species: measured under a
    // tolerate-the-collision build, a species value of 99999.0 came back out
    // of result_timeseries joined to the variable whose category is STATE —
    // i.e. into the node DEPTH series a consumer reads. The corruption is
    // real, not theoretical. It cannot be asserted here (prepare() fails, so
    // update() never runs), which is exactly why the number is recorded.
    auto depth = query_species_variable(db_path_, "depth", "NODE");
    ASSERT_TRUE(depth.found);
    EXPECT_EQ(depth.category, "STATE")
        << "the built-in depth variable was overwritten by the species";
}

// ===========================================================================
// LINK_OFFSETS=ELEVATION
//
// Engine-level on purpose: the defect lives in resolve_cross_references, which
// the data-level read_from_file tests above never run.
//
// Under ELEVATION the offsets in an .inp are ELEVATIONS, and the resolver
// rewrites each as a depth above its node invert. A GeoPackage stores those
// RESOLVED depths — it is the engine's canonical internal store, which is why
// convert_inputs_to_internal is skipped for it. Running the ELEVATION pass
// again on reopen subtracted the node invert a SECOND time and the negative
// result clamped to zero, so every offset in the model collapsed onto its node
// invert on the first .gpkg round trip.
// ===========================================================================

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_spatial.h>

namespace {

constexpr const char* kGpkgPluginId = "org.hydrocouple.openswmm.plugins.geopackage";

/// The InOffset/OutOffset columns of a [CONDUITS] row in a written .inp.
///
/// Asserted through the FILE rather than through swmm_link_get_offset_*,
/// because those getters hand back the AUTHORED offset — they undo the very
/// normalisation under test, so they report the right answer either way. The
/// file is what a user reopens and what the defect actually destroyed.
struct Offsets {
    double up, dn;
};

/**
 * @brief Read authored conduit inlet/outlet offsets from a saved input file.
 *
 * Recognizes CONDUITS section text, skips blanks/comments and stops matching when another header
 * appears. Missing row records ADD_FAILURE and returns {-1,-1}; extraction status is not checked
 * for a found row. Does not convert units or modify the file.
 *
 * @param[in] inp_path Readable text input path; open failure records a nonfatal expectation.
 * @param[in] link Exact conduit identifier to locate after stripping semicolon comments.
 * @return Parsed up/dn offsets in authored deck units; fields start at -1, so malformed/partial
 *     rows may return one or both sentinel values.
 */
Offsets conduit_offsets(const std::string& inp_path, const std::string& link) {
    std::ifstream in(inp_path);
    EXPECT_TRUE(in.good()) << "cannot read " << inp_path;
    std::string line;
    bool in_conduits = false;
    while (std::getline(in, line)) {
        const std::string t = line.substr(0, line.find(';'));
        std::istringstream ls(t);
        std::string first;
        if (!(ls >> first))
            continue;
        if (first.front() == '[') {
            in_conduits = (t.find("[CONDUITS]") != std::string::npos);
            continue;
        }
        if (!in_conduits || first != link)
            continue;
        std::string n1, n2, len, rough;
        Offsets o{-1.0, -1.0};
        ls >> n1 >> n2 >> len >> rough >> o.up >> o.dn;
        return o;
    }
    ADD_FAILURE() << "no [CONDUITS] row for " << link << " in " << inp_path;
    return {-1.0, -1.0};
}

} // namespace

TEST(GeoPackageElevationOffsets, ElevationOffsetsSurviveAGpkgRoundTrip) {
    const std::string src = "inp_roundtrip/elevation_offsets.inp";
    const std::string gpkg = "inp_roundtrip/_elevation_offsets.gpkg";
    const std::string back = "inp_roundtrip/_elevation_offsets_back.inp";
    std::remove(gpkg.c_str());
    std::remove(back.c_str());

    // .inp -> .gpkg
    SWMM_Engine a = swmm_engine_create();
    ASSERT_NE(a, nullptr);
    ASSERT_EQ(swmm_engine_open(a, src.c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_model_write_with_plugin(a, gpkg.c_str(), kGpkgPluginId), SWMM_OK);
    swmm_engine_close(a);
    swmm_engine_destroy(a);

    // .gpkg -> .inp
    SWMM_Engine b = swmm_engine_create();
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(swmm_engine_open(b, gpkg.c_str(), nullptr, nullptr, kGpkgPluginId), SWMM_OK);
    ASSERT_EQ(swmm_model_write(b, back.c_str()), SWMM_OK);
    swmm_engine_close(b);
    swmm_engine_destroy(b);

    // The fixture authors ELEVATIONS, and the file is written back under an
    // ELEVATION header, so the elevations must come back unchanged. The defect
    // collapsed each one onto its node invert (102.0 -> 100.0, 99.5 -> 98.0).
    const Offsets c1 = conduit_offsets(back, "C1");
    EXPECT_NEAR(c1.up, 102.0, 1e-6) << "upstream offset collapsed onto J1's invert";
    EXPECT_NEAR(c1.dn, 99.5, 1e-6) << "downstream offset collapsed onto J2's invert";

    const Offsets c2 = conduit_offsets(back, "C2");
    EXPECT_NEAR(c2.up, 98.5, 1e-6);
    EXPECT_NEAR(c2.dn, 90.0, 1e-6);
}

// The GUI shows [LABELS], [BACKDROP] and [PROFILES] as map layers and saves its edits back with
// swmm_spatial_set_annotation, so a GeoPackage model must return the same text as the .inp did,
// including an edit made through the API before the save.
TEST(GeoPackageMapAnnotations, LabelsBackdropAndProfilesSurviveAGpkgRoundTrip) {
    const std::string src = "inp_roundtrip/passthrough_sections.inp";
    const std::string gpkg = "inp_roundtrip/_passthrough_sections.gpkg";
    std::remove(gpkg.c_str());
    const auto annotation = [](SWMM_Engine engine, const char* tag) {
        int required = 0;
        EXPECT_EQ(swmm_spatial_get_annotation(engine, tag, nullptr, 0, &required), SWMM_OK);
        std::string text(static_cast<std::size_t>(std::max(required, 1)), '\0');
        EXPECT_EQ(swmm_spatial_get_annotation(engine, tag, text.data(),
                                              static_cast<int>(text.size()), nullptr),
                  SWMM_OK);
        text.resize(std::strlen(text.c_str()));
        return text;
    };
    const char* const tags[] = {"LABELS", "BACKDROP", "PROFILES"};
    std::map<std::string, std::string> before;

    SWMM_Engine a = swmm_engine_create();
    ASSERT_NE(a, nullptr);
    ASSERT_EQ(swmm_engine_open(a, src.c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_spatial_set_annotation(a, "PROFILES", "\"Main line\" C1 C2\n\"Branch\" C2\n"),
              SWMM_OK);
    for (const char* tag : tags) {
        before[tag] = annotation(a, tag);
        EXPECT_FALSE(before[tag].empty()) << tag;
    }
    ASSERT_EQ(swmm_model_write_with_plugin(a, gpkg.c_str(), kGpkgPluginId), SWMM_OK);
    swmm_engine_close(a);
    swmm_engine_destroy(a);

    SWMM_Engine b = swmm_engine_create();
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(swmm_engine_open(b, gpkg.c_str(), nullptr, nullptr, kGpkgPluginId), SWMM_OK);
    for (const char* tag : tags)
        EXPECT_EQ(annotation(b, tag), before[tag]) << tag;
    swmm_engine_close(b);
    swmm_engine_destroy(b);
}

// The writer stores units as 0, 1 or 2. Any other value is ERROR 205 (#96), as an unknown
// [POLLUTANTS] unit is in an input file; the row keeps a valid MG/L placeholder with its
// declaration marked invalid, so the exchange still refuses it, and opening the file fails.
TEST(GeoPackagePollutantBasis, RawUnitCodesOtherThanTheWritersAreRefused) {
    const auto root = fs::path(__FILE__).parent_path().parent_path().parent_path() /
                      "verification/component_species_bases_2026-11-07/geopackage";
    fs::create_directories(root);
    int index = 0;
    for (const auto code : {"0", "1", "2", "junk", "256", "UG/L"}) {
        SCOPED_TRACE(code);
        SimulationContext source;
        source.pollutant_names.add("Dye");
        source.allocate_objects();
        const auto file = (root / (std::to_string(index) + ".gpkg")).string();
        ASSERT_EQ(write_to_file(file, source, "basis"), 0);
        {
            auto db = open_database(file);
            auto query =
                prepare(db.get(), "UPDATE pollutants SET units=? WHERE simulation_id='basis'");
            bind_text(query.get(), 1, code);
            ASSERT_EQ(sqlite3_step(query.get()), SQLITE_DONE);
        }
        SimulationContext loaded;
        ASSERT_EQ(read_from_file(file, loaded, "basis"), 0);
        ASSERT_EQ(loaded.pollutants.unit_declaration_valid.size(), 1u);
        const bool recognized = index < 3;
        EXPECT_EQ(loaded.pollutants.unit_declaration_valid[0], recognized);
        EXPECT_EQ(static_cast<int>(loaded.pollutants.units[0]), recognized ? index : 0);
        const bool refused =
            std::any_of(loaded.errors.begin(), loaded.errors.end(), [&](const std::string& m) {
                return m.find("ERROR 205") != std::string::npos &&
                       m.find(code) != std::string::npos;
            });
        EXPECT_EQ(refused, !recognized);
        SWMM_Engine e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(swmm_engine_open(e, file.c_str(), nullptr, nullptr, kGpkgPluginId) == SWMM_OK,
                  recognized);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        if (!recognized) {
            quality::PassiveStorageExchange book;
            quality::PassiveStorageExchange::Row row;
            row.pollutant = "Dye";
            try {
                book.reserve(loaded, 1, {row});
                FAIL() << "Malformed database units enrolled";
            } catch (const std::exception& error) {
                EXPECT_NE(std::string(error.what()).find("unit declaration"), std::string::npos)
                    << error.what();
            }
        }
        ++index;
    }
}
