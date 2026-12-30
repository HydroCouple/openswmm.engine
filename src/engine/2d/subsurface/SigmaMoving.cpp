// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      SigmaMoving.cpp
 * @brief     See the header.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "SigmaMoving.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace openswmm::twoD::sigma {

namespace {

// Weights of the layer density (see density()), fitted once to fine-grid solutions of eight soils.
// The flux weight is lower than that fit's 5.43, with which light rain drew the layers from the table.
constexpr double kFluxWeight = 1.0, kBendWeight = 0.468, kGroundWeight = 1.2, kTableWeight = 0.63;
constexpr double kCalm = 0.03; ///< of Ks: a column's flux part fades below such a change of flux
constexpr double kGroundLength = 0.101, kTableLength = 0.0443; ///< m
constexpr double kEvenWeight = 0.05, kNeighbour = 0.15;
constexpr double kMoveTime = 235.0; ///< s, the time the layers take to follow
constexpr double kMinSlope = 0.05;  ///< smallest suction range of a layer over its thickness
constexpr int kMaxMoves = 3000;     ///< a guard: thin layers a metre away take hundreds
constexpr int kNewton = 40;
constexpr double kFollows =
    0.7; ///< a table movement that halving the piece leaves above this is sudden
constexpr double kShortest = 0.1;  ///< s, shortest piece of an update
constexpr double kFills = 1.0;     ///< s, shortest piece whose rise has to be solved with storage
constexpr double kStanding = 60.0; ///< s, longest piece solveStanding may take
constexpr double kFirst = 60.0;    ///< s, first piece of an update that brings water to the ground
constexpr double kRest = 4.01;     ///< a rest this many times the last piece is taken in one
constexpr double kMissMoving = 1e-6, kMissMoved = 1e-8; ///< saturation the head search may miss
constexpr double kStill = 0.02; ///< layers this close to their place (of a thickness) stay

/// The integrals from 0 to a suction of the effective saturation and of the relative conductivity,
/// over the law's own length, by cubic interpolation; with their derivatives. The nodes divide
/// each doubling of the suction evenly, so a value's leading bits are its place in the table.
class Integrals {
public:
    explicit Integrals(const soil::Params& p) : law_(dimensionless(p)) {
        node_.resize(kCount + 1);
        for (int i = 0; i <= kCount; ++i) {
            Node& n = node_[i];
            n.x = place(i);
            n.per = 1.0 / (place(i + 1) - n.x);
            const soil::Curve c = soil::curve(law_, n.x);
            n.rate[0] = c.Se;
            n.rate[1] = c.Kr;
            n.sum[0] = n.sum[1] = n.x;
            if (i == 0)
                continue;
            const Node& was = node_[i - 1];
            const double wide = n.x - was.x, mid = 0.5 * (n.x + was.x),
                         off = 0.5 * wide * 0.7745966692414834;
            double sum[2] = {was.sum[0], was.sum[1]};
            for (int g = -1; g <= 1; ++g) {
                const soil::Curve at = soil::curve(law_, mid + g * off);
                const double w = (g ? 5.0 : 8.0) / 18.0 * wide;
                sum[0] += w * at.Se;
                sum[1] += w * at.Kr;
            }
            n.sum[0] = sum[0];
            n.sum[1] = sum[1];
        }
    }
    bool fits(const soil::Params& p) const {
        const soil::Params q = dimensionless(p);
        return q.law == law_.law && q.vg_n == law_.vg_n && q.vg_L == law_.vg_L &&
               q.lambda == law_.lambda;
    }
    static double length(const soil::Params& p) {
        return p.law == SoilChar::BROOKS_COREY ? std::max(p.psi_b, 1.0e-6)
                                               : 1.0 / std::max(p.alpha, 1.0e-9);
    }
    struct Value {
        double sum, rate;
    };
    /// kind = 0: saturation, 1: conductivity.
    Value at(int kind, double x) const {
        if (x <= node_.front().x)
            return {x, 1.0};
        x = std::min(x, node_.back().x);
        const int i = std::min(static_cast<int>((std::bit_cast<std::int64_t>(x) >> kShift) - kBase),
                               kCount - 1);
        const Node &a = node_[i], &b = node_[i + 1];
        const double wide = b.x - a.x, s = (x - a.x) * a.per, s2 = s * s, s3 = s2 * s;
        const double rise = b.sum[kind] - a.sum[kind];
        const double da = a.rate[kind] * wide, db = b.rate[kind] * wide;
        return {
            a.sum[kind] + rise * (3.0 * s2 - 2.0 * s3) + da * (s3 - 2.0 * s2 + s) + db * (s3 - s2),
            (6.0 * rise * (s - s2) + da * (3.0 * s2 - 4.0 * s + 1.0) + db * (3.0 * s2 - 2.0 * s)) *
                a.per};
    }

    /// The saturation and its derivative.
    Value saturation(double x) const {
        if (x <= node_.front().x)
            return {1.0, 0.0};
        x = std::min(x, node_.back().x);
        const int i = std::min(static_cast<int>((std::bit_cast<std::int64_t>(x) >> kShift) - kBase),
                               kCount - 1);
        const Node &a = node_[i], &b = node_[i + 1];
        const double s = (x - a.x) * a.per, rise = (b.sum[0] - a.sum[0]) * a.per, da = a.rate[0],
                     db = b.rate[0];
        return {6.0 * rise * (s - s * s) + da * (3.0 * s * s - 4.0 * s + 1.0) +
                    db * (3.0 * s * s - 2.0 * s),
                (6.0 * rise * (1.0 - 2.0 * s) + da * (6.0 * s - 4.0) + db * (6.0 * s - 2.0)) *
                    a.per};
    }

private:
    struct Node {
        double x, per, sum[2], rate[2]; ///< place, 1/width, both integrals and what they integrate
    };
    static constexpr int kDoublings = 53, kParts = 64, kCount = kDoublings * kParts;
    static constexpr int kShift = 52 - 6;                                     ///< 64 = 2^6 parts
    static constexpr std::int64_t kBase = (std::int64_t{1023} - 33) * kParts; ///< from 2^-33
    static double place(int i) { return std::bit_cast<double>((kBase + i) << kShift); }
    static soil::Params dimensionless(const soil::Params& p) {
        soil::Params q = p;
        q.Ks = q.alpha = q.psi_b = 1.0;
        q.theta_s = 1.0;
        q.theta_r = 0.0;
        return q;
    }
    soil::Params law_;
    std::vector<Node> node_;
};

/// One soil's functions of pressure head u (m, > 0 below a table) in units of Ks.
struct Soil {
    const soil::Params* law;
    const Integrals* t;
    double length, Ks, low, span;
    double entry; ///< suction a full soil can hold (Brooks-Corey air entry)

    explicit Soil(const soil::Params& p)
        : law(&p), t(&table(p)), length(Integrals::length(p)), Ks(p.Ks), low(p.theta_r),
          span(std::max(p.theta_s - p.theta_r, 1.0e-9)),
          entry(p.law == SoilChar::BROOKS_COREY ? p.psi_b : 0.0) {}
    static const Integrals& table(const soil::Params& p) {
        // A model has a few soils; the limit only bounds one that authors a law for every cell.
        static thread_local std::vector<Integrals> tables;
        static thread_local std::size_t last = 0;
        if (last < tables.size() && tables[last].fits(p))
            return tables[last];
        for (last = 0; last < tables.size(); ++last)
            if (tables[last].fits(p))
                return tables[last];
        if (tables.size() >= 256)
            tables.clear();
        last = tables.size();
        tables.emplace_back(p);
        return tables.back();
    }
    /// Kirchhoff potential (m) and relative conductivity.
    Integrals::Value flow(double u) const {
        const auto v = t->at(1, -u / length);
        return {-v.sum * length, v.rate};
    }
    struct Store {
        double mean, slope, wide, dry; ///< mean Se; d/du; Se at the wet and at the dry end
    };
    /// Mean effective saturation of a layer whose head spans `range` about u.
    Store store(double u, double range) const {
        const auto a = t->at(0, (-u + 0.5 * range) / length),
                   b = t->at(0, (-u - 0.5 * range) / length);
        return {(a.sum - b.sum) * length / range, (b.rate - a.rate) / range, b.rate, a.rate};
    }
    /// The head at which a point, not a layer, has the saturation `se`.
    double pointHead(double se) const { return -soil::suctionAtSaturation(*law, se); }
    double saturation(double u) const { return t->at(0, -u / length).rate; }
    /// The bottom layer: its head runs from `u` at its centre to 0 at the table, and above the
    /// centre over `range`, that of half the layer. Mean, d/du, Se at its top, mean of the lower half.
    struct Foot {
        double mean, slope, dry, lower, lower_slope;
    };
    Foot foot(double u, double range) const {
        const Store above = store(u - 0.5 * range, range);
        double lower = 1.0, lower_slope = 0.0;
        if (u < -1.0e-9) {
            const auto v = t->at(0, -u / length);
            lower = v.sum * length / -u;
            lower_slope = (v.rate - lower) / u;
        }
        return {0.5 * (above.mean + lower), 0.5 * (above.slope + lower_slope), above.dry, lower,
                lower_slope};
    }
    /// The head at which store() has the mean `se`, found from `near`. A full layer may be at any
    /// head above the one that fills it; it takes the nearest to `rest`, that over a still table.
    double head(double se, double range, double near, double rest) const {
        return find(
            [&](double u) {
                const Store s = store(u, range);
                return std::pair{s.mean, s.slope};
            },
            se, 0.5 * range, near, rest);
    }
    /// The same for foot().
    double footHead(double se, double range, double near, double rest) const {
        return find(
            [&](double u) {
                const Foot s = foot(u, range);
                return std::pair{s.mean, s.slope};
            },
            se, range, near, rest);
    }
    template <class Mean>
    double find(Mean&& mean, double se, double full, double near, double rest) const {
        const double top = full - entry;
        if (se >= 1.0 - 1.0e-12)
            return std::max(top, rest);
        double wet = top, dry = -1.0e6 * length;
        double u = std::clamp(near, dry, wet);
        for (int i = 0; i < 60; ++i) {
            const auto [held, rise] = mean(u);
            const double miss = held - se;
            if (std::fabs(miss) < 1.0e-11)
                break;
            (miss > 0.0 ? wet : dry) = u;
            const double next = rise > 0.0 ? u - miss / rise : wet + 1.0;
            // Halve in the logarithm: the bracket spans many decades of suction.
            u = next < wet && next > dry
                    ? next
                    : top + length * 1.0e-3 -
                          std::sqrt((top - wet + length * 1.0e-3) * (top - dry + length * 1.0e-3));
        }
        return u;
    }
    /// head() of every layer above the bottom one and footHead() of that, with `reach` the head
    /// range of each layer. The searches are those of find(), a step of each in turn, so that the
    /// processor works on all of them at once. `near` may be `u`; `close` is what a layer's
    /// saturation may be missed by.
    void heads(int m, const double* se, const double* reach, const double* near, const double* rest,
               double* u, double close) const {
        static thread_local std::vector<double> wet, dry;
        static thread_local std::vector<int> open;
        wet.resize(m);
        dry.resize(m);
        open.clear();
        for (int j = 0; j < m; ++j) {
            const double top = 0.5 * reach[j] - entry;
            if (se[j] >= 1.0 - 1.0e-12) {
                u[j] = std::max(top, rest[j]);
                continue;
            }
            wet[j] = top;
            dry[j] = -1.0e6 * length;
            u[j] = std::clamp(near[j], dry[j], wet[j]);
            open.push_back(j);
        }
        for (int i = 0; i < 60 && !open.empty(); ++i) {
            std::size_t left = 0;
            for (std::size_t n = 0; n < open.size(); ++n) {
                const int j = open[n];
                double held, rise;
                if (j + 1 < m) {
                    const Store at = store(u[j], reach[j]);
                    held = at.mean, rise = at.slope;
                } else {
                    const Foot at = foot(u[j], 0.5 * reach[j]);
                    held = at.mean, rise = at.slope;
                }
                const double miss = held - se[j];
                if (std::fabs(miss) < close)
                    continue;
                (miss > 0.0 ? wet[j] : dry[j]) = u[j];
                const double top = 0.5 * reach[j] - entry;
                const double next = rise > 0.0 ? u[j] - miss / rise : wet[j] + 1.0;
                u[j] = next < wet[j] && next > dry[j]
                           ? next
                           : top + length * 1.0e-3 -
                                 std::sqrt((top - wet[j] + length * 1.0e-3) *
                                           (top - dry[j] + length * 1.0e-3));
                open[left++] = j;
            }
            open.resize(left);
        }
    }
};

/// Integral-mean conductivity between two heads, given their potentials.
double between(double u, double v, const Integrals::Value& a, const Integrals::Value& b) {
    return std::fabs(u - v) > 1.0e-6 ? (a.sum - b.sum) / (u - v) : 0.5 * (a.rate + b.rate);
}

/// Working arrays of one column, per thread.
struct Work {
    std::vector<double> z, water, u, sat, rho, smooth, near, goal, moved; // moveLayers
    std::vector<double> w0, at, nearer, carry, carry_up, carry_dn, carry_L, stretch, flux, res, up,
        dn, dL, store, trial, start, first; // the solve
    std::vector<double> lower, diag, upper, r1, r2;
    std::vector<double> se, reach, rest, guess;                           // Soil::heads
    std::vector<double> head, head_was, miss, low, mid, high, step, gain; // solveStanding
    std::vector<Integrals::Value> flow;
};
Work& work() {
    static thread_local Work w;
    return w;
}

/// Head range of layer j over its thickness, from the neighbours' heads.
void layerSlopes(const std::vector<double>& z, const std::vector<double>& u, double* slope) {
    const int m = static_cast<int>(u.size());
    const auto c = [&](int j) { return 0.5 * (z[j] + z[j + 1]); };
    for (int j = 0; j < m; ++j) {
        const int a = j ? j - 1 : 0;
        const int b = std::min(j + 1, m - 1);
        slope[j] = std::clamp(std::fabs((u[b] - u[a]) / (c(b) - c(a))), kMinSlope, 1.0);
    }
}

/// Water content at the edge above layer j when it moves by `step`: head interpolated where the
/// soil gets wetter downward; across a wetting front, the limited line through the layer the edge
/// moves into, so that no layer gets wetter or drier than its neighbours.
double edgeContent(const Soil& s, double full, const std::vector<double>& z,
                   const std::vector<double>& w, const std::vector<double>& u, int j, double step) {
    const int m = static_cast<int>(u.size());
    const auto c = [&](int i) { return 0.5 * (z[i] + z[i + 1]); };
    const auto h = [&](int i) { return w[i] / (z[i + 1] - z[i]); };
    const double y = z[j] + 0.5 * step;
    if (u[j - 1] <= u[j])
        return s.low + s.span * s.saturation(u[j - 1] + (u[j] - u[j - 1]) * (y - c(j - 1)) /
                                                            (c(j) - c(j - 1)));
    const int k = step > 0.0 ? j : j - 1;
    const double below =
        k + 1 < m ? (h(k + 1) - h(k)) / (c(k + 1) - c(k)) : (full - h(k)) / (z[m] - c(k));
    const double above = k ? (h(k) - h(k - 1)) / (c(k) - c(k - 1)) : below;
    const double line = above * below > 0.0 ? 2.0 * above * below / (above + below) : 0.0;
    return h(k) + line * (y - c(k));
}

/// Push water a layer cannot hold to the layers above it, then what is left downward.
void holdFull(std::vector<double>& w, const std::vector<double>& z, double full) {
    const int m = static_cast<int>(w.size());
    for (int j = m - 1; j > 0; --j)
        if (const double over = w[j] - full * (z[j + 1] - z[j]); over > 0.0)
            w[j] -= over, w[j - 1] += over;
    for (int j = 0; j + 1 < m; ++j)
        if (const double over = w[j] - full * (z[j + 1] - z[j]); over > 0.0)
            w[j] -= over, w[j + 1] += over;
}

} // namespace

void seedMoving(const soil::Params& p, double* theta, double* edge, double* slope, int m,
                double L) {
    const Soil s(p);
    const double a = 0.005 * m,
                 b = 0.025 * m; // about 2 cm layers at the ground, 10 cm at the table
    const auto count = [&](double z) {
        return std::log((z + a) / a) + std::log((L + b) / (L - z + b));
    };
    double above = 0.0;
    for (int j = 0; j < m; ++j) {
        double lo = above, hi = 1.0;
        for (int i = 0; j + 1 < m && i < 60; ++i) {
            const double x = 0.5 * (lo + hi);
            (count(x * L) * m < count(L) * (j + 1) ? lo : hi) = x;
        }
        edge[j] = L > 0.0 && j + 1 < m ? hi : (j + 1.0) / m;
        slope[j] = 1.0;
        const double d = std::max(edge[j] - above, 1.0e-12) * std::max(L, 1.0e-9);
        theta[j] = s.low + s.span * s.store(-L * (1.0 - 0.5 * (above + edge[j])), d).mean;
        above = edge[j];
    }
}

/// Move the layers of a column of fixed length toward where they are needed, carrying the water
/// with them (its sum is kept to roundoff). `offered` is the water (m) offered to the ground
/// over the step `dt` (s).
static void moveLayers(const soil::Params& p, double* theta, double* edge, double* slope, int m,
                       double L, double dt, double offered) {
    const Soil s(p);
    Work& k = work();
    k.z.assign(m + 1, 0.0);
    for (auto* v : {&k.water, &k.u, &k.sat, &k.rho, &k.smooth})
        v->resize(m);
    k.flux.resize(m + 1);
    k.goal.resize(m + 1);
    k.flow.resize(m);
    for (auto* v : {&k.se, &k.reach, &k.rest, &k.guess})
        v->resize(m);
    const auto heads = [&](bool first, double close) {
        for (int j = 0; j < m; ++j) {
            const double d = k.z[j + 1] - k.z[j];
            k.se[j] = std::clamp((k.water[j] / d - s.low) / s.span, 1.0e-6, 1.0);
            k.reach[j] = slope[j] * d;
            k.rest[j] = 0.5 * (k.z[j] + k.z[j + 1]) - L;
        }
        if (first) {
            soil::suctionAtSaturationBatch(p, k.se.data(), m, k.guess.data());
            for (int j = 0; j < m; ++j)
                k.guess[j] = -k.guess[j];
        }
        s.heads(m, k.se.data(), k.reach.data(), first ? k.guess.data() : k.u.data(), k.rest.data(),
                k.u.data(), close);
    };
    for (int j = 0; j < m; ++j) {
        k.z[j + 1] = edge[j] * L;
        k.water[j] = theta[j] * (k.z[j + 1] - k.z[j]);
    }
    heads(true, kMissMoved);
    const auto c = [&](int j) { return 0.5 * (k.z[j] + k.z[j + 1]); };
    // Where the layers should be: a density with a part for the share of the flux change in a
    // layer, one for the change of water content across it, and one each for ground and table.
    for (int j = 0; j < m; ++j)
        k.flow[j] = s.flow(k.u[j]);
    const Integrals::Value table{0.0, 1.0};
    const double wet = std::min(k.u[0], 0.0);
    k.flux[0] = std::min(offered / dt,
                         s.Ks * (between(0.0, wet, table, s.flow(wet)) - k.flow[0].sum / c(0)));
    for (int j = 1; j < m; ++j)
        k.flux[j] = s.Ks * (between(k.u[j - 1], k.u[j], k.flow[j - 1], k.flow[j]) +
                            (k.flow[j - 1].sum - k.flow[j].sum) / (c(j) - c(j - 1)));
    k.flux[m] = s.Ks * (between(k.u[m - 1], 0.0, k.flow[m - 1], table) +
                        k.flow[m - 1].sum / (L - c(m - 1)));
    double change = 0.0;
    for (int j = 0; j < m; ++j) {
        change += std::fabs(k.flux[j] - k.flux[j + 1]);
        k.sat[j] = (k.water[j] / (k.z[j + 1] - k.z[j]) - s.low) / s.span;
    }
    const double flux = kFluxWeight / std::max(change + kCalm * s.Ks, 1.0e-12);
    const double ground = kGroundWeight / std::log((L + kGroundLength) / kGroundLength),
                 foot = kTableWeight / std::log((L + kTableLength) / kTableLength);
    for (int j = 0; j < m; ++j) {
        const double d = k.z[j + 1] - k.z[j];
        const double bend =
            0.5 * ((j ? std::fabs(k.sat[j] - k.sat[j - 1]) : 0.0) +
                   (j + 1 < m ? std::fabs(k.sat[j + 1] - k.sat[j]) : 2.0 * (1.0 - k.sat[j])));
        k.rho[j] = (flux * std::fabs(k.flux[j] - k.flux[j + 1]) + kBendWeight * bend +
                    ground * std::log((k.z[j + 1] + kGroundLength) / (k.z[j] + kGroundLength)) +
                    foot * std::log((L - k.z[j] + kTableLength) / (L - k.z[j + 1] + kTableLength)) +
                    kEvenWeight * d / L) /
                   d;
    }
    double total = 0.0;
    k.near.resize(m);
    k.near[0] = 1.0;
    for (int i = 1; i < m; ++i)
        k.near[i] = k.near[i - 1] * kNeighbour;
    for (int j = 0; j < m; ++j) {
        double a = 0.0, b = 0.0;
        for (int i = 0; i < m; ++i) {
            const double c1 = k.near[std::abs(i - j)];
            a += c1 * k.rho[i];
            b += c1;
        }
        k.smooth[j] = a / b;
        total += k.smooth[j] * (k.z[j + 1] - k.z[j]);
    }
    const double part = 1.0 - std::exp(-dt / kMoveTime);
    double before = 0.0;
    bool still = true;
    k.goal[0] = 0.0;
    k.goal[m] = L;
    for (int j = 1, i = 0; j < m; ++j) {
        const double want = total * j / m;
        while (i + 1 < m && before + k.smooth[i] * (k.z[i + 1] - k.z[i]) < want) {
            before += k.smooth[i] * (k.z[i + 1] - k.z[i]);
            ++i;
        }
        k.goal[j] = k.z[j] + part * (k.z[i] + (want - before) / k.smooth[i] - k.z[j]);
        still = still && std::fabs(k.goal[j] - k.z[j]) <
                             kStill * std::min(k.z[j + 1] - k.z[j], k.z[j] - k.z[j - 1]);
    }
    if (!still) {
        // As many moves of at most a quarter of a layer as it takes.
        for (int it = 0; it < kMaxMoves; ++it) {
            double share = 1.0;
            for (int j = 1; j < m; ++j) {
                const double go = k.goal[j] - k.z[j];
                const double room = 0.25 * (go > 0.0 ? k.z[j + 1] - k.z[j] : k.z[j] - k.z[j - 1]);
                if (std::fabs(go) > room)
                    share = std::min(share, room / std::fabs(go));
            }
            k.moved = k.water;
            for (int j = 1; j < m; ++j) {
                const double step = share * (k.goal[j] - k.z[j]);
                const double q = step * edgeContent(s, p.theta_s, k.z, k.water, k.u, j, step);
                k.moved[j - 1] += q;
                k.moved[j] -= q;
            }
            for (int j = 1; j < m; ++j)
                k.z[j] += share * (k.goal[j] - k.z[j]);
            k.water = k.moved;
            holdFull(k.water, k.z, p.theta_s);
            heads(false, share == 1.0 ? kMissMoved : kMissMoving);
            if (share == 1.0)
                break;
        }
        for (int j = 0; j < m; ++j) {
            edge[j] = j + 1 < m ? k.z[j + 1] / L : 1.0;
            theta[j] = k.water[j] / (k.z[j + 1] - k.z[j]);
        }
    }
    layerSlopes(k.z, k.u, slope);
}

namespace {
/// The state one piece of the step starts from and ends with.
struct Column {
    double L, pond;
    double accepted = 0.0;          ///< intake summed over pieces, m
    double below = 0.0, lost = 0.0; ///< table flux and deep loss summed over pieces, m
    bool limited = false;
    double rate = 0.0; ///< last intake, m/s
    double pull = 0.0, ref = 0.0,
           left = 0.0; ///< outflow = given + pull (table - ref); its last value
    int solves = 0, iterations = 0;
};
} // namespace

/// solvePiece() for a table that moves far on little water: the layers stay where they are and the
/// head at the old table is the last unknown. Below it the soil stands in hydrostatic balance, so
/// that head is also how far the table falls, and a head above zero means that it rose. Nothing is
/// carried across the layers' edges, and all that is stored rises with the heads. With `fills` a
/// table that rises fills what soil in hydrostatic balance lacks over that height, as one that
/// falls drains it; that holds within the bottom layer, and false is returned beyond it.
static bool solveStanding(const Soil& s, double full, double* edge, double* slope, int m, double zs,
                          double h, double offered, double et, double given_below, Column& c,
                          bool fills) {
    double below = given_below;
    Work& k = work();
    const double L = c.L;
    k.z[0] = 0.0;
    for (int j = 0; j < m; ++j)
        k.z[j + 1] = edge[j] * L;
    const auto thick = [&](int j) { return k.z[j + 1] - k.z[j]; };
    const auto centre = [&](int j) { return j < m ? 0.5 * (k.z[j] + k.z[j + 1]) : L; };
    for (auto* v : {&k.head, &k.head_was, &k.miss, &k.low, &k.mid, &k.high, &k.step, &k.gain})
        v->assign(m + 1, 0.0);
    std::copy(k.first.begin(), k.first.begin() + m, k.head.begin());
    k.flux.resize(m + 1);
    enum Ground { all, pond, none };
    double drive = 0.0;
    bool given = false; // the base's head is given, and k.miss[m] left out of the balance
    double excess = 0.0;
    // Mean saturation of layer j and its derivatives by its own head and, at the bottom, the base's.
    struct Held {
        double mean, own, base;
    };
    const auto held = [&](int j, double u, double base) -> Held {
        if (j + 1 < m) {
            const auto at = s.store(u, slope[j] * thick(j));
            return {at.mean, at.slope, 0.0};
        }
        const double range = 0.5 * slope[j] * thick(j);
        const auto above = s.store(u - 0.5 * range, range);
        const auto a = s.t->at(0, -u / s.length), b = s.t->at(0, -base / s.length);
        double lower = 0.5 * (a.rate + b.rate), by_u = 0.0, by_base = 0.0;
        if (std::fabs(u - base) > 1.0e-7) {
            lower = (a.sum - b.sum) * s.length / (base - u);
            by_u = (lower - a.rate) / (base - u);
            by_base = (b.rate - lower) / (base - u);
        }
        return {0.5 * (above.mean + lower), 0.5 * (above.slope + by_u), 0.5 * by_base};
    };
    const auto evaluate = [&](Ground g) {
        k.flow.resize(m + 1);
        for (int j = 0; j <= m; ++j)
            k.flow[j] = s.flow(k.head[j]);
        std::fill(k.low.begin(), k.low.end(), 0.0);
        std::fill(k.high.begin(), k.high.end(), 0.0);
        const double u0 = k.head[0], pot = k.flow[0].sum, a = s.Ks / centre(0);
        const double mean = u0 < -1.0e-6 ? pot / u0 : 1.0;
        const double mean_u = u0 < -1.0e-6 ? (k.flow[0].rate - mean) / u0 : 0.0;
        drive = s.Ks * mean + a * (c.pond - pot);
        double by_u0 = 0.0;
        k.flux[0] = g == all ? offered : 0.0;
        if (g == pond) {
            k.flux[0] = (s.Ks * mean + a * (c.pond + offered * h - pot)) / (1.0 + a * h);
            by_u0 = (s.Ks * mean_u - a * k.flow[0].rate) / (1.0 + a * h);
        }
        k.flux[0] -= et;
        for (int j = 0; j < m; ++j) {
            const Held at = held(j, k.head[j], k.head[m]);
            const double d = thick(j);
            k.miss[j] = (s.low + s.span * at.mean) * d - k.water[j] - (j ? 0.0 : h * k.flux[0]);
            k.mid[j] = s.span * at.own * d + 1.0e-13;
            k.gain[j] = at.own;
            if (j + 1 == m)
                k.high[j] = s.span * at.base * d;
        }
        k.mid[0] -= h * by_u0;
        const double base = k.head[m], x = fills ? std::fabs(base) : std::max(0.0, -base);
        below = given_below + c.pull * (zs - L + base - c.ref);
        const auto sat = s.t->at(0, x / s.length);
        k.miss[m] = std::copysign(s.span * (x - sat.sum * s.length), base) + h * below;
        k.mid[m] = s.span * (1.0 - sat.rate) + 1.0e-13 + h * c.pull;
        for (int j = 1; j <= m; ++j) {
            const double u = k.head[j - 1], v = k.head[j], run = centre(j) - centre(j - 1);
            const auto &A = k.flow[j - 1], &B = k.flow[j];
            const double kf = between(u, v, A, B);
            const bool apart = std::fabs(u - v) > 1.0e-6;
            const double up = s.Ks * ((apart ? (A.rate - kf) / (u - v) : 0.0) + A.rate / run),
                         dn = s.Ks * ((apart ? (kf - B.rate) / (u - v) : 0.0) - B.rate / run);
            k.flux[j] = s.Ks * (kf + (A.sum - B.sum) / run);
            k.miss[j - 1] += h * k.flux[j];
            k.miss[j] -= h * k.flux[j];
            k.mid[j - 1] += h * up;
            k.high[j - 1] += h * dn;
            k.low[j] -= h * up;
            k.mid[j] -= h * dn;
        }
        excess = k.miss[m];
        if (given)
            k.miss[m] = k.low[m] = 0.0, k.mid[m] = 1.0;
        double worst = 0.0;
        for (int j = 0; j <= m; ++j)
            worst = std::max(worst, std::fabs(k.miss[j]));
        return worst;
    };
    const auto newton = [&](Ground g) {
        double merit = evaluate(g);
        ++c.solves;
        for (int it = 0; it < 2 * kNewton && merit > 1.0e-10; ++it) {
            ++c.iterations;
            for (int j = 1; j <= m; ++j) {
                const double f = k.low[j] / k.mid[j - 1];
                k.mid[j] -= f * k.high[j - 1];
                k.miss[j] -= f * k.miss[j - 1];
            }
            for (int j = m; j >= 0; --j)
                k.step[j] = (-k.miss[j] - (j < m ? k.high[j] * k.step[j + 1] : 0.0)) / k.mid[j];
            k.head_was = k.head;
            // A nearly full layer holds almost the same water over a wide range of heads: its step
            // in head can be far too long. It then goes to the head that holds the water meant.
            for (int j = 0; j < m; ++j) {
                if (!(k.step[j] < -1.0e-6))
                    continue;
                const double base = k.head_was[m], range = slope[j] * thick(j);
                const double se = held(j, k.head_was[j], base).mean + k.gain[j] * k.step[j];
                if (j + 1 < m && se > 1.0e-6 && se < 1.0 - 1.0e-12)
                    k.step[j] = std::max(k.step[j],
                                         s.head(se, range, k.head_was[j], -1.0e30) - k.head_was[j]);
            }
            const double was = merit;
            bool better = false;
            for (int half = 0; half < 12 && !better; ++half) {
                for (int j = 0; j <= m; ++j)
                    k.head[j] = k.head_was[j] + std::ldexp(k.step[j], -half);
                merit = evaluate(g);
                better = merit < was;
            }
            if (!better || !std::isfinite(merit))
                return was < 1.0e-9;
        }
        return merit <= 1.0e-10;
    };
    const auto start = [&] {
        std::copy(k.first.begin(), k.first.begin() + m, k.head.begin());
        k.head[m] = 0.0;
    };
    // Heads for ground condition `g`. At the table the soil is full, and from there the first step
    // says nothing about how far the head falls: start where the water asked for is released.
    const auto solve = [&](Ground g) {
        given = false;
        start();
        evaluate(g);
        const double ask = excess;
        if (ask > 0.0 || fills) {
            double x = s.length * 1.0e-3;
            for (int i = 0; i < 60; ++i) {
                const auto sat = s.t->at(0, x / s.length);
                const double gives = s.span * (x - sat.sum * s.length);
                if (gives > 0.5 * std::fabs(ask))
                    break;
                x *= 1.5;
            }
            k.head[m] = ask > 0.0 ? -x : x;
        }
        if (newton(g))
            return true;
        // The balance at the base rises with its head: bracket that, the column solved at each.
        given = true;
        start();
        const auto at = [&](double base, bool& ok) {
            k.head[m] = base;
            ok = newton(g);
            return excess;
        };
        bool ok = true;
        double a = 0.0, fa = at(a, ok), b = a, fb = fa, reach = 1.0e-4;
        for (int i = 0; ok && i < 24 && fa * fb > 0.0; ++i, reach *= 2.0) {
            a = b;
            fa = fb;
            b += fa > 0.0 ? -reach : reach;
            fb = at(b, ok);
        }
        ok = ok && fa * fb <= 0.0;
        for (int i = 0; ok && i < 80 && std::fabs(fb) > 1.0e-10 && std::fabs(b - a) > 1.0e-10;
             ++i) {
            const double x = i % 3 == 2 ? 0.5 * (a + b) : (fa * b - fb * a) / (fa - fb);
            const double fx = at(x, ok);
            if (fa * fx > 0.0) {
                a = x;
                fa = fx;
                std::swap(a, b); // b is the newest
                std::swap(fa, fb);
            } else {
                b = x;
                fb = fx;
            }
        }
        return ok;
    };
    Ground ground = all;
    bool ok = solve(all) && (offered <= 0.0 || offered <= drive);
    if (!ok && offered > 0.0) {
        ground = pond;
        ok = solve(pond);
        if (ok && k.flux[0] + et < 0.0) {
            ground = none;
            ok = solve(none);
        } else if (ok && k.flux[0] + et > offered) {
            ground = all;
            ok = solve(all);
        }
    }
    if (!ok)
        return false;
    const double taken = k.flux[0] + et, base = k.head[m];
    if (fills && base > 0.5 * thick(m - 1))
        return false;
    for (int j = 0; j < m; ++j)
        k.water[j] += h * (k.flux[j] - k.flux[j + 1]);
    k.water[m - 1] += h * (k.flux[m] - below); // what the soil under the old table gave
    double table = L - base;
    int left = m; // layers above the new table
    if (base > 0.0 && !fills) {
        double z = L, u = base;
        int j = m - 1;
        for (; j >= 0 && k.head[j] > 0.0; --j)
            z = centre(j), u = k.head[j];
        if (j < 0)
            return false; // full to the ground
        table = z - (z - centre(j)) * u / (u - k.head[j]);
        // What the layers lack must fit above the table.
        double lack = 0.0;
        for (left = m; left > 1 && k.z[left - 1] >= table - 0.1 * thick(left - 2); --left)
            lack += full * thick(left - 1) - k.water[left - 1];
        lack += full * thick(left - 1) - k.water[left - 1];
        table = std::min(L, std::max(table, k.z[left - 1] + 1.05 * std::max(0.0, lack) / s.span));
        k.water[left - 1] = full * (table - k.z[left - 1]) - lack;
    } else {
        k.water[m - 1] += full * (table - L);
    }
    if (!(table >= kMovingMinLength && table < zs))
        return false;
    k.z[left] = table;
    // Halve the thickest layers until there are as many as before.
    for (; left < m; ++left) {
        int wide = 0;
        for (int j = 1; j < left; ++j)
            if (thick(j) > thick(wide))
                wide = j;
        for (int j = left; j > wide; --j)
            k.z[j + 1] = k.z[j], k.water[j] = k.water[j - 1], slope[j] = slope[j - 1];
        k.z[wide + 1] = 0.5 * (k.z[wide] + k.z[wide + 2]);
        k.water[wide] = k.water[wide + 1] = 0.5 * k.water[wide + 1];
    }
    for (int j = 0; j < m; ++j)
        edge[j] = j + 1 < m ? k.z[j + 1] / table : 1.0;
    c.L = table;
    c.accepted += taken * h;
    c.pond += (offered - taken) * h;
    c.limited = ground != all;
    c.rate = taken;
    c.left = below;
    return true;
}

/// One backward-Euler piece: heads and column length together. Work::u and Work::water hold the
/// start and, on success, the end.
static bool solvePiece(const Soil& s, double full, double* edge, double* slope, int m, double zs,
                       double h, double offered, double et, double given_below, Column& c,
                       double& moved) {
    double below = given_below;
    Work& k = work();
    const auto share = [&](int j) { return edge[j] - (j ? edge[j - 1] : 0.0); };
    const auto centre = [&](int j) { return 0.5 * (edge[j] + (j ? edge[j - 1] : 0.0)); };
    // Water carried by the edges as the column stretches. An edge near the table goes with it and
    // so does the wet soil there: its content is the mean of its own at the start and at the end,
    // and a table that moves down and up again carries nothing. At a wetting front, which stays
    // where it is, it is that of the start.
    k.z[0] = 0.0;
    for (int j = 0; j < m; ++j)
        k.z[j + 1] = edge[j] * c.L;
    for (int j = 1; j < m; ++j) {
        const double reach = 0.1 * c.L * std::min(share(j), share(j - 1));
        k.at[j] = 0.5 * (edgeContent(s, full, k.z, k.water, k.u, j, -reach) +
                         edgeContent(s, full, k.z, k.water, k.u, j, reach));
        k.nearer[j] = k.u[j - 1] <= k.u[j] ? share(j - 1) / (share(j - 1) + share(j)) : -1.0;
    }
    for (auto* v : {&k.carry, &k.carry_up, &k.carry_dn, &k.carry_L})
        (*v)[0] = (*v)[m] = 0.0;
    k.carry_L[m] = full;
    // The lower half of the bottom layer stores water of its own: what enters it at the layer's
    // centre and what leaves at the table differ by that, and its thickness is the table's place.
    const double half_foot = 0.5 * share(m - 1), centre_share = 1.0 - half_foot;
    const auto content = [&](double u) { return s.low + s.span * s.saturation(u); };
    const double foot_was =
                     (s.low +
                      s.span * s.foot(k.u[m - 1], 0.5 * slope[m - 1] * share(m - 1) * c.L).lower) *
                     half_foot * c.L,
                 content_was = content(k.u[m - 1]);
    k.start = k.first = k.u;
    enum Ground { all, pond, none };
    // `table`: the flux at the table that a column of this length and these heads would give.
    double L = c.L, merit = 0.0, table = 0.0, table_up = 0.0, table_L = 0.0, drive = 0.0;
    const auto evaluate = [&](Ground g) {
        double worst = 0.0;
        below = given_below + c.pull * (zs - L - c.ref);
        for (int j = 0; j < m; ++j)
            k.flow[j] = s.flow(k.u[j]);
        const Integrals::Value zero{0.0, 1.0};
        const double half = L * centre(0), u0 = k.u[0], pot = k.flow[0].sum;
        const double mean = u0 < -1.0e-6 ? pot / u0 : 1.0;
        const double mean_u = u0 < -1.0e-6 ? (k.flow[0].rate - mean) / u0 : 0.0;
        const double a = s.Ks / half, push = c.pond + offered * h - pot;
        drive = s.Ks * mean + a * (c.pond - pot);
        k.dn[0] = k.dL[0] = 0.0;
        if (g == pond) {
            k.flux[0] = (s.Ks * mean + a * push) / (1.0 + a * h);
            k.dn[0] = (s.Ks * mean_u - a * k.flow[0].rate) / (1.0 + a * h);
            k.dL[0] = a / L * (k.flux[0] * h - push) / (1.0 + a * h);
        } else {
            k.flux[0] = g == all ? offered : 0.0;
        }
        k.flux[0] -= et;
        const auto face = [&](int j) {
            const bool last = j == m;
            const double u = k.u[j - 1], v = last ? 0.0 : k.u[j];
            const auto &A = k.flow[j - 1], &B = last ? zero : k.flow[j];
            const double run = L * ((last ? 1.0 : centre(j)) - centre(j - 1));
            const double kf = between(u, v, A, B), pull = (A.sum - B.sum) / run;
            const bool apart = std::fabs(u - v) > 1.0e-6;
            k.up[j] = s.Ks * ((apart ? (A.rate - kf) / (u - v) : 0.0) + A.rate / run);
            if (!last)
                k.dn[j] = s.Ks * ((apart ? (kf - B.rate) / (u - v) : 0.0) - B.rate / run);
            k.dL[j] = -s.Ks * pull / L;
            return s.Ks * (kf + pull);
        };
        for (int j = 1; j < m; ++j)
            k.flux[j] = face(j);
        const double u = k.u[m - 1], dl = L - c.L, d_foot = share(m - 1) * L;
        const auto ft = s.foot(u, 0.5 * slope[m - 1] * d_foot);
        const double at_centre = 0.5 * (content_was + content(u)),
                     lower = s.low + s.span * ft.lower;
        const double kept =
            lower * half_foot * L - foot_was - dl * (full - centre_share * at_centre);
        const double bit = 1.0e-4 * s.length,
                     rise = 0.5 * (content(u + bit) - content(u - bit)) / (2.0 * bit);
        table = face(m) - kept / h;
        table_up =
            k.up[m] - (s.span * ft.lower_slope * half_foot * L + dl * centre_share * rise) / h;
        table_L = k.dL[m] - (lower * half_foot - full + centre_share * at_centre) / h;
        k.up[m] = table_up;
        k.dL[m] = table_L;
        k.flux[m] = below;
        for (int j = 1; j < m; ++j) {
            const double e = edge[j - 1], part = k.nearer[j];
            double mean = k.at[j], rate = 0.0;
            if (part >= 0.0) {
                const auto v =
                    s.t->saturation(-(k.u[j - 1] + part * (k.u[j] - k.u[j - 1])) / s.length);
                mean = 0.5 * (k.at[j] + s.low + s.span * v.sum);
                rate = -0.5 * s.span * v.rate / s.length;
            }
            k.carry[j] = dl * e * mean;
            k.carry_L[j] = e * mean;
            k.carry_up[j] = dl * e * rate * (1.0 - part);
            k.carry_dn[j] = dl * e * rate * part;
        }
        k.carry[m] = dl * full;
        for (int j = 0; j < m; ++j) {
            const double d = share(j) * L;
            const auto st = j + 1 < m ? s.store(k.u[j], slope[j] * d)
                                      : Soil::Store{ft.mean, ft.slope, ft.lower, ft.dry};
            const double held = (s.low + s.span * st.mean) * d;
            k.w0[j] = k.water[j] + k.carry[j + 1] - k.carry[j];
            k.res[j] = held - k.w0[j] - h * (k.flux[j] - k.flux[j + 1]);
            k.store[j] = s.span * st.slope * d;
            k.stretch[j] = share(j) * (s.low + 0.5 * s.span * (st.wide + st.dry)) -
                           (k.carry_L[j + 1] - k.carry_L[j]) -
                           h * (k.dL[j] - (j + 1 < m ? k.dL[j + 1] : -c.pull));
            worst = std::max(worst, std::fabs(k.res[j]));
        }
        return std::max(worst, h * std::fabs(table - below));
    };
    const double tolerance = 1.0e-10;
    const auto newton = [&](Ground g) {
        k.u = k.start;
        L = c.L;
        merit = evaluate(g);
        ++c.solves;
        for (int it = 0; it < kNewton && merit > tolerance; ++it) {
            ++c.iterations;
            for (int j = 0; j < m; ++j) {
                k.diag[j] = k.store[j] - h * (k.dn[j] - (j + 1 < m ? k.up[j + 1] : 0.0)) + 1.0e-13 +
                            k.carry_dn[j] - k.carry_up[j + 1];
                k.lower[j] = j ? k.carry_up[j] - h * k.up[j] : 0.0;
                k.upper[j] = j + 1 < m ? h * k.dn[j + 1] - k.carry_dn[j + 1] : 0.0;
                k.r1[j] = -k.res[j];
                k.r2[j] = k.stretch[j];
            }
            for (int j = 1; j < m; ++j) {
                const double f = k.lower[j] / k.diag[j - 1];
                k.diag[j] -= f * k.upper[j - 1];
                k.r1[j] -= f * k.r1[j - 1];
                k.r2[j] -= f * k.r2[j - 1];
            }
            for (int j = m - 1; j >= 0; --j) {
                const double n1 = j + 1 < m ? k.upper[j] * k.r1[j + 1] : 0.0;
                const double n2 = j + 1 < m ? k.upper[j] * k.r2[j + 1] : 0.0;
                k.r1[j] = (k.r1[j] - n1) / k.diag[j];
                k.r2[j] = (k.r2[j] - n2) / k.diag[j];
            }
            const double den = table_L + c.pull - table_up * k.r2[m - 1];
            const double dL = (below - table - table_up * k.r1[m - 1]) / den;
            if (!std::isfinite(dL))
                return false;
            k.trial = k.u;
            const double L_was = L, was = merit;
            bool better = false;
            for (int half = 0; half < 10 && !better; ++half) {
                const double lambda = std::ldexp(1.0, -half);
                for (int j = 0; j < m; ++j) {
                    const double most = 0.5 * (0.2 + std::fabs(k.trial[j]));
                    k.u[j] = k.trial[j] + lambda * std::clamp(k.r1[j] - dL * k.r2[j], -most, most);
                }
                L = L_was + lambda * std::clamp(dL, -0.25 * L_was, 0.25 * L_was);
                merit = evaluate(g);
                better = merit < was;
            }
            if (!better) {
                k.u = k.trial;
                L = L_was;
                merit = evaluate(g);
                return merit < 1.0e-9;
            }
        }
        return merit <= tolerance;
    };
    // All the offered water enters if the soil would take it under the pond; if not, the ground
    // is at the pond's end-of-step pressure; and water never leaves through it.
    Ground ground = all;
    const auto solve = [&] {
        ground = all;
        if (newton(all) && (offered <= 0.0 || offered <= drive))
            return true;
        if (offered <= 0.0)
            return false;
        ground = pond;
        if (!newton(pond))
            return false; // not a full soil: a shorter piece may do
        if (k.flux[0] + et >= 0.0) {
            if (k.flux[0] + et <= offered)
                return true;
            // The first attempt failed on the way, not on the ground: again from here.
            ground = all;
            k.start = k.u;
            const bool enters = newton(all);
            k.start = k.first;
            return enters;
        }
        ground = none;
        return newton(none);
    };
    if (!solve()) {
        // A sudden change below can move the table far at once, across soil that is nearly full.
        // Over a long piece that solve can leave the table almost still while the soil drains.
        if (h > kStanding)
            return false;
        const double was = c.L, foot = share(m - 1) * was;
        // Where it cannot fill what it rises into, a shorter piece can, down to kFills.
        const auto standing = [&](bool fills) {
            return solveStanding(s, full, edge, slope, m, zs, h, offered, et, given_below, c,
                                 fills);
        };
        if (!standing(true) && (h > kFills || !standing(false)))
            return false;
        const double shift = std::fabs(c.L - was);
        if (shift > std::max(0.01, 0.3 * foot) && shift < kFollows * moved) {
            moved = shift;
            return false;
        }
        return true;
    }
    const double shift = std::fabs(L - c.L), foot = share(m - 1) * c.L;
    if (!(L >= kMovingMinLength && L < zs))
        return false;
    // Follow the table in shorter pieces while that shortens its movement. Where the soil above
    // is nearly full the table moves far on almost no water, however short the piece.
    if (shift > std::max(0.01, 0.3 * foot) && shift < kFollows * moved) {
        moved = shift;
        return false;
    }
    const double taken = k.flux[0] + et;
    for (int j = 0; j < m; ++j)
        k.water[j] = k.w0[j] + h * (k.flux[j] - k.flux[j + 1]);
    c.L = L;
    c.accepted += taken * h;
    c.pond += (offered - taken) * h;
    c.limited = ground != all;
    c.rate = taken;
    c.left = below;
    return true;
}

bool advanceMoving(const soil::Params& p, double* theta, double* edge, double* slope, int m,
                   double zs, double external, double& deep, ColumnStep& st, double& table) {
    if (!(st.L_old >= kMovingMinLength) || !(st.dt > 0.0))
        return false;
    const Soil s(p);
    Work& k = work();
    k.z.assign(m + 1, 0.0);
    for (auto* v : {&k.water, &k.u, &k.w0, &k.res, &k.store, &k.stretch, &k.lower, &k.diag,
                    &k.upper, &k.r1, &k.r2, &k.start, &k.trial})
        v->resize(m);
    for (auto* v : {&k.at, &k.nearer, &k.carry, &k.carry_up, &k.carry_dn, &k.carry_L, &k.flux,
                    &k.up, &k.dn, &k.dL})
        v->resize(m + 1);
    k.flow.resize(m);
    const auto topHead = [&](double L) {
        const double d = edge[0] * L;
        const double se = std::clamp((theta[0] - s.low) / s.span, 1.0e-6, 1.0);
        const double rest = edge[0] * L - 0.5 * d - L;
        return m > 1 ? s.head(se, slope[0] * d, s.pointHead(se), rest)
                     : s.footHead(se, 0.5 * slope[0] * d, s.pointHead(se), rest);
    };
    // Evaporation at the top layer's starting suction, as in the graded column.
    const double stress = soil::feddesStress(std::max(0.0, -topHead(st.L_old)), st.wilting_suction);
    const double et = std::min(std::max(st.q_et, 0.0) * stress,
                               std::max(theta[0] - s.low, 0.0) * edge[0] * st.L_old / st.dt);
    const double offered = std::max(st.q_in, 0.0), steady = -external / st.dt;
    const double thickness = zs - st.L_old;
    static thread_local std::vector<double> first, kept; // theta, edge, slope
    const auto save = [&](std::vector<double>& to) {
        to.assign(theta, theta + m);
        to.insert(to.end(), edge, edge + m);
        to.insert(to.end(), slope, slope + m);
    };
    const auto load = [&](const std::vector<double>& from) {
        std::copy_n(from.data(), m, theta);
        std::copy_n(from.data() + m, m, edge);
        std::copy_n(from.data() + 2 * m, m, slope);
    };
    save(first);
    // The update in pieces, as long as the solve converges and the table stays near its layers.
    Column c{st.L_old, std::max(st.pond, 0.0)};
    c.pull = st.table_pull;
    c.ref = st.table_ref;
    constexpr double far = 1.0e30;
    // Dry weather leaves thick layers at the ground, and water reaching them needs short pieces to
    // start with: in one long piece a coarse layer takes in less than half of what the soil would.
    const bool wets = offered > 0.0 || c.pond > 0.0;
    double done = 0.0, h = wets ? std::min(st.dt, kFirst) : st.dt, moved = far;
    while (done < st.dt) {
        const bool last = h >= st.dt - done;
        const double step = last ? st.dt - done : h;
        save(kept);
        const Column before = c;
        const double loss = thickness > 0.0 ? deep * (zs - c.L) / thickness : 0.0;
        const double below = steady + loss;
        // Only the offered water can enter; counting the pond gathers the layers at the ground.
        moveLayers(p, theta, edge, slope, m, c.L, step, offered * step);
        for (int j = 0; j < m; ++j) {
            const double d = (edge[j] - (j ? edge[j - 1] : 0.0)) * c.L;
            k.water[j] = theta[j] * (edge[j] - (j ? edge[j - 1] : 0.0)) * c.L;
            k.se[j] = std::clamp((theta[j] - s.low) / s.span, 1.0e-6, 1.0);
            k.reach[j] = slope[j] * d;
            k.rest[j] = edge[j] * c.L - 0.5 * d - c.L;
        }
        s.heads(m, k.se.data(), k.reach.data(), k.u.data(), k.rest.data(), k.u.data(), kMissMoved);
        bool ok = solvePiece(s, p.theta_s, edge, slope, m, zs, step, offered, et, below, c, moved);
        for (int j = 0; ok && j < m; ++j) {
            k.z[j + 1] = edge[j] * c.L;
            ok = k.water[j] >= s.low * (k.z[j + 1] - k.z[j]);
        }
        if (ok) {
            holdFull(k.water, k.z, p.theta_s);
            // A column filled to the ground hands what it cannot hold back to the pond.
            const double over = std::max(0.0, k.water[m - 1] - p.theta_s * (k.z[m] - k.z[m - 1]));
            ok = over <= std::max(0.0, c.accepted);
            c.accepted -= over;
            c.pond += over;
            k.water[m - 1] -= over;
        }
        if (!ok) {
            const int solves = c.solves, iterations = c.iterations;
            load(kept);
            c = before;
            c.solves = solves;
            c.iterations = iterations;
            h = 0.5 * step;
            if (h < kShortest) {
                load(first);
                return false;
            }
            continue;
        }
        for (int j = 0; j < m; ++j)
            theta[j] = std::min(p.theta_s, k.water[j] / (k.z[j + 1] - k.z[j]));
        moved = far;
        c.below += c.left * step;
        c.lost += loss * step;
        done = last ? st.dt : done + step;
        h = 2.0 * step;
        if (wets && st.dt - done <= kRest * step)
            h = st.dt - done;
    }
    st.L_new = c.L;
    st.et_stress = stress;
    st.et_taken = et;
    st.f_top = std::min(offered, std::max(0.0, c.accepted / st.dt));
    st.rejected = offered - st.f_top;
    deep = c.lost / st.dt;
    st.external = c.lost - c.below;
    st.table_flux = c.below / st.dt;
    st.f_bot = st.table_flux - p.theta_s * (c.L - st.L_old) / st.dt;
    st.overflow_to_sat = st.deficit_from_sat = 0.0;
    st.ground_rate = c.limited && st.rejected > 1.0e-12 * offered ? std::max(0.0, c.rate) : -1.0;
    st.theta_bot = theta[m - 1];
    st.implicit_solves = c.solves;
    st.newton_iterations = c.iterations;
    table = zs - c.L;
    return true;
}

} // namespace openswmm::twoD::sigma
