// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTracker.cpp
 * @brief     Headless particle tracking on saved 2D results: mesh, hydraulic field,
 *            cell walk, random-walk dispersion, release schedule, fates and tallies.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ParticleTracker.hpp"
#include "../core/Constants.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace openswmm::ptrack {
namespace {
constexpr double kGravity = constants::GRAVITY_SI;
constexpr double kStillSpeed = 1e-6; ///< below this the tensor is isotropic

uint64_t mix(uint64_t z) {
    z += 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

std::string format(const char* text, long a, long b = 0, long c = 0) {
    std::string out;
    for (const char* p = text; *p; ++p) {
        if (*p == '%' && (p[1] == '1' || p[1] == '2' || p[1] == '3')) {
            out += std::to_string(p[1] == '1' ? a : p[1] == '2' ? b : c);
            ++p;
        } else {
            out += *p;
        }
    }
    return out;
}
} // namespace

const char* const kBalanceTermNames[BalanceTermCount] = {
    "released", "active", "stranded", "exited_boundary", "exited_1d", "decayed", "expired"};

double norm(Point a) { return std::hypot(a.x, a.y); }

double TracerTensor::largestEigenvalue() const {
    const double mean = (xx + yy) * .5, half = (xx - yy) * .5;
    return mean + std::sqrt(half * half + xy * xy);
}

// ---------------------------------------------------------------------------

void PointGrid::rebuild(const std::vector<std::array<double, 4>>& boxes) {
    *this = PointGrid{};
    if (boxes.empty())
        return;
    double minx = std::numeric_limits<double>::infinity(), miny = minx, maxx = -minx, maxy = -minx;
    std::vector<double> diagonals;
    diagonals.reserve(boxes.size());
    for (const auto& b : boxes) {
        if (!std::isfinite(b[0]) || !std::isfinite(b[1]) || !std::isfinite(b[2]) ||
            !std::isfinite(b[3]))
            continue;
        minx = std::min(minx, b[0]);
        miny = std::min(miny, b[1]);
        maxx = std::max(maxx, b[2]);
        maxy = std::max(maxy, b[3]);
        const double d = std::hypot(b[2] - b[0], b[3] - b[1]);
        if (d > 0)
            diagonals.push_back(d);
    }
    if (diagonals.empty() || !(maxx >= minx) || !(maxy >= miny))
        return;
    std::nth_element(diagonals.begin(), diagonals.begin() + diagonals.size() / 2, diagonals.end());
    const double side = std::max(2. * diagonals[diagonals.size() / 2], 1e-6);
    const double width = std::max(maxx - minx, side), height = std::max(maxy - miny, side);
    // Keep the table small for very fine meshes: at most ~4M cells.
    double cellSide = side;
    while ((width / cellSide) * (height / cellSide) > 4e6)
        cellSide *= 2;
    cols = std::max(1, int(std::ceil(width / cellSide)));
    rows = std::max(1, int(std::ceil(height / cellSide)));
    x0 = minx;
    y0 = miny;
    cellW = width / cols;
    cellH = height / rows;
    const auto cellOf = [&](double x, double y, int& cx, int& cy) {
        cx = std::clamp(int(std::floor((x - x0) / cellW)), 0, cols - 1);
        cy = std::clamp(int(std::floor((y - y0) / cellH)), 0, rows - 1);
    };
    std::vector<int> counts(size_t(cols) * rows + 1, 0);
    for (const auto& b : boxes) {
        if (!std::isfinite(b[0]) || !std::isfinite(b[1]) || !std::isfinite(b[2]) ||
            !std::isfinite(b[3]))
            continue;
        int ax, ay, bx, by;
        cellOf(b[0], b[1], ax, ay);
        cellOf(b[2], b[3], bx, by);
        for (int cy = ay; cy <= by; ++cy)
            for (int cx = ax; cx <= bx; ++cx)
                ++counts[size_t(cy) * cols + cx + 1];
    }
    offsets.assign(counts.size(), 0);
    for (size_t k = 1; k < counts.size(); ++k)
        offsets[k] = offsets[k - 1] + counts[k];
    indices.resize(size_t(offsets.back()));
    std::vector<int> fill(offsets.begin(), offsets.end() - 1);
    for (size_t t = 0; t < boxes.size(); ++t) {
        const auto& b = boxes[t];
        if (!std::isfinite(b[0]) || !std::isfinite(b[1]) || !std::isfinite(b[2]) ||
            !std::isfinite(b[3]))
            continue;
        int ax, ay, bx, by;
        cellOf(b[0], b[1], ax, ay);
        cellOf(b[2], b[3], bx, by);
        for (int cy = ay; cy <= by; ++cy)
            for (int cx = ax; cx <= bx; ++cx)
                indices[size_t(fill[size_t(cy) * cols + cx]++)] = int(t);
    }
}

void PointGrid::candidates(double x, double y, const int*& begin, const int*& end) const {
    begin = end = nullptr;
    if (offsets.empty() || !std::isfinite(x) || !std::isfinite(y))
        return;
    const int cx = std::clamp(int(std::floor((x - x0) / cellW)), 0, cols - 1);
    const int cy = std::clamp(int(std::floor((y - y0) / cellH)), 0, rows - 1);
    const size_t k = size_t(cy) * cols + cx;
    begin = indices.data() + offsets[k];
    end = indices.data() + offsets[k + 1];
}

// ---------------------------------------------------------------------------

bool TracerMesh::build(const std::vector<double>& vx, const std::vector<double>& vy,
                       const std::vector<std::array<int, 4>>& cells,
                       const std::vector<std::array<int, 3>>& triangles,
                       const std::vector<int>& faceMap, TracerMesh& out, std::string* error) {
    const auto fail = [&](const std::string& why) {
        if (error)
            *error = why;
        return false;
    };
    if (vx.size() != vy.size())
        return fail("vertex coordinate arrays differ in length");
    if (triangles.size() != faceMap.size())
        return fail("display triangle count differs from its cell map");
    const int nv = int(vx.size()), nc = int(cells.size()), nt = int(triangles.size());
    out = TracerMesh{};
    out.cellCount = nc;
    out.vertices.resize(size_t(nv));
    for (int v = 0; v < nv; ++v)
        out.vertices[size_t(v)] = {vx[size_t(v)], vy[size_t(v)]};
    out.triangles = triangles;
    out.triangleCell = faceMap;
    out.edgeSlot.assign(size_t(nt), {-1, -1, -1});
    out.triangleArea.resize(size_t(nt));
    out.minAltitude.resize(size_t(nt));
    out.cellArea.assign(size_t(nc), 0);
    std::vector<int> incidence(size_t(nv), 0);
    std::vector<std::array<double, 4>> boxes;
    boxes.reserve(size_t(nt));
    for (int t = 0; t < nt; ++t) {
        const auto& tri = triangles[size_t(t)];
        for (int k : tri)
            if (k < 0 || k >= nv)
                return fail(format("display triangle %1 names vertex %2", t, k));
        const Point a = out.vertices[size_t(tri[0])], b = out.vertices[size_t(tri[1])],
                    c = out.vertices[size_t(tri[2])];
        const double area2 = cross(b - a, c - a);
        if (!std::isfinite(area2) || std::abs(area2) < 1e-20)
            return fail(format("display triangle %1 is degenerate", t));
        // Edge e is opposite corner e. Keep the file's corner order; a negative area only
        // flips the sign of the barycentric determinant, which weights() divides out.
        out.triangleArea[size_t(t)] = std::abs(area2) * .5;
        const double longest = std::max({norm(b - a), norm(c - b), norm(a - c)});
        out.minAltitude[size_t(t)] = std::abs(area2) / longest;
        const int cell = faceMap[size_t(t)];
        if (cell < 0 || cell >= nc)
            return fail(format("display triangle %1 maps to cell %2", t, cell));
        out.cellArea[size_t(cell)] += out.triangleArea[size_t(t)];
        const auto& native = cells[size_t(cell)];
        const int count = native[3] < 0 ? 3 : 4;
        for (int e = 0; e < 3; ++e) {
            const int p = tri[(e + 1) % 3], q = tri[(e + 2) % 3];
            for (int k = 0; k < count; ++k) {
                const int x = native[(k + 1) % count], y = native[(k + 2) % count];
                if ((x == p && y == q) || (x == q && y == p))
                    out.edgeSlot[size_t(t)][size_t(e)] = cell * kEdgeStride + k;
            }
            if (out.edgeSlot[size_t(t)][size_t(e)] < 0 && count == 3)
                return fail(
                    format("display triangle %1 edge %2 is not an edge of cell %3", t, e, cell));
        }
        for (int k : tri)
            ++incidence[size_t(k)];
        boxes.push_back({std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}),
                         std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y})});
    }
    out.vertexTriangleOffset.assign(size_t(nv) + 1, 0);
    for (int v = 0; v < nv; ++v)
        out.vertexTriangleOffset[size_t(v) + 1] =
            out.vertexTriangleOffset[size_t(v)] + incidence[size_t(v)];
    out.vertexTriangleIndex.resize(size_t(out.vertexTriangleOffset.back()));
    std::fill(incidence.begin(), incidence.end(), 0);
    for (int t = 0; t < nt; ++t)
        for (int k : triangles[size_t(t)])
            out.vertexTriangleIndex[size_t(out.vertexTriangleOffset[size_t(k)] +
                                           incidence[size_t(k)]++)] = t;
    out.grid.rebuild(boxes);
    // Opposite-corner adjacency by sorting undirected edges. Only edges with exactly two
    // incidents and distinct endpoints connect; boundary, self and nonmanifold edges keep -1.
    struct Edge {
        int lo, hi, side;
    };
    std::vector<Edge> edges;
    edges.reserve(size_t(nt) * 3);
    for (int t = 0; t < nt; ++t)
        for (int e = 0; e < 3; ++e) {
            const int a = triangles[size_t(t)][(e + 1) % 3], b = triangles[size_t(t)][(e + 2) % 3];
            edges.push_back({std::min(a, b), std::max(a, b), t * 3 + e});
        }
    std::sort(edges.begin(), edges.end(),
              [](const Edge& a, const Edge& b) { return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi); });
    out.neighbors.assign(size_t(nt), {-1, -1, -1});
    for (size_t i = 0; i < edges.size();) {
        size_t end = i + 1;
        while (end < edges.size() && edges[end].lo == edges[i].lo && edges[end].hi == edges[i].hi)
            ++end;
        if (end == i + 2 && edges[i].lo != edges[i].hi) {
            const int a = edges[i].side, b = edges[i + 1].side;
            out.neighbors[size_t(a / 3)][size_t(a % 3)] = b / 3;
            out.neighbors[size_t(b / 3)][size_t(b % 3)] = a / 3;
        }
        i = end;
    }
    return true;
}

std::array<double, 3> TracerMesh::weights(int tri, Point p) const {
    const auto& ids = triangles[size_t(tri)];
    const Point a = vertices[size_t(ids[0])];
    const Point ab = vertices[size_t(ids[1])] - a, ac = vertices[size_t(ids[2])] - a;
    const double det = cross(ab, ac);
    const double v = cross(p - a, ac) / det, w = cross(ab, p - a) / det;
    return {1 - v - w, v, w};
}

std::array<Point, 3> TracerMesh::weightGradients(int tri) const {
    const auto& ids = triangles[size_t(tri)];
    const Point a = vertices[size_t(ids[0])];
    const Point ab = vertices[size_t(ids[1])] - a, ac = vertices[size_t(ids[2])] - a;
    const double det = cross(ab, ac);
    const Point g1{ac.y / det, -ac.x / det}, g2{-ab.y / det, ab.x / det};
    return {-g1 - g2, g1, g2};
}

int TracerMesh::locate(Point p) const {
    const int *begin = nullptr, *end = nullptr;
    grid.candidates(p.x, p.y, begin, end);
    for (; begin != end; ++begin) {
        const auto w = weights(*begin, p);
        if (*std::min_element(w.begin(), w.end()) >= -1e-12)
            return *begin;
    }
    return -1;
}

std::array<double, 4> TracerMesh::extent() const {
    if (vertices.empty())
        return {0, 0, 0, 0};
    std::array<double, 4> e{vertices[0].x, vertices[0].y, vertices[0].x, vertices[0].y};
    for (const auto& v : vertices) {
        e[0] = std::min(e[0], v.x);
        e[1] = std::min(e[1], v.y);
        e[2] = std::max(e[2], v.x);
        e[3] = std::max(e[3], v.y);
    }
    return e;
}

// ---------------------------------------------------------------------------

void TracerField::set(const TracerMesh& mesh, const TracerFrame& a, const TracerFrame& b, double t,
                      double dryDepth, const DispersionModel& dispersion) {
    mesh_ = &mesh;
    dryDepth_ = dryDepth;
    const int nt = mesh.triangleCount(), nc = mesh.cellCount;
    const double span = b.time - a.time;
    const double theta = span > 0 ? std::clamp((t - a.time) / span, 0., 1.) : 0.;
    const bool haveB = b.depth.size() == a.depth.size() && b.edgeFlux.size() == a.edgeFlux.size();
    const auto blend = [&](const std::vector<float>& x, const std::vector<float>& y, size_t i) {
        if (i >= x.size()) // optional dataset absent from the file
            return 0.;
        const double u = double(x[i]);
        if (!haveB || y.size() != x.size())
            return std::isfinite(u) ? u : 0.;
        const double v = u + theta * (double(y[i]) - u);
        return std::isfinite(v) ? v : 0.;
    };
    flux_.resize(size_t(nt));
    cellDepth_.resize(size_t(nt));
    coupling_.resize(size_t(nt));
    wet_.resize(size_t(nt));
    // Cell-mean discharge for the tensor's flow direction: area-weighted RT0 centroid
    // discharge of the cell's display triangles.
    std::vector<Point> cellDischarge(static_cast<size_t>(nc));
    const auto& verts = mesh.vertices;
    for (int tri = 0; tri < nt; ++tri) {
        const int cell = mesh.triangleCell[size_t(tri)];
        const double h = blend(a.depth, b.depth, size_t(cell));
        cellDepth_[size_t(tri)] = h;
        wet_[size_t(tri)] = h > dryDepth;
        coupling_[size_t(tri)] = blend(a.couplingFlux, b.couplingFlux, size_t(cell));
        double external = 0, total = 0;
        int diagonal = -1;
        for (int k = 0; k < TracerMesh::kEdgeStride; ++k)
            total += blend(a.edgeFlux, b.edgeFlux, size_t(cell * TracerMesh::kEdgeStride + k));
        for (int e = 0; e < 3; ++e) {
            const int slot = mesh.edgeSlot[size_t(tri)][size_t(e)];
            if (slot < 0) {
                diagonal = e;
                continue;
            }
            flux_[size_t(tri)][size_t(e)] = blend(a.edgeFlux, b.edgeFlux, size_t(slot));
            external += flux_[size_t(tri)][size_t(e)];
        }
        if (diagonal >= 0) {
            // The diagonal closes this sub-triangle: it carries the cell's net outflow in
            // proportion to area, less what leaves through the sub-triangle's own external
            // edges. The twin gets the negative.
            const double fraction = mesh.triangleArea[size_t(tri)] / mesh.cellArea[size_t(cell)];
            flux_[size_t(tri)][size_t(diagonal)] = total * fraction - external;
        }
        if (!wet_[size_t(tri)]) {
            flux_[size_t(tri)] = {0, 0, 0};
            continue;
        }
        const auto& ids = mesh.triangles[size_t(tri)];
        const Point centroid =
            (verts[size_t(ids[0])] + verts[size_t(ids[1])] + verts[size_t(ids[2])]) / 3.;
        Point q;
        for (int e = 0; e < 3; ++e)
            q += (centroid - verts[size_t(ids[e])]) *
                 (flux_[size_t(tri)][size_t(e)] / (2 * mesh.triangleArea[size_t(tri)]));
        cellDischarge[size_t(cell)] += q * mesh.triangleArea[size_t(tri)];
    }
    // Per-cell dispersion tensor, then G = h D per triangle.
    std::vector<TracerTensor> triangleG(static_cast<size_t>(nt));
    std::vector<double> triangleMaxD(size_t(nt), 0.);
    for (int tri = 0; tri < nt; ++tri) {
        if (!wet_[size_t(tri)])
            continue;
        const int cell = mesh.triangleCell[size_t(tri)];
        const double h = cellDepth_[size_t(tri)];
        const Point u = cellDischarge[size_t(cell)] / (mesh.cellArea[size_t(cell)] * h);
        const double speed = norm(u);
        double longitudinal = 0, transverse = 0;
        switch (dispersion.source) {
        case DispersionSource::Constant:
            longitudinal = dispersion.longitudinal;
            transverse = dispersion.transverse;
            break;
        case DispersionSource::Elder: {
            const double n =
                mesh.manningN.size() == size_t(nc) ? double(mesh.manningN[size_t(cell)]) : 0.;
            const double shear = std::sqrt(kGravity) * n * speed / std::pow(h, 1. / 6.);
            longitudinal = dispersion.elderLongitudinal * shear * h;
            transverse = dispersion.elderTransverse * shear * h;
            break;
        }
        case DispersionSource::EddyViscosity: {
            const double nu = blend(a.eddyViscosity, b.eddyViscosity, size_t(cell));
            longitudinal = transverse = dispersion.schmidt > 0 ? nu / dispersion.schmidt : 0.;
            break;
        }
        case DispersionSource::Fischer: {
            // Fischer et al. (1979): D_L = 0.011 U^2 W^2 / (h u*), with u* from Manning's n as
            // for Elder (so D_L goes to 0 with U); transverse a_T u* h, a_T = 0.6 for streams.
            const double n =
                mesh.manningN.size() == size_t(nc) ? double(mesh.manningN[size_t(cell)]) : 0.;
            const double shear = std::sqrt(kGravity) * n * speed / std::pow(h, 1. / 6.);
            const double width = dispersion.fischerWidth;
            longitudinal = shear > 0 ? .011 * speed * speed * width * width / (h * shear) : 0.;
            transverse = dispersion.fischerTransverse * shear * h;
            break;
        }
        }
        longitudinal = std::max(0., std::isfinite(longitudinal) ? longitudinal : 0.);
        transverse = std::max(0., std::isfinite(transverse) ? transverse : 0.);
        TracerTensor d{transverse, 0, transverse};
        if (speed >= kStillSpeed) {
            const double ux = u.x / speed, uy = u.y / speed, delta = longitudinal - transverse;
            d.xx += delta * ux * ux;
            d.xy += delta * ux * uy;
            d.yy += delta * uy * uy;
        }
        triangleG[size_t(tri)] = {d.xx * h, d.xy * h, d.yy * h};
        triangleMaxD[size_t(tri)] = std::max(longitudinal, transverse);
    }
    vertexDepth_.assign(verts.size(), 0.);
    vertexG_.assign(verts.size(), {});
    for (size_t v = 0; v < vertexDepth_.size(); ++v) {
        double sum = 0, weight = 0;
        TracerTensor g;
        for (int i = mesh.vertexTriangleOffset[v]; i < mesh.vertexTriangleOffset[v + 1]; ++i) {
            const int tri = mesh.vertexTriangleIndex[size_t(i)];
            if (!wet_[size_t(tri)])
                continue;
            const double area = mesh.triangleArea[size_t(tri)];
            sum += area * cellDepth_[size_t(tri)];
            g.xx += area * triangleG[size_t(tri)].xx;
            g.xy += area * triangleG[size_t(tri)].xy;
            g.yy += area * triangleG[size_t(tri)].yy;
            weight += area;
        }
        if (weight > 0) {
            vertexDepth_[v] = sum / weight;
            vertexG_[v] = {g.xx / weight, g.xy / weight, g.yy / weight};
        }
    }
    maxDispersion_.assign(size_t(nt), 0.);
    const double floor = dryDepth > 0 ? dryDepth : 1e-6;
    for (int tri = 0; tri < nt; ++tri) {
        if (!wet_[size_t(tri)])
            continue;
        double bound = triangleMaxD[size_t(tri)];
        for (int k : mesh.triangles[size_t(tri)])
            bound = std::max(bound, vertexG_[size_t(k)].largestEigenvalue() /
                                        std::max(vertexDepth_[size_t(k)], floor));
        maxDispersion_[size_t(tri)] = bound;
    }
}

Point TracerField::discharge(int tri, const std::array<double, 3>& w) const {
    if (!wet_[size_t(tri)])
        return {};
    const auto& ids = mesh_->triangles[size_t(tri)];
    const auto& v = mesh_->vertices;
    const Point p = v[size_t(ids[0])] * w[0] + v[size_t(ids[1])] * w[1] + v[size_t(ids[2])] * w[2];
    // RT0: q(x) = sum_e F_e (x - x_e) / (2A), x_e the corner opposite edge e.
    Point q;
    const double area2 = 2 * mesh_->triangleArea[size_t(tri)];
    for (int e = 0; e < 3; ++e)
        q += (p - v[size_t(ids[e])]) * (flux_[size_t(tri)][size_t(e)] / area2);
    return q;
}

double TracerField::depth(int tri, const std::array<double, 3>& w) const {
    const auto& ids = mesh_->triangles[size_t(tri)];
    const double h = vertexDepth_[size_t(ids[0])] * w[0] + vertexDepth_[size_t(ids[1])] * w[1] +
                     vertexDepth_[size_t(ids[2])] * w[2];
    return std::max(h, dryDepth_ > 0 ? dryDepth_ : 1e-6);
}

Point TracerField::velocity(int tri, const std::array<double, 3>& w) const {
    if (!wet_[size_t(tri)])
        return {};
    return discharge(tri, w) / depth(tri, w);
}

TracerTensor TracerField::dispersion(int tri, const std::array<double, 3>& w) const {
    if (!wet_[size_t(tri)])
        return {};
    const auto& ids = mesh_->triangles[size_t(tri)];
    TracerTensor g;
    for (int k = 0; k < 3; ++k) {
        const auto& gv = vertexG_[size_t(ids[k])];
        g.xx += gv.xx * w[k];
        g.xy += gv.xy * w[k];
        g.yy += gv.yy * w[k];
    }
    const double h = depth(tri, w);
    return {std::max(0., g.xx / h), g.xy / h, std::max(0., g.yy / h)};
}

Point TracerField::drift(int tri, const std::array<double, 3>& w) const {
    if (!wet_[size_t(tri)])
        return {};
    const auto& ids = mesh_->triangles[size_t(tri)];
    const auto grad = mesh_->weightGradients(tri);
    // div G = (d/dx Gxx + d/dy Gxy, d/dx Gxy + d/dy Gyy), G linear in the triangle.
    Point div;
    for (int k = 0; k < 3; ++k) {
        const auto& g = vertexG_[size_t(ids[k])];
        div += Point{g.xx * grad[k].x + g.xy * grad[k].y, g.xy * grad[k].x + g.yy * grad[k].y};
    }
    return div / depth(tri, w);
}

// ---------------------------------------------------------------------------

double TracerRng::uniform() {
    uint64_t k = mix(seed ^ mix(particle));
    k = mix(k ^ mix(counter++));
    return (double(k >> 11) + .5) * (1. / 9007199254740992.);
}

double TracerRng::normal() {
    const double u1 = uniform(), u2 = uniform();
    return std::sqrt(-2. * std::log(u1)) * std::cos(6.283185307179586 * u2);
}

TracerWalk walkDisplacement(const TracerMesh& mesh, const TracerField& field, int tri, Point x,
                            Point d, std::vector<int>* visited) {
    TracerWalk out;
    out.triangle = tri;
    out.position = x;
    constexpr int kMaxReflections = 8, kMaxCrossings = 100000;
    int fromEdge = -1;
    while (norm(d) > 0) {
        if (out.crossings + out.reflections >= kMaxCrossings) {
            out.fate = TracerFate::Held;
            return out;
        }
        const auto w0 = mesh.weights(out.triangle, out.position);
        const auto w1 = mesh.weights(out.triangle, out.position + d);
        double s = 1;
        int edge = -1;
        for (int e = 0; e < 3; ++e) {
            if (e == fromEdge)
                continue;
            const double dw = w1[size_t(e)] - w0[size_t(e)];
            if (dw >= 0 || w1[size_t(e)] >= 0)
                continue;
            const double se = std::clamp(w0[size_t(e)] / -dw, 0., 1.);
            if (se < s) {
                s = se;
                edge = e;
            }
        }
        if (edge < 0) {
            out.position += d;
            return out;
        }
        const Point hit = out.position + d * s;
        Point rest = d * (1 - s);
        const int neighbor = mesh.neighbors[size_t(out.triangle)][size_t(edge)];
        const bool open = neighbor >= 0 && field.wet(neighbor);
        if (open) {
            int entry = -1;
            for (int k = 0; k < 3; ++k)
                if (mesh.neighbors[size_t(neighbor)][size_t(k)] == out.triangle)
                    entry = k;
            out.position = hit;
            out.triangle = neighbor;
            fromEdge = entry;
            d = rest;
            ++out.crossings;
            if (visited)
                visited->push_back(neighbor);
            continue;
        }
        if (neighbor < 0 && field.edgeFlux(out.triangle, edge) > 0) {
            out.fate = TracerFate::ExitedBoundary;
            out.exitTriangle = out.triangle;
            out.exitEdge = edge;
            out.position = hit;
            return out;
        }
        if (++out.reflections > kMaxReflections) {
            out.fate = TracerFate::Held;
            out.position = hit;
            return out;
        }
        const auto& ids = mesh.triangles[size_t(out.triangle)];
        const Point a = mesh.vertices[size_t(ids[(edge + 1) % 3])],
                    b = mesh.vertices[size_t(ids[(edge + 2) % 3])];
        const Point t = (b - a) / norm(b - a);
        const Point n{-t.y, t.x};
        rest -= n * (2 * dot(rest, n));
        out.position = hit;
        fromEdge = edge;
        d = rest;
    }
    return out;
}

TracerWalk transport(const TracerMesh& mesh, const TracerField& field, int tri, Point x,
                     double dt, TracerRng& rng, const TracerStepLimits& limits,
                     std::vector<int>* visited) {
    TracerWalk state;
    state.triangle = tri;
    state.position = x;
    double remaining = dt;
    for (int step = 0; remaining > 0; ++step) {
        if (step >= limits.maxSubsteps) {
            state.fate = TracerFate::Held;
            return state;
        }
        const auto w = mesh.weights(state.triangle, state.position);
        Point u = field.velocity(state.triangle, w);
        const Point a = field.drift(state.triangle, w);
        const double speed = norm(u + a), maxD = field.maxDispersion(state.triangle);
        if (speed <= 0 && maxD <= 0)
            return state;
        const double altitude = mesh.minAltitude[size_t(state.triangle)];
        double sub = remaining;
        if (speed > 0)
            sub = std::min(sub, limits.courant * altitude / speed);
        if (maxD > 0)
            sub = std::min(sub, limits.diffusionNumber * altitude * altitude / (2 * maxD));
        const auto wm = mesh.weights(state.triangle, state.position + (u + a) * (sub * .5));
        if (*std::min_element(wm.begin(), wm.end()) >= 0)
            u = field.velocity(state.triangle, wm);
        Point d = (u + a) * sub;
        if (maxD > 0) {
            // Ito: the tensor at the start point. B is the Cholesky factor of 2 D dt.
            const auto D = field.dispersion(state.triangle, w);
            const double b11 = std::sqrt(2 * D.xx * sub);
            const double b21 = b11 > 0 ? 2 * D.xy * sub / b11 : 0.;
            const double b22 = std::sqrt(std::max(0., 2 * D.yy * sub - b21 * b21));
            const double xi1 = rng.normal(), xi2 = rng.normal();
            d += Point{b11 * xi1, b21 * xi1 + b22 * xi2};
        }
        const auto walk = walkDisplacement(mesh, field, state.triangle, state.position, d, visited);
        state.triangle = walk.triangle;
        state.position = walk.position;
        state.crossings += walk.crossings;
        state.reflections += walk.reflections;
        if (walk.fate != TracerFate::Moving) {
            state.fate = walk.fate;
            state.exitTriangle = walk.exitTriangle;
            state.exitEdge = walk.exitEdge;
            return state;
        }
        remaining -= sub;
    }
    return state;
}

TracerWalk advect(const TracerMesh& mesh, const TracerField& field, int tri, Point x, double dt,
                  double courant, int maxSubsteps) {
    TracerRng rng;
    TracerStepLimits limits;
    limits.courant = courant;
    limits.maxSubsteps = maxSubsteps;
    return transport(mesh, field, tri, x, dt, rng, limits);
}

// ---------------------------------------------------------------------------

double ReleaseSource::measure() const {
    switch (kind) {
    case Kind::Point:
        return 1;
    case Kind::Segment:
        return norm(points[1] - points[0]);
    case Kind::Triangle:
        return std::abs(cross(points[1] - points[0], points[2] - points[0])) * .5;
    case Kind::Cell:
    case Kind::Polygon:
        return 0; // measured by the mesh in expandReleaseSources()
    }
    return 0;
}

Point ReleaseSource::sample(double u, double v) const {
    switch (kind) {
    case Kind::Point:
        return points[0];
    case Kind::Segment:
        return points[0] + (points[1] - points[0]) * u;
    case Kind::Triangle: {
        // Uniform over the triangle: sqrt stretches u toward the far edge.
        const double a = std::sqrt(u);
        return points[0] * (1 - a) + points[1] * (a * (1 - v)) + points[2] * (a * v);
    }
    case Kind::Cell:
    case Kind::Polygon:
        return ring.empty() ? points[0] : ring.front(); // never sampled: expanded first
    }
    return points[0];
}

namespace {
/** @brief Even-odd point-in-ring test; the ring closes implicitly. */
bool insideRing(const std::vector<Point>& ring, Point p) {
    bool inside = false;
    const int n = int(ring.size());
    for (int i = 0, j = n - 1; i < n; j = i++) {
        const Point &a = ring[size_t(i)], &b = ring[size_t(j)];
        if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x)
            inside = !inside;
    }
    return inside;
}
} // namespace

bool expandReleaseSources(const std::vector<ReleaseSource>& sources, const TracerMesh& mesh,
                          std::vector<ReleaseSource>& expanded, std::string* error) {
    expanded.clear();
    const auto& vertices = mesh.vertices;
    const auto& triangles = mesh.triangles;
    const auto append = [&](const ReleaseSource& parent, const std::vector<int>& tris) {
        double area = 0;
        for (int t : tris)
            area += mesh.triangleArea[size_t(t)];
        for (int t : tris) {
            ReleaseSource child = parent;
            child.kind = ReleaseSource::Kind::Triangle;
            child.ring.clear();
            child.cell = -1;
            for (size_t k = 0; k < 3; ++k)
                child.points[k] = vertices[size_t(triangles[size_t(t)][k])];
            if (parent.weight > 0)
                child.weight = parent.weight * mesh.triangleArea[size_t(t)] / area;
            expanded.push_back(child);
        }
    };
    for (const auto& s : sources) {
        if (s.kind == ReleaseSource::Kind::Cell) {
            std::vector<int> tris;
            for (int t = 0; t < mesh.triangleCount(); ++t)
                if (mesh.triangleCell[size_t(t)] == s.cell)
                    tris.push_back(t);
            if (tris.empty()) {
                if (error)
                    *error = format("Release cell %1 is not in the mesh.", s.cell);
                return false;
            }
            append(s, tris);
        } else if (s.kind == ReleaseSource::Kind::Polygon) {
            std::vector<int> tris;
            for (int t = 0; t < mesh.triangleCount(); ++t) {
                const auto& tri = triangles[size_t(t)];
                const Point c = (vertices[size_t(tri[0])] + vertices[size_t(tri[1])] +
                                 vertices[size_t(tri[2])]) /
                                3.;
                if (insideRing(s.ring, c))
                    tris.push_back(t);
            }
            if (tris.empty()) {
                if (error)
                    *error = format(
                        "Release polygon %1 contains no cell center; draw it over the mesh.",
                        s.sourceId);
                return false;
            }
            append(s, tris);
        } else {
            expanded.push_back(s);
        }
    }
    return true;
}

TracerRun::TracerRun(const TracerMesh& mesh, std::vector<double> frameTimes,
                     TracerSettings settings, ReleaseSchedule schedule,
                     std::vector<ReleaseSource> sources, std::vector<ArrivalTarget> targets)
    : mesh_(mesh), times_(std::move(frameTimes)), settings_(std::move(settings)),
      schedule_(std::move(schedule)), sources_(std::move(sources)), targets_(std::move(targets)) {}

TracerRunResult TracerRun::run(const FrameProvider& frames, const OutputSink& sink,
                               const Progress& progress) {
    TracerRunResult result;
    if (times_.size() < 2) {
        result.error = "a run needs at least two result frames";
        return result;
    }
    if (sources_.empty() || schedule_.particleCount <= 0) {
        result.error = "nothing to release";
        return result;
    }
    const int cellCount = mesh_.cellCount;
    // Source selection by cumulative weight.
    std::vector<double> cumulative(sources_.size());
    double totalWeight = 0;
    for (size_t i = 0; i < sources_.size(); ++i)
        cumulative[i] = totalWeight += sources_[i].effectiveWeight();
    if (totalWeight <= 0) {
        result.error = "release sources have no weight";
        return result;
    }
    // Arrival targets as a bitmask per cell (up to 64 targets).
    std::vector<uint64_t> cellTargets(size_t(cellCount), 0);
    for (size_t t = 0; t < targets_.size() && t < 64; ++t)
        for (int cell : targets_[t].cells)
            if (cell >= 0 && cell < cellCount)
                cellTargets[size_t(cell)] |= uint64_t(1) << t;
    result.firstArrival.assign(targets_.size(),
                               std::vector<float>(size_t(schedule_.particleCount),
                                                  std::numeric_limits<float>::quiet_NaN()));
    result.arrivalMass = result.firstArrival;
    std::vector<uint64_t> arrived(size_t(schedule_.particleCount), 0),
        crossed(size_t(schedule_.particleCount), 0);

    particles_.assign(size_t(schedule_.particleCount), {});
    const double massEach = schedule_.totalMass() / schedule_.particleCount;
    for (int k = 0; k < schedule_.particleCount; ++k) {
        auto& p = particles_[size_t(k)];
        p.id = uint32_t(k);
        p.releaseTime = schedule_.releaseTime(k);
        p.mass = massEach;
    }

    TracerFrame frameA, frameB;
    if (!frames(0, frameA)) {
        result.error = "could not read result frame 0";
        return result;
    }
    frameA.time = times_[0];
    TracerField field;
    TracerBalance& balance = result.balance;
    const auto snapshotBalance = [&]() {
        balance[ActiveMass] = balance[StrandedMass] = 0;
        for (const auto& p : particles_) {
            if (p.state == ParticleState::Active)
                balance[ActiveMass] += p.mass;
            else if (p.state == ParticleState::Stranded)
                balance[StrandedMass] += p.mass;
        }
    };
    const auto publish = [&](int frameIndex, const TracerFrame& frame) {
        field.set(mesh_, frame, frame, frame.time, settings_.dryDepth, settings_.dispersion);
        TracerOutputFrame out;
        out.time = frame.time;
        out.resultFrame = frameIndex;
        out.particles = &particles_;
        out.concentration.assign(size_t(cellCount), 0.f);
        std::vector<double> mass(size_t(cellCount), 0.);
        for (auto& p : particles_) {
            if (p.state != ParticleState::Active && p.state != ParticleState::Stranded)
                continue;
            const auto w = mesh_.weights(p.triangle, p.position);
            const Point u = field.velocity(p.triangle, w);
            p.speed = float(norm(u));
            p.depth = float(field.wet(p.triangle) ? field.depth(p.triangle, w) : 0.);
            if (p.state == ParticleState::Active)
                mass[size_t(mesh_.triangleCell[size_t(p.triangle)])] += p.mass;
        }
        for (int c = 0; c < cellCount; ++c) {
            const double h = size_t(c) < frame.depth.size() ? double(frame.depth[size_t(c)]) : 0.;
            if (h > settings_.dryDepth && mass[size_t(c)] > 0)
                out.concentration[size_t(c)] =
                    float(mass[size_t(c)] / (mesh_.cellArea[size_t(c)] * h));
        }
        snapshotBalance();
        out.balance = balance;
        ++result.outputFrames;
        if (sink)
            sink(out);
    };
    publish(0, frameA);

    std::vector<int> moving;
    std::vector<double> duration;
    std::vector<TracerWalk> walks;
    std::vector<std::vector<int>> visited;
    const int lastFrame = int(times_.size()) - 1;
    for (int k = 0; k < lastFrame; ++k) {
        if (!frames(k + 1, frameB)) {
            result.error = format("could not read result frame %1", k + 1);
            return result;
        }
        frameA.time = times_[size_t(k)];
        frameB.time = times_[size_t(k) + 1];
        const double interval = frameB.time - frameA.time;
        const int substeps =
            settings_.maxStep > 0 ? std::max(1, int(std::ceil(interval / settings_.maxStep))) : 1;
        const double dt = interval / substeps;
        for (int s = 0; s < substeps; ++s) {
            const double t0 = frameA.time + s * dt, t1 = s + 1 == substeps ? frameB.time : t0 + dt;
            field.set(mesh_, frameA, frameB, (t0 + t1) * .5, settings_.dryDepth,
                      settings_.dispersion);
            // Births due in this step (anything scheduled before the run starts is born now).
            for (auto& p : particles_) {
                if (p.state != ParticleState::Pending || p.releaseTime >= t1)
                    continue;
                TracerRng rng{settings_.seed, p.id, p.draws};
                const double pick = rng.uniform() * totalWeight;
                const size_t source =
                    size_t(std::lower_bound(cumulative.begin(), cumulative.end(), pick) -
                           cumulative.begin());
                const auto& src = sources_[std::min(source, sources_.size() - 1)];
                p.position = src.sample(rng.uniform(), rng.uniform());
                p.draws = rng.counter;
                p.source = uint16_t(src.sourceId);
                p.triangle = mesh_.locate(p.position);
                if (p.triangle < 0) {
                    p.state = ParticleState::Unplaced;
                    p.mass = 0;
                    ++result.unplaced;
                    continue;
                }
                p.releaseTime = std::max(p.releaseTime, t0);
                p.state = field.wet(p.triangle) ? ParticleState::Active : ParticleState::Stranded;
                balance[Released] += p.mass;
                auto& bySource = result.released[src.sourceId];
                ++bySource.first;
                bySource.second += p.mass;
            }
            // Stranding and rewetting are decided on the field of this step.
            moving.clear();
            duration.clear();
            for (size_t i = 0; i < particles_.size(); ++i) {
                auto& p = particles_[i];
                if (p.state == ParticleState::Stranded && field.wet(p.triangle))
                    p.state = ParticleState::Active;
                if (p.state == ParticleState::Active && !field.wet(p.triangle))
                    p.state = ParticleState::Stranded;
                if (p.state != ParticleState::Active)
                    continue;
                moving.push_back(int(i));
                duration.push_back(t1 - std::max(t0, p.releaseTime));
            }
            walks.assign(moving.size(), {});
            // Cells crossed inside a step count as arrivals too: with coarse frames a particle
            // can pass a target between two end-of-step checks.
            const bool trackVisits = !targets_.empty();
            visited.assign(trackVisits ? moving.size() : 0, {});
            const int movingCount = int(moving.size());
#ifdef SWMM_USE_OPENMP
#pragma omp parallel for schedule(dynamic, 64) if (movingCount > 256)
#endif
            for (int j = 0; j < movingCount; ++j) {
                auto& p = particles_[size_t(moving[size_t(j)])];
                TracerRng rng{settings_.seed, p.id, p.draws};
                walks[size_t(j)] =
                    transport(mesh_, field, p.triangle, p.position, duration[size_t(j)], rng,
                              settings_.limits, trackVisits ? &visited[size_t(j)] : nullptr);
                p.draws = rng.counter;
            }
            // Fate, in particle order, so tallies are deterministic.
            for (size_t j = 0; j < moving.size(); ++j) {
                auto& p = particles_[size_t(moving[j])];
                const auto& walk = walks[j];
                p.position = walk.position;
                p.triangle = walk.triangle;
                if (walk.fate == TracerFate::Held)
                    ++result.heldWarnings;
                if (walk.fate == TracerFate::ExitedBoundary) {
                    p.state = ParticleState::ExitedBoundary;
                    balance[ExitedBoundaryMass] += p.mass;
                    result.boundaryExits[{walk.exitTriangle, walk.exitEdge}] += p.mass;
                }
                if (trackVisits)
                    for (int tri : visited[j])
                        crossed[p.id] |= cellTargets[size_t(mesh_.triangleCell[size_t(tri)])];
            }
            for (auto& p : particles_) {
                const bool live =
                    p.state == ParticleState::Active || p.state == ParticleState::Stranded;
                // A particle that left the mesh this step still arrived at the targets it
                // crossed on the way out.
                uint64_t hits = crossed[p.id];
                crossed[p.id] = 0;
                if (live) {
                    const double lived = t1 - std::max(t0, p.releaseTime);
                    p.age += lived;
                    if (settings_.decayRate > 0 &&
                        (p.state == ParticleState::Active || settings_.decayWhileStranded)) {
                        const double lost =
                            p.mass * (1 - std::exp(-settings_.decayRate * lived));
                        p.mass -= lost;
                        balance[DecayedMass] += lost;
                    }
                    hits |= cellTargets[size_t(mesh_.triangleCell[size_t(p.triangle)])];
                }
                hits &= ~arrived[p.id];
                if (hits) {
                    arrived[p.id] |= hits;
                    for (size_t t = 0; t < targets_.size(); ++t)
                        if (hits & (uint64_t(1) << t)) {
                            result.firstArrival[t][p.id] = float(t1);
                            result.arrivalMass[t][p.id] = float(p.mass);
                        }
                }
                if (!live)
                    continue;
                const double lived = t1 - std::max(t0, p.releaseTime);
                if (p.state == ParticleState::Active) {
                    const double s = field.couplingFlux(p.triangle);
                    if (s < 0) {
                        const double h = field.cellDepth(p.triangle);
                        const double removal =
                            1 - std::exp(-(-s) * lived / std::max(h, settings_.dryDepth));
                        TracerRng rng{settings_.seed, p.id, p.draws};
                        const double draw = rng.uniform();
                        p.draws = rng.counter;
                        if (draw < removal) {
                            p.state = ParticleState::Exited1D;
                            balance[Exited1DMass] += p.mass;
                            result.couplingExits[mesh_.triangleCell[size_t(p.triangle)]] += p.mass;
                            continue;
                        }
                    }
                }
                if (settings_.maxLife > 0 && p.age >= settings_.maxLife) {
                    p.state = ParticleState::Expired;
                    balance[ExpiredMass] += p.mass;
                }
            }
            if (progress && !progress((k + double(s + 1) / substeps) / lastFrame)) {
                result.cancelled = true;
                return result;
            }
        }
        if ((k + 1) % std::max(1, settings_.outputStride) == 0 || k + 1 == lastFrame)
            publish(k + 1, frameB);
        std::swap(frameA, frameB);
    }
    snapshotBalance();
    return result;
}

} // namespace openswmm::ptrack
