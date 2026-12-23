// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTracker.hpp
 * @brief     Headless particle tracking on saved 2D results: mesh, hydraulic field,
 *            cell walk, random-walk dispersion, release schedule, fates and tallies.
 *
 * The tracker works in the results file's own frame: SI metres, file cell indices and
 * the display sub-triangle fan (one triangle per triangle cell, two per quad on the
 * elevation-ordered diagonal of QuadVfr.hpp). Discharge inside a triangle is the RT0
 * reconstruction of the cell's outward edge fluxes, so every edge's normal flux is
 * reproduced exactly and a zero-flux wall cannot be crossed by advection. Depth and
 * the depth-weighted dispersion tensor G = h D are interpolated linearly from vertex
 * values, so velocity q/h is continuous inside a cell and the Ito drift (1/h) div G is
 * an ordinary gradient.
 *
 * Nothing here touches HDF5; tests feed analytic frames straight into TracerField.
 * Every random draw is a pure function of (seed, particle, counter), so a run does not
 * depend on the thread count or on particle order.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace openswmm::ptrack {

/** @brief A planimetric point or vector, metres. */
struct Point {
    double x = 0, y = 0;
};
inline Point operator+(Point a, Point b) { return {a.x + b.x, a.y + b.y}; }
inline Point operator-(Point a, Point b) { return {a.x - b.x, a.y - b.y}; }
inline Point operator-(Point a) { return {-a.x, -a.y}; }
inline Point operator*(Point a, double s) { return {a.x * s, a.y * s}; }
inline Point operator/(Point a, double s) { return {a.x / s, a.y / s}; }
inline Point& operator+=(Point& a, Point b) {
    a.x += b.x;
    a.y += b.y;
    return a;
}
inline Point& operator-=(Point& a, Point b) {
    a.x -= b.x;
    a.y -= b.y;
    return a;
}
inline double dot(Point a, Point b) { return a.x * b.x + a.y * b.y; }
inline double cross(Point a, Point b) { return a.x * b.y - a.y * b.x; }
double norm(Point a);

/** @brief Uniform grid over triangle bounding boxes answering "which triangles may hold p". */
struct PointGrid {
    double x0 = 0, y0 = 0, cellW = 1, cellH = 1;
    int cols = 0, rows = 0;
    std::vector<int> offsets; ///< CSR, cols * rows + 1
    std::vector<int> indices;
    /** @brief Build from per-triangle bounds {minx, miny, maxx, maxy}; the cell side is twice
     * the upper-median box diagonal, so a point query sees a few dozen candidates. */
    void rebuild(const std::vector<std::array<double, 4>>& boxes);
    /** @brief Candidates of the grid cell holding (x, y) as [begin, end); empty when unbuilt
     * or the point is not finite. An off-grid point clamps to the border cell. */
    void candidates(double x, double y, const int*& begin, const int*& end) const;
};

/** @brief Static mesh for tracking: display triangles, their cells and edge flux slots. */
struct TracerMesh {
    static constexpr int kEdgeStride = 4; ///< flux layout [cell * 4 + localEdge]

    std::vector<Point> vertices;                 ///< metres
    std::vector<std::array<int, 3>> triangles;   ///< display fan
    std::vector<std::array<int, 3>> neighbors;   ///< across edge e (opposite corner e), or -1
    std::vector<int> triangleCell;               ///< display triangle -> file cell
    std::vector<std::array<int, 3>> edgeSlot;    ///< flux slot per edge, -1 for a quad diagonal
    std::vector<double> triangleArea;            ///< m2, positive
    std::vector<double> cellArea;                ///< m2 per file cell
    std::vector<double> minAltitude;             ///< per triangle, m: 2A / longest edge
    std::vector<int> vertexTriangleOffset;       ///< CSR vertex -> incident triangles
    std::vector<int> vertexTriangleIndex;
    std::vector<float> manningN;                 ///< optional per cell, for Elder and Fischer
    PointGrid grid;
    int cellCount = 0;

    /** @brief Build from file connectivity and a display fan.
     * @param vx,vy Vertex coordinates in metres.
     * @param cells File connectivity {v0,v1,v2,v3}, v3 = -1 for a triangle; edge e joins
     * v[(e+1)%nv], v[(e+2)%nv].
     * @param triangles Display fan; @p faceMap gives each triangle's cell.
     * @param faceMap File cell of each display triangle.
     * @param out The mesh built; left as it was when the input is inconsistent.
     * @param error Receives why the input is inconsistent, when given.
     * @return False with @p error set on inconsistent input (bad index, degenerate triangle,
     * display edge that is neither a cell edge nor a diagonal). */
    static bool build(const std::vector<double>& vx, const std::vector<double>& vy,
                      const std::vector<std::array<int, 4>>& cells,
                      const std::vector<std::array<int, 3>>& triangles,
                      const std::vector<int>& faceMap, TracerMesh& out,
                      std::string* error = nullptr);

    int triangleCount() const { return int(triangleCell.size()); }
    /** @brief Barycentric weights of @p p in triangle @p tri (affine; negative outside). */
    std::array<double, 3> weights(int tri, Point p) const;
    /** @brief Gradients of the three barycentric weights (1/m). */
    std::array<Point, 3> weightGradients(int tri) const;
    /** @brief Display triangle containing @p p, or -1. Grid candidates then exact test. */
    int locate(Point p) const;
    /** @brief Mesh bounds {minx, miny, maxx, maxy}; zeros for an empty mesh. */
    std::array<double, 4> extent() const;
};

/** @brief One saved hydraulic frame in file layout. */
struct TracerFrame {
    double time = 0;                  ///< seconds
    std::vector<float> depth;         ///< [cellCount], m
    std::vector<float> edgeFlux;      ///< [cellCount * kEdgeStride], outward m3/s
    std::vector<float> eddyViscosity; ///< optional [cellCount], m2/s
    std::vector<float> couplingFlux;  ///< optional [cellCount], m/s, positive into 2D
};

enum class DispersionSource : unsigned char {
    Constant,      ///< user longitudinal and transverse coefficients
    Elder,         ///< D_L = a_L u* h, D_T = a_T u* h, u* = sqrt(g) n |u| / h^(1/6)
    EddyViscosity, ///< isotropic nu_t / Sc from the saved eddy viscosity
    Fischer,       ///< D_L = 0.011 |u|^2 W^2 / (h u*), D_T = a_T u* h (Fischer 1979)
};

struct DispersionModel {
    DispersionSource source = DispersionSource::Constant;
    double longitudinal = 0, transverse = 0;                ///< m2/s, Constant
    double elderLongitudinal = 5.93, elderTransverse = .15; ///< Elder factors
    double schmidt = 1;                                     ///< EddyViscosity divisor
    double fischerWidth = 10, fischerTransverse = .6;       ///< Fischer: width W (m), a_T
};

/** @brief Symmetric 2x2 tensor. */
struct TracerTensor {
    double xx = 0, xy = 0, yy = 0;
    double largestEigenvalue() const;
};

/** @brief Hydraulics at one instant, blended linearly between two frames. */
class TracerField {
public:
    /** @brief Blend @p a and @p b at time @p t (clamped to [a.time, b.time]; equal times use
     * @p a). A cell is wet when its blended depth exceeds @p dryDepth. Vertex depth and vertex
     * G = h D are area-weighted means over wet incident triangles; dry vertices carry 0. The
     * dispersion tensor of a cell is D_T I + (D_L - D_T) u u^T / |u|^2 with the cell-mean
     * velocity u; it is isotropic D_T below 1e-6 m/s. */
    void set(const TracerMesh& mesh, const TracerFrame& a, const TracerFrame& b, double t,
             double dryDepth, const DispersionModel& dispersion = {});
    bool wet(int tri) const { return wet_[size_t(tri)] != 0; }
    double cellDepth(int tri) const { return cellDepth_[size_t(tri)]; }
    /** @brief Outward flux through edge e of display triangle @p tri, m3/s. */
    double edgeFlux(int tri, int e) const { return flux_[size_t(tri)][size_t(e)]; }
    /** @brief RT0 unit-width discharge q (m2/s) at barycentric @p w. Zero in a dry triangle. */
    Point discharge(int tri, const std::array<double, 3>& w) const;
    /** @brief Depth at barycentric @p w, never below the dry depth. */
    double depth(int tri, const std::array<double, 3>& w) const;
    /** @brief Velocity q/h (m/s). */
    Point velocity(int tri, const std::array<double, 3>& w) const;
    /** @brief Dispersion tensor D(x) = G(x)/h(x), m2/s. */
    TracerTensor dispersion(int tri, const std::array<double, 3>& w) const;
    /** @brief Ito drift (1/h) div G, m/s; G is linear on the triangle. */
    Point drift(int tri, const std::array<double, 3>& w) const;
    /** @brief Bound on the largest dispersion eigenvalue anywhere in the triangle. */
    double maxDispersion(int tri) const { return maxDispersion_[size_t(tri)]; }
    /** @brief Blended 1D coupling flux of the triangle's cell, m/s, positive into 2D. */
    double couplingFlux(int tri) const { return coupling_[size_t(tri)]; }
    double dryDepth() const { return dryDepth_; }

private:
    const TracerMesh* mesh_ = nullptr;
    double dryDepth_ = 0;
    std::vector<std::array<double, 3>> flux_;
    std::vector<double> cellDepth_;
    std::vector<double> coupling_;
    std::vector<double> vertexDepth_;
    std::vector<TracerTensor> vertexG_;
    std::vector<double> maxDispersion_;
    std::vector<unsigned char> wet_;
};

/** @brief Counter-based random stream: a pure function of (seed, particle, counter). Same
 * splitmix64 mixing as lard::rwpt_hash. */
struct TracerRng {
    uint64_t seed = 0, particle = 0, counter = 0;
    /** @brief Uniform in (0,1); advances the counter by one. */
    double uniform();
    /** @brief Standard normal (Box-Muller on two uniforms); advances the counter by two. */
    double normal();
};

enum class TracerFate : unsigned char {
    Moving,         ///< still inside the domain
    Held,           ///< stopped: no velocity, reflection cap or iteration cap hit
    ExitedBoundary, ///< left through an outflow boundary edge
};

struct TracerWalk {
    int triangle = -1;
    Point position;
    TracerFate fate = TracerFate::Moving;
    int exitTriangle = -1, exitEdge = -1; ///< set for ExitedBoundary
    int crossings = 0, reflections = 0;
};

/** @brief Move a point by displacement @p d, walking across edges.
 *
 * Entering a wet neighbour continues with the remaining displacement. A dry neighbour or a
 * boundary edge without outflow reflects the remainder specularly (at most eight reflections,
 * then Held at the edge). A boundary edge with outward flux ends the walk as ExitedBoundary.
 * @param mesh The mesh walked.
 * @param field The frame's depths and fluxes, which say which neighbours are wet.
 * @param tri The triangle holding @p x.
 * @param x Where the point starts, in metres.
 * @param d The displacement to walk, in metres.
 * @param visited When given, every triangle entered is appended (arrival targets). */
TracerWalk walkDisplacement(const TracerMesh& mesh, const TracerField& field, int tri, Point x,
                            Point d, std::vector<int>* visited = nullptr);

/** @brief Step limits for transport(). */
struct TracerStepLimits {
    double courant = .25;        ///< sub-step <= courant * altitude / |u + drift|
    double diffusionNumber = .1; ///< sub-step <= diffusionNumber * altitude^2 / (2 D_max)
    int maxSubsteps = 100000;    ///< hitting it returns Held
};

/** @brief Move one particle over @p dt seconds: Ito-Euler random walk with midpoint advection.
 * X' = X + (u(X_mid) + drift(X)) dt + B xi, B B^T = 2 D(X) dt, xi two standard normals drawn
 * from @p rng only when the local dispersion is positive. */
TracerWalk transport(const TracerMesh& mesh, const TracerField& field, int tri, Point x,
                     double dt, TracerRng& rng, const TracerStepLimits& limits = {},
                     std::vector<int>* visited = nullptr);

/** @brief Pure advection: transport() on a field whose dispersion model is empty. */
TracerWalk advect(const TracerMesh& mesh, const TracerField& field, int tri, Point x, double dt,
                  double courant = .25, int maxSubsteps = 100000);

// ---------------------------------------------------------------------------
// Runs

enum class ReleaseMode : unsigned char { Pulse, Constant };

/** @brief One release geometry element. Cell and Polygon are user geometry that
 * expandReleaseSources() turns into Triangle sources over the mesh before the run. */
struct ReleaseSource {
    enum class Kind : unsigned char { Point, Segment, Triangle, Cell, Polygon };
    Kind kind = Kind::Point;
    std::array<Point, 3> points{}; ///< Point, Segment, Triangle: 1, 2 or 3 used
    int cell = -1;                 ///< Cell: file cell index
    std::vector<Point> ring;       ///< Polygon: exterior ring, closed implicitly
    int sourceId = 0;              ///< user-visible geometry id, stored on each particle
    double weight = 0;             ///< share of budget and mass; 0 = measure()
    double measure() const;        ///< 1, length or area; 0 for Cell and Polygon
    double effectiveWeight() const { return weight > 0 ? weight : measure(); }
    Point sample(double u, double v) const;
    static int pointCount(Kind kind) {
        return kind == Kind::Point ? 1 : kind == Kind::Segment ? 2 : kind == Kind::Triangle ? 3 : 0;
    }
};

/** @brief Replace every Cell source by Triangle sources over the cell's display triangles and
 * every Polygon source by Triangle sources over the display triangles whose centroid lies
 * inside the ring; other kinds pass through. Children keep the parent's id and split a positive
 * parent weight by area. False with @p error when a cell is out of range or a polygon covers no
 * triangle centroid. */
bool expandReleaseSources(const std::vector<ReleaseSource>& sources, const TracerMesh& mesh,
                          std::vector<ReleaseSource>& expanded, std::string* error = nullptr);

struct ReleaseSchedule {
    ReleaseMode mode = ReleaseMode::Pulse;
    double start = 0;    ///< s since the results start
    double duration = 0; ///< s; Pulse: 0 = instantaneous; Constant: release length
    double mass = 1;     ///< Pulse: total mass
    double rate = 0;     ///< Constant: mass per second, total = rate * duration
    int particleCount = 1000;
    double totalMass() const { return mode == ReleaseMode::Pulse ? mass : rate * duration; }
    /** @brief Release time of particle k: start + duration (k + 1/2) / N. */
    double releaseTime(int k) const {
        return start + (duration > 0 ? duration * (k + .5) / particleCount : 0.);
    }
};

struct ArrivalTarget {
    std::string name;
    std::vector<int> cells;
};

struct TracerSettings {
    double dryDepth = .001;
    DispersionModel dispersion;
    TracerStepLimits limits;
    double decayRate = 0; ///< 1/s, first order
    bool decayWhileStranded = true;
    double maxLife = 0;   ///< s, 0 = unlimited
    double maxStep = 0;   ///< s, cap on the step between field rebuilds; 0 = the frame interval
    int outputStride = 1; ///< emit an output frame every n result frames
    uint64_t seed = 1;
};

enum class ParticleState : unsigned char {
    Pending, ///< release time not reached
    Active,
    Stranded,       ///< cell dry; position held until it rewets
    ExitedBoundary, ///< left through an outflow boundary edge
    Exited1D,       ///< removed into the coupled 1D network
    Expired,        ///< reached the maximum life
    Unplaced,       ///< release point outside the mesh; never released
};

struct TracerParticle {
    uint32_t id = 0;
    uint16_t source = 0;
    ParticleState state = ParticleState::Pending;
    Point position;
    int triangle = -1;
    double releaseTime = 0, age = 0, mass = 0;
    float speed = 0, depth = 0; ///< at the last output time
    uint64_t draws = 0;         ///< random stream counter
};

enum BalanceTerm {
    Released,
    ActiveMass,
    StrandedMass,
    ExitedBoundaryMass,
    Exited1DMass,
    DecayedMass,
    ExpiredMass,
    BalanceTermCount
};
extern const char* const kBalanceTermNames[BalanceTermCount];
using TracerBalance = std::array<double, BalanceTermCount>;

struct TracerOutputFrame {
    double time = 0;                                        ///< s since the results start
    int resultFrame = -1;                                   ///< index into the frame times
    const std::vector<TracerParticle>* particles = nullptr; ///< every particle
    std::vector<float> concentration; ///< [cellCount], mass per m3 of water; 0 in dry cells
    TracerBalance balance{};
};

struct TracerRunResult {
    TracerBalance balance{};
    std::map<std::pair<int, int>, double> boundaryExits; ///< (triangle, edge) -> mass
    std::map<int, double> couplingExits;                 ///< cell -> mass
    std::vector<std::vector<float>> firstArrival;        ///< [target][particle], NaN = never
    std::vector<std::vector<float>> arrivalMass;    ///< [target][particle] mass then, NaN = never
    std::map<int, std::pair<int, double>> released; ///< source id -> particles and mass placed
    int unplaced = 0, heldWarnings = 0, outputFrames = 0;
    bool cancelled = false;
    std::string error;
};

class TracerRun {
public:
    using FrameProvider = std::function<bool(int index, TracerFrame& frame)>;
    using OutputSink = std::function<void(const TracerOutputFrame&)>;
    /** @brief Progress in [0,1]; return false to cancel. */
    using Progress = std::function<bool(double fraction)>;

    /** @param mesh The mesh the particles move on; it must outlive the run.
     * @param frameTimes Seconds since the results start, strictly increasing, at least two.
     * @param settings Transport, dispersion, stranding, decay and output settings.
     * @param schedule When particles are released.
     * @param sources Where particles are released, and how many from each.
     * @param targets Arrival targets (at most 64), or none. */
    TracerRun(const TracerMesh& mesh, std::vector<double> frameTimes, TracerSettings settings,
              ReleaseSchedule schedule, std::vector<ReleaseSource> sources,
              std::vector<ArrivalTarget> targets = {});

    /** @brief Step from the first frame to the last. Emits an output frame at the first frame
     * and after every outputStride-th frame. Returns early with cancelled set when @p progress
     * returns false. Transport runs in parallel over particles (OpenMP when built with it). */
    TracerRunResult run(const FrameProvider& frames, const OutputSink& sink,
                        const Progress& progress = {});

    const std::vector<TracerParticle>& particles() const { return particles_; }
    const std::vector<ArrivalTarget>& targets() const { return targets_; }

private:
    const TracerMesh& mesh_;
    std::vector<double> times_;
    TracerSettings settings_;
    ReleaseSchedule schedule_;
    std::vector<ReleaseSource> sources_;
    std::vector<ArrivalTarget> targets_;
    std::vector<TracerParticle> particles_;
};

} // namespace openswmm::ptrack
