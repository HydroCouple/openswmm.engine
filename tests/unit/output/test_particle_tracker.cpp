// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      test_particle_tracker.cpp
 * @brief     Analytic checks of the headless particle tracker (no HDF5): RT0 advection, walls,
 *            outflow edges, frame blending, pure diffusion statistics and the sidecar JSON forms.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ParticleTraceFile.hpp"
#include "ParticleTracker.hpp"
#include <cmath>
#include <functional>
#include <gtest/gtest.h>

using namespace openswmm::ptrack;

namespace {

struct Grid {
    TracerMesh mesh;
    std::vector<std::array<int, 4>> cells;
    double width = 0, height = 0;
};

/** @brief nx x ny unit cells, CCW quads or two CCW triangles each; display fan on (v0,v1,v3),
 * (v1,v2,v3), the split QuadVfr picks for a flat quad. */
Grid makeGrid(int nx, int ny, double dx = 1, double dy = 1, bool triangleCells = false) {
    Grid g;
    g.width = nx * dx;
    g.height = ny * dy;
    std::vector<double> vx, vy;
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            vx.push_back(i * dx);
            vy.push_back(j * dy);
        }
    std::vector<std::array<int, 3>> triangles;
    std::vector<int> faceMap;
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int v0 = i + j * (nx + 1), v1 = v0 + 1, v2 = v1 + nx + 1, v3 = v0 + nx + 1;
            if (triangleCells) {
                g.cells.push_back({v0, v1, v2, -1});
                triangles.push_back({v0, v1, v2});
                faceMap.push_back(int(g.cells.size()) - 1);
                g.cells.push_back({v0, v2, v3, -1});
                triangles.push_back({v0, v2, v3});
                faceMap.push_back(int(g.cells.size()) - 1);
            } else {
                g.cells.push_back({v0, v1, v2, v3});
                triangles.push_back({v0, v1, v3});
                faceMap.push_back(int(g.cells.size()) - 1);
                triangles.push_back({v1, v2, v3});
                faceMap.push_back(int(g.cells.size()) - 1);
            }
        }
    std::string error;
    const bool ok = TracerMesh::build(vx, vy, g.cells, triangles, faceMap, g.mesh, &error);
    EXPECT_TRUE(ok) << error;
    return g;
}

using Velocity = std::function<Point(Point)>;
using Depth = std::function<double(Point)>;

/** @brief Midpoint-rule outward edge fluxes of @p u; boundary edges closed unless open. */
TracerFrame analyticFrame(const Grid& g, double time, const Velocity& u, const Depth& depth,
                          bool openBoundary = false) {
    TracerFrame f;
    f.time = time;
    const int nc = int(g.cells.size());
    f.depth.assign(size_t(nc), 0.f);
    f.edgeFlux.assign(size_t(nc) * TracerMesh::kEdgeStride, 0.f);
    for (int c = 0; c < nc; ++c) {
        const auto& cell = g.cells[size_t(c)];
        const int nv = cell[3] < 0 ? 3 : 4;
        Point centroid;
        for (int k = 0; k < nv; ++k)
            centroid += g.mesh.vertices[size_t(cell[size_t(k)])];
        centroid = centroid / nv;
        const double h = depth(centroid);
        f.depth[size_t(c)] = float(h);
        for (int e = 0; e < nv; ++e) {
            const Point a = g.mesh.vertices[size_t(cell[size_t((e + 1) % nv)])];
            const Point b = g.mesh.vertices[size_t(cell[size_t((e + 2) % nv)])];
            const Point mid = (a + b) / 2;
            const bool boundary = mid.x <= 1e-9 || mid.y <= 1e-9 || mid.x >= g.width - 1e-9 ||
                                  mid.y >= g.height - 1e-9;
            if (boundary && !openBoundary)
                continue;
            const Point d = b - a;
            const Point n{d.y, -d.x}; // outward for CCW, length |d|
            f.edgeFlux[size_t(c) * TracerMesh::kEdgeStride + size_t(e)] = float(dot(u(mid), n) * h);
        }
    }
    return f;
}

const Depth unitDepth = [](Point) { return 1.; };

TracerField fieldOf(const Grid& g, const TracerFrame& a, const TracerFrame& b, double t,
                    const DispersionModel& dispersion = {}) {
    TracerField field;
    field.set(g.mesh, a, b, t, .001, dispersion);
    return field;
}

} // namespace

TEST(ParticleTracker, UniformFlowIsExact) {
    for (bool triangleCells : {false, true}) {
        const Grid g = makeGrid(20, 10, 1, 1, triangleCells);
        const Point u{.5, .25};
        const auto frame = analyticFrame(g, 0, [&](Point) { return u; }, unitDepth);
        const TracerField field = fieldOf(g, frame, frame, 0);
        const Point start{1.3, 2.7};
        const int tri = g.mesh.locate(start);
        ASSERT_GE(tri, 0);
        EXPECT_EQ(g.mesh.triangleCell[size_t(tri)],
                  triangleCells ? 2 * (2 * 20 + 1) + 1 : 2 * 20 + 1);
        const TracerWalk walk = advect(g.mesh, field, tri, start, 4);
        EXPECT_EQ(walk.fate, TracerFate::Moving);
        const Point expected = start + u * 4;
        EXPECT_NEAR(walk.position.x, expected.x, 1e-6 * norm(expected));
        EXPECT_NEAR(walk.position.y, expected.y, 1e-6 * norm(expected));
        EXPECT_EQ(walk.triangle, g.mesh.locate(expected));
    }
}

TEST(ParticleTracker, FieldBlendsFrames) {
    const Grid g = makeGrid(4, 4);
    const auto a = analyticFrame(g, 0, [](Point) { return Point{1, 0}; }, unitDepth, true);
    const auto b = analyticFrame(g, 10, [](Point) { return Point{3, 0}; }, unitDepth, true);
    const TracerField field = fieldOf(g, a, b, 5);
    const Point p{1.5, 1.5};
    const int tri = g.mesh.locate(p);
    ASSERT_GE(tri, 0);
    const Point v = field.velocity(tri, g.mesh.weights(tri, p));
    EXPECT_NEAR(v.x, 2, 1e-9);
    EXPECT_NEAR(v.y, 0, 1e-9);
}

TEST(ParticleTracker, OutflowBoundaryExits) {
    const Grid g = makeGrid(10, 4);
    const auto frame = analyticFrame(g, 0, [](Point) { return Point{1, 0}; }, unitDepth, true);
    const TracerField field = fieldOf(g, frame, frame, 0);
    const Point start{8.5, 2.5};
    const int tri = g.mesh.locate(start);
    const TracerWalk walk = advect(g.mesh, field, tri, start, 4);
    ASSERT_EQ(walk.fate, TracerFate::ExitedBoundary);
    ASSERT_GE(walk.exitTriangle, 0);
    EXPECT_EQ(g.mesh.neighbors[size_t(walk.exitTriangle)][size_t(walk.exitEdge)], -1);
    EXPECT_GT(field.edgeFlux(walk.exitTriangle, walk.exitEdge), 0);
    EXPECT_NEAR(walk.position.x, 10, 1e-9);
}

TEST(ParticleTracker, DryCellReflects) {
    const Grid g = makeGrid(10, 4);
    const auto frame = analyticFrame(
        g, 0, [](Point) { return Point{1, 0}; }, [](Point p) { return p.x < 5 ? 1. : 0.; });
    const TracerField field = fieldOf(g, frame, frame, 0);
    const Point start{3.5, 2.5};
    const int tri = g.mesh.locate(start);
    const TracerWalk walk = advect(g.mesh, field, tri, start, 4);
    EXPECT_NE(walk.fate, TracerFate::ExitedBoundary);
    EXPECT_LE(walk.position.x, 5 + 1e-9);
    EXPECT_GE(walk.triangle, 0);
}

TEST(ParticleTracker, ClosedBasinKeepsEveryParticle) {
    const Grid g = makeGrid(16, 16);
    const auto frame = analyticFrame(
        g, 0, [](Point p) { return Point{-(p.y - 8) * .1, (p.x - 8) * .1}; }, unitDepth);
    const TracerField field = fieldOf(g, frame, frame, 0);
    int moving = 0;
    for (int j = 0; j < 20; ++j)
        for (int i = 0; i < 20; ++i) {
            Point p{.5 + i * 15. / 19, .5 + j * 15. / 19};
            int tri = g.mesh.locate(p);
            ASSERT_GE(tri, 0);
            TracerWalk walk;
            for (int step = 0; step < 25 && tri >= 0; ++step) {
                walk = advect(g.mesh, field, tri, p, 4);
                ASSERT_NE(walk.fate, TracerFate::ExitedBoundary);
                tri = walk.triangle;
                p = walk.position;
                if (walk.fate != TracerFate::Moving)
                    break;
            }
            ASSERT_GE(tri, 0);
            EXPECT_GE(p.x, -1e-9);
            EXPECT_LE(p.x, 16 + 1e-9);
            EXPECT_GE(p.y, -1e-9);
            EXPECT_LE(p.y, 16 + 1e-9);
            if (walk.fate == TracerFate::Moving)
                ++moving;
        }
    EXPECT_GT(moving, 300);
}

TEST(ParticleTracker, PureDiffusionVariance) {
    const Grid g = makeGrid(60, 60);
    const auto frame = analyticFrame(g, 0, [](Point) { return Point{}; }, unitDepth);
    DispersionModel dispersion;
    dispersion.longitudinal = dispersion.transverse = .01;
    const TracerField field = fieldOf(g, frame, frame, 0, dispersion);
    const Point start{30, 30};
    const int tri = g.mesh.locate(start);
    ASSERT_GE(tri, 0);
    const int n = 20000;
    const double T = 100;
    double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
    for (int k = 0; k < n; ++k) {
        TracerRng rng{7, uint64_t(k), 0};
        const TracerWalk walk = transport(g.mesh, field, tri, start, T, rng);
        ASSERT_EQ(walk.fate, TracerFate::Moving);
        const Point d = walk.position - start;
        sx += d.x;
        sy += d.y;
        sxx += d.x * d.x;
        syy += d.y * d.y;
        sxy += d.x * d.y;
    }
    const double mx = sx / n, my = sy / n;
    const double varx = sxx / n - mx * mx, vary = syy / n - my * my, cov = sxy / n - mx * my;
    const double expected = 2 * .01 * T;
    EXPECT_NEAR(varx, expected, .04 * expected);
    EXPECT_NEAR(vary, expected, .04 * expected);
    EXPECT_LT(std::fabs(cov), .03 * expected);
    EXPECT_LT(std::fabs(mx), .05);
    EXPECT_LT(std::fabs(my), .05);
}

TEST(ParticleTracker, RngIsCounterBased) {
    TracerRng a{3, 9, 0}, b{3, 9, 0};
    const double u1 = a.uniform(), u2 = a.uniform();
    EXPECT_EQ(b.uniform(), u1);
    EXPECT_EQ(b.uniform(), u2);
    EXPECT_NE(u1, u2);
    TracerRng c{3, 10, 0};
    EXPECT_NE(c.uniform(), u1);
    EXPECT_GT(u1, 0);
    EXPECT_LT(u1, 1);
}

TEST(ParticleTracker, RunReleasesAndExits) {
    const Grid g = makeGrid(20, 10);
    std::vector<TracerFrame> frames;
    std::vector<double> times;
    for (int k = 0; k <= 10; ++k) {
        times.push_back(k * 4.);
        frames.push_back(
            analyticFrame(g, k * 4., [](Point) { return Point{.5, 0}; }, unitDepth, true));
    }
    TracerSettings settings;
    ReleaseSchedule schedule;
    schedule.mass = 2;
    schedule.particleCount = 100;
    ReleaseSource source;
    source.kind = ReleaseSource::Kind::Point;
    source.points[0] = {1.5, 5.5};
    source.sourceId = 7;
    ArrivalTarget target;
    target.name = "column 15";
    for (int j = 0; j < 10; ++j)
        target.cells.push_back(15 + j * 20);
    TracerRun run(g.mesh, times, settings, schedule, {source}, {target});
    int outputs = 0;
    double firstActive = 0, lastActive = 0;
    const TracerRunResult result = run.run(
        [&](int index, TracerFrame& frame) {
            frame = frames[size_t(index)];
            return true;
        },
        [&](const TracerOutputFrame& frame) {
            // Frame 0 is published before the first release (as the GUI did); after one
            // 4 s step the pulse sits at x = 3.5 in cell 103.
            if (outputs == 0)
                EXPECT_NEAR(frame.balance[ActiveMass], 0, 1e-9);
            if (outputs == 1) {
                firstActive = frame.balance[ActiveMass];
                EXPECT_NEAR(frame.concentration[103], 2, 1e-9);
            }
            lastActive = frame.balance[ActiveMass];
            ++outputs;
        });
    EXPECT_TRUE(result.error.empty()) << result.error;
    EXPECT_FALSE(result.cancelled);
    EXPECT_EQ(outputs, 11);
    EXPECT_EQ(result.outputFrames, 11);
    EXPECT_EQ(result.unplaced, 0);
    EXPECT_NEAR(result.balance[Released], 2, 1e-9);
    EXPECT_NEAR(firstActive, 2, 1e-9);
    EXPECT_NEAR(lastActive, 0, 1e-9);
    EXPECT_NEAR(result.balance[ExitedBoundaryMass], 2, 1e-9);
    ASSERT_EQ(result.released.size(), 1u);
    EXPECT_EQ(result.released.at(7).first, 100);
    EXPECT_NEAR(result.released.at(7).second, 2, 1e-9);
    double exited = 0;
    for (const auto& [key, mass] : result.boundaryExits) {
        EXPECT_EQ(g.mesh.neighbors[size_t(key.first)][size_t(key.second)], -1);
        exited += mass;
    }
    EXPECT_NEAR(exited, 2, 1e-9);
    ASSERT_EQ(result.firstArrival.size(), 1u);
    ASSERT_EQ(result.firstArrival[0].size(), 100u);
    for (float t : result.firstArrival[0]) {
        EXPECT_TRUE(std::isfinite(t));
        EXPECT_GE(t, 24);
        EXPECT_LE(t, 32);
    }
}

TEST(ParticleTracker, CrossingAndLeavingInOneStepStillArrives) {
    // One 40 s step: the pulse released at x = 1.5 enters column 15 at t = 27 s and leaves
    // through the east boundary at t = 37 s, so no end-of-step check ever finds it there. The
    // cells crossed on the way out still count, timed to the end of the step they fell in.
    const Grid g = makeGrid(20, 10);
    const std::vector<double> times{0, 40};
    std::vector<TracerFrame> frames;
    for (double t : times)
        frames.push_back(analyticFrame(g, t, [](Point) { return Point{.5, 0}; }, unitDepth, true));
    ReleaseSchedule schedule;
    schedule.mass = 2;
    schedule.particleCount = 20;
    ReleaseSource source;
    source.kind = ReleaseSource::Kind::Point;
    source.points[0] = {1.5, 5.5};
    ArrivalTarget target;
    target.name = "column 15";
    for (int j = 0; j < 10; ++j)
        target.cells.push_back(15 + j * 20);
    for (double maxStep : {0., 1.}) {
        TracerSettings settings;
        settings.maxStep = maxStep;
        TracerRun run(g.mesh, times, settings, schedule, {source}, {target});
        const TracerRunResult result = run.run(
            [&](int index, TracerFrame& frame) {
                frame = frames[size_t(index)];
                return true;
            },
            [](const TracerOutputFrame&) {});
        ASSERT_TRUE(result.error.empty()) << result.error;
        EXPECT_NEAR(result.balance[ExitedBoundaryMass], 2, 1e-9);
        ASSERT_EQ(result.firstArrival.size(), 1u);
        ASSERT_EQ(result.firstArrival[0].size(), 20u);
        for (size_t i = 0; i < 20; ++i) {
            const float t = result.firstArrival[0][i];
            ASSERT_TRUE(std::isfinite(t)) << "max step " << maxStep;
            if (maxStep == 0)
                EXPECT_FLOAT_EQ(t, 40);
            else {
                EXPECT_GE(t, 27);
                EXPECT_LE(t, 29);
            }
            EXPECT_NEAR(result.arrivalMass[0][i], .1, 1e-6);
        }
    }
}

TEST(ParticleTraceJson, SettingsRoundTrip) {
    TracerSettings s;
    s.dispersion.source = DispersionSource::Fischer;
    s.dispersion.fischerWidth = 12.5;
    s.decayRate = 1e-4;
    s.decayWhileStranded = false;
    s.seed = 18446744073709551615ull;
    s.outputStride = 3;
    const std::string text = toJson(s).dump();
    std::string error;
    const Json parsed = Json::parse(text, &error);
    ASSERT_TRUE(parsed.isObject()) << error;
    const TracerSettings back = settingsFromJson(parsed);
    EXPECT_EQ(back.dispersion.source, DispersionSource::Fischer);
    EXPECT_DOUBLE_EQ(back.dispersion.fischerWidth, 12.5);
    EXPECT_DOUBLE_EQ(back.decayRate, 1e-4);
    EXPECT_FALSE(back.decayWhileStranded);
    EXPECT_EQ(back.seed, 18446744073709551615ull);
    EXPECT_EQ(back.outputStride, 3);
    EXPECT_NE(text.find("\"source\":\"fischer\""), std::string::npos);
    EXPECT_NE(text.find("\"seed\":\"18446744073709551615\""), std::string::npos);
}

TEST(ParticleTraceJson, SourcesAndEscapes) {
    ReleaseSource polygon;
    polygon.kind = ReleaseSource::Kind::Polygon;
    polygon.ring = {{0, 0}, {4, 0}, {4, 3}, {0, 3}};
    polygon.sourceId = 3;
    polygon.weight = .5;
    const ReleaseSource back = sourceFromJson(Json::parse(toJson(polygon).dump()));
    EXPECT_EQ(back.kind, ReleaseSource::Kind::Polygon);
    ASSERT_EQ(back.ring.size(), 4u);
    EXPECT_DOUBLE_EQ(back.ring[2].x, 4);
    EXPECT_DOUBLE_EQ(back.ring[2].y, 3);
    EXPECT_EQ(back.sourceId, 3);
    EXPECT_DOUBLE_EQ(back.weight, .5);

    ArrivalTarget target;
    target.name = "quote \" slash \\ tab \t unicode \xC3\xA9";
    target.cells = {1, 2, 3};
    const ArrivalTarget t = targetFromJson(Json::parse(toJson(target).dump()));
    EXPECT_EQ(t.name, target.name);
    EXPECT_EQ(t.cells, target.cells);

    std::string error;
    EXPECT_TRUE(Json::parse("{\"a\":[1,2,", &error).isNull());
    EXPECT_FALSE(error.empty());
    const Json u = Json::parse("{\"s\":\"\\u00e9\\ud83d\\ude00\"}");
    EXPECT_EQ(u.string("s", ""), "\xC3\xA9\xF0\x9F\x98\x80");
}
