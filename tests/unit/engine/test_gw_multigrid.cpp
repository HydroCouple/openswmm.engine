// SPDX-License-Identifier: Apache-2.0
// The multigrid preconditioner of GW_SOLVER IMPLICIT on made-up aquifers: 5 m squares, 3 m of
// saturated soil that yields 20 % of its volume.
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <random>
#include <vector>
#include "2d/subsurface/GwMultigrid.hpp"

namespace {
using openswmm::twoD::GwMultigrid;
using Field = std::function<double(int, int)>; // conductivity of a cell, m/s

/// (storage / dt) on the diagonal plus Darcy conductances over an n x n grid of cells `aspect`
/// times as long as they are wide.
GwMultigrid::Matrix aquifer(int n, double dt, const Field& k, double aspect = 1.) {
    GwMultigrid::Matrix m;
    m.cols = n * n;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const std::size_t first = m.col.size();
            m.col.push_back(j * n + i);
            m.val.push_back(.2 * 25. * aspect / dt);
            const int near[4][2] = {{i - 1, j}, {i + 1, j}, {i, j - 1}, {i, j + 1}};
            for (int s = 0; s < 4; ++s) {
                const auto [p, q] = near[s];
                if (p < 0 || q < 0 || p == n || q == n)
                    continue;
                const double a = k(i, j), b = k(p, q);
                const double c = 3. * 2. * a * b / (a + b) * (s < 2 ? 1. / aspect : aspect);
                m.col.push_back(q * n + p);
                m.val.push_back(-c);
                m.val[first] += c;
            }
            m.ptr.push_back(static_cast<int>(m.col.size()));
        }
    return m;
}

std::vector<double> noise(int n) {
    std::mt19937 random(1);
    std::vector<double> v(static_cast<std::size_t>(n));
    for (auto& x : v)
        x = static_cast<double>(random()) / 4294967296. - .5;
    return v;
}

double dot(const std::vector<double>& a, const std::vector<double>& b) {
    double sum = 0.;
    for (std::size_t i = 0; i < a.size(); ++i)
        sum += a[i] * b[i];
    return sum;
}

std::vector<double> times(const GwMultigrid::Matrix& a, const std::vector<double>& x) {
    std::vector<double> y(x.size(), 0.);
    for (int i = 0; i < a.rows(); ++i)
        for (int k = a.ptr[i]; k < a.ptr[i + 1]; ++k)
            y[i] += a.val[k] * x[a.col[k]];
    return y;
}

/// Conjugate gradient steps that take the residual down by 1e-9.
int steps(GwMultigrid& grids) {
    auto r = noise(grids.fine().rows());
    std::vector<double> z, p;
    grids.apply(r, z);
    p = z;
    double rz = dot(r, z);
    const double first = dot(r, r);
    int n = 0;
    for (; n < 200 && dot(r, r) > 1e-18 * first; ++n) {
        const auto q = times(grids.fine(), p);
        const double a = rz / dot(p, q);
        for (std::size_t i = 0; i < r.size(); ++i)
            r[i] -= a * q[i];
        grids.apply(r, z);
        const double next = dot(r, z);
        for (std::size_t i = 0; i < r.size(); ++i)
            p[i] = z[i] + next / rz * p[i];
        rz = next;
    }
    return n;
}
} // namespace

TEST(GwMultigrid, TakesFewStepsWhateverTheSoil) {
    constexpr double month = 30. * 86400.;
    const auto even = [](int, int) { return 1e-3; };
    const auto board = [](int i, int j) { return (i / 8 + j / 8) % 2 ? 1e-3 : 1e-9; };
    const struct {
        const char* name;
        GwMultigrid::Matrix matrix;
        int most;
    } cases[] = {{"even gravel", aquifer(100, month, even), 14},
                 {"conductivity jumps of 1e6", aquifer(100, month, board), 14},
                 {"cells 100 times as long as wide", aquifer(100, month, even, 100.), 14},
                 {"a strong diagonal", aquifer(100, 60., even), 14}};
    for (const auto& c : cases) {
        GwMultigrid grids;
        grids.fine() = c.matrix;
        grids.build();
        // 1e-9 in 14 steps is a mean factor of 0.23 a step.
        EXPECT_LE(steps(grids), c.most) << c.name;
        EXPECT_LT(grids.complexity(), 2.2) << c.name;
    }
}

TEST(GwMultigrid, StepsDoNotGrowWithTheMesh) {
    int taken[2];
    for (int k = 0; k < 2; ++k) {
        GwMultigrid grids;
        grids.fine() = aquifer(k ? 240 : 60, 30. * 86400., [](int, int) { return 1e-3; });
        grids.build();
        taken[k] = steps(grids);
        EXPECT_GT(grids.levels(), 2);
    }
    EXPECT_LE(taken[1], taken[0] + 3); // the diagonal alone would take four times as many
}

TEST(GwMultigrid, TheCycleIsSymmetricAndPositive) {
    // Conjugate gradients need both, also after the matrix has moved on from the coarse levels.
    GwMultigrid grids;
    const auto soil = [](int i, int j) { return std::pow(10., -3 - (7 * i + 13 * j) % 7); };
    grids.fine() = aquifer(60, 86400., soil);
    grids.build();
    for (double change : {1., 1.5}) {
        for (auto& v : grids.fine().val)
            v *= change;
        for (int i = 0; i < grids.fine().rows(); i += 3)
            grids.fine().val[grids.fine().ptr[i]] *= change;
        const auto u = noise(3600);
        auto v = u;
        std::rotate(v.begin(), v.begin() + 1234, v.end());
        std::vector<double> bu, bv;
        grids.apply(u, bu);
        grids.apply(v, bv);
        EXPECT_GT(dot(u, bu), 0.);
        EXPECT_GT(dot(v, bv), 0.);
        EXPECT_NEAR(dot(u, bv), dot(v, bu), 1e-10 * std::sqrt(dot(u, bu) * dot(v, bv)));
    }
}
