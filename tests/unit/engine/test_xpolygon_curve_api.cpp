/**
 * @file test_xpolygon_curve_api.cpp
 * @brief The curve API carries an XPOLYGON boundary's bulges.
 *
 * An XPOLYGON curve is a closed chain of vertices with an arc bulge per segment. The point
 * API knew only (x, y): the bulge column could not be written or read, a plain point left the
 * bulge column short, clearing kept stale bulges, and the ordered-x validation refused a
 * closed chain. These tests pin the vertex calls and the XPOLYGON-aware behavior of the
 * point calls.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_tables.h>

namespace {

constexpr int kStorage = 1;                         // TableType::CURVE_STORAGE
constexpr int kXPolygon = 13;                       // TableType::CURVE_XPOLYGON
constexpr double kQuarterArc = 0.41421356237309503; // tan(pi/8)

class XPolygonCurveApi : public ::testing::Test {
protected:
    SWMM_Engine e = nullptr;
    void SetUp() override {
        e = swmm_engine_new();
        ASSERT_NE(e, nullptr);
    }
    void TearDown() override {
        if (e)
            swmm_engine_destroy(e);
    }
    int addCurve(const char* id, int type) {
        EXPECT_EQ(swmm_curve_add(e, id, type), SWMM_OK);
        return swmm_table_index(e, id);
    }
    /// A unit circle as four quarter arcs.
    void addCircle(int idx) {
        const double x[] = {1, 0, -1, 0}, y[] = {0, 1, 0, -1};
        for (int i = 0; i < 4; ++i)
            ASSERT_EQ(swmm_curve_add_vertex(e, idx, x[i], y[i], kQuarterArc), SWMM_OK) << i;
    }
};

struct Vertex {
    double x = 0, y = 0, bulge = 0;
};

Vertex vertexOf(SWMM_Engine e, int idx, int k) {
    Vertex v;
    EXPECT_EQ(swmm_curve_get_vertex(e, idx, k, &v.x, &v.y, &v.bulge), SWMM_OK) << k;
    return v;
}

} // namespace

TEST_F(XPolygonCurveApi, VerticesCarryTheirBulge) {
    const int idx = addCurve("PCIRC", kXPolygon);
    ASSERT_GE(idx, 0);
    addCircle(idx);
    int n = 0;
    ASSERT_EQ(swmm_table_get_point_count(e, idx, &n), SWMM_OK);
    EXPECT_EQ(n, 4);
    const Vertex v1 = vertexOf(e, idx, 1);
    EXPECT_EQ(v1.x, 0.0);
    EXPECT_EQ(v1.y, 1.0);
    EXPECT_EQ(v1.bulge, kQuarterArc);
    // The point view sees the same vertex.
    double x = -9, y = -9;
    ASSERT_EQ(swmm_table_get_point(e, idx, 3, &x, &y), SWMM_OK);
    EXPECT_EQ(x, 0.0);
    EXPECT_EQ(y, -1.0);
    EXPECT_EQ(swmm_curve_get_vertex(e, idx, 4, &x, &y, nullptr), SWMM_ERR_BADINDEX);
}

TEST_F(XPolygonCurveApi, AddVertexRefusesTheWrongTableAndBadNumbers) {
    const int storage = addCurve("S1", kStorage);
    EXPECT_EQ(swmm_curve_add_vertex(e, storage, 0, 0, 0), SWMM_ERR_BADPARAM);
    const int poly = addCurve("P1", kXPolygon);
    EXPECT_EQ(swmm_curve_add_vertex(e, poly, 0, 0, 1.5), SWMM_ERR_BADPARAM) << "|bulge| > 1";
    EXPECT_EQ(swmm_curve_add_vertex(e, poly, std::numeric_limits<double>::quiet_NaN(), 0, 0),
              SWMM_ERR_BADPARAM);
    int n = -1;
    ASSERT_EQ(swmm_table_get_point_count(e, poly, &n), SWMM_OK);
    EXPECT_EQ(n, 0) << "a refused vertex was kept";
    // A storage curve's points read back with a zero bulge.
    ASSERT_EQ(swmm_table_add_point(e, storage, 1.0, 2.0), SWMM_OK);
    EXPECT_EQ(vertexOf(e, storage, 0).bulge, 0.0);
}

TEST_F(XPolygonCurveApi, SetVerticesReplacesTheChainAndRefusesABadOne) {
    const int idx = addCurve("P", kXPolygon);
    addCircle(idx);
    const double sx[] = {-1, 1, 1, -1}, sy[] = {0, 0, 2, 2};
    ASSERT_EQ(swmm_curve_set_vertices(e, idx, sx, sy, nullptr, 4), SWMM_OK);
    int n = 0;
    ASSERT_EQ(swmm_table_get_point_count(e, idx, &n), SWMM_OK);
    EXPECT_EQ(n, 4);
    for (int k = 0; k < 4; ++k) {
        const Vertex v = vertexOf(e, idx, k);
        EXPECT_EQ(v.x, sx[k]);
        EXPECT_EQ(v.y, sy[k]);
        EXPECT_EQ(v.bulge, 0.0) << "null bulge means straight";
    }
    // A bow tie crosses itself; a bulge beyond 1 sweeps more than pi; two
    // points enclose nothing. Each is refused and the square stays.
    const double bx[] = {0, 2, 0, 2}, by[] = {0, 2, 2, 0};
    EXPECT_EQ(swmm_curve_set_vertices(e, idx, bx, by, nullptr, 4), SWMM_ERR_GEOMETRY);
    const double big[] = {0, 0, 1.5, 0};
    EXPECT_EQ(swmm_curve_set_vertices(e, idx, sx, sy, big, 4), SWMM_ERR_GEOMETRY);
    EXPECT_EQ(swmm_curve_set_vertices(e, idx, sx, sy, nullptr, 2), SWMM_ERR_GEOMETRY);
    EXPECT_EQ(swmm_curve_set_vertices(e, idx, nullptr, sy, nullptr, 4), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_table_get_point_count(e, idx, &n), SWMM_OK);
    EXPECT_EQ(n, 4);
    EXPECT_EQ(vertexOf(e, idx, 2).y, 2.0);
    // Not on a storage curve.
    const int storage = addCurve("S", kStorage);
    EXPECT_EQ(swmm_curve_set_vertices(e, storage, sx, sy, nullptr, 4), SWMM_ERR_BADPARAM);
}

TEST_F(XPolygonCurveApi, PlainPointCallsKeepTheBulgeColumnParallel) {
    const int idx = addCurve("P", kXPolygon);
    addCircle(idx);
    ASSERT_EQ(swmm_table_add_point(e, idx, 0.5, 0.5), SWMM_OK);
    EXPECT_EQ(vertexOf(e, idx, 4).bulge, 0.0) << "a plain point is a straight vertex";

    ASSERT_EQ(swmm_table_clear(e, idx), SWMM_OK);
    int n = -1;
    ASSERT_EQ(swmm_table_get_point_count(e, idx, &n), SWMM_OK);
    EXPECT_EQ(n, 0);
    ASSERT_EQ(swmm_curve_add_vertex(e, idx, 0, 0, 0.25), SWMM_OK);
    EXPECT_EQ(vertexOf(e, idx, 0).bulge, 0.25) << "clear left a stale bulge column";

    // A closed chain is not ordered in x: replace_points accepts one on an
    // XPOLYGON curve and still refuses it on a storage curve.
    const double rx[] = {1, 0, -1, 0}, ry[] = {0, 1, 0, -1};
    ASSERT_EQ(swmm_table_replace_points(e, idx, rx, ry, 4, 0, 0.0, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_table_get_point_count(e, idx, &n), SWMM_OK);
    EXPECT_EQ(n, 4);
    EXPECT_EQ(vertexOf(e, idx, 3).bulge, 0.0);
    const int storage = addCurve("S", kStorage);
    EXPECT_EQ(swmm_table_replace_points(e, storage, rx, ry, 4, 0, 0.0, nullptr), SWMM_ERR_BADPARAM);
}

TEST_F(XPolygonCurveApi, TypeCanBecomeXPolygonAndBack) {
    const int idx = addCurve("S", kStorage);
    for (int k = 0; k < 3; ++k)
        ASSERT_EQ(swmm_table_add_point(e, idx, k, 2.0 * k), SWMM_OK);
    ASSERT_EQ(swmm_table_set_type(e, idx, kXPolygon), SWMM_OK);
    int type = -1;
    ASSERT_EQ(swmm_table_get_type(e, idx, &type), SWMM_OK);
    EXPECT_EQ(type, kXPolygon);
    for (int k = 0; k < 3; ++k)
        EXPECT_EQ(vertexOf(e, idx, k).bulge, 0.0) << k;
    ASSERT_EQ(swmm_curve_add_vertex(e, idx, 5, 5, 0.5), SWMM_OK);
    EXPECT_EQ(vertexOf(e, idx, 3).bulge, 0.5);
    ASSERT_EQ(swmm_table_set_type(e, idx, kStorage), SWMM_OK);
    EXPECT_EQ(vertexOf(e, idx, 3).bulge, 0.0) << "a storage curve has no bulges";
    EXPECT_EQ(swmm_table_set_type(e, idx, kXPolygon + 1), SWMM_ERR_BADPARAM);
}
