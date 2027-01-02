// SPDX-License-Identifier: Apache-2.0
#include "GwMultigrid.hpp"
#include <algorithm>
#include <cmath>

namespace openswmm::twoD {
namespace {
using Matrix = GwMultigrid::Matrix;
constexpr int kDense = 100;      ///< unknowns the coarsest level is solved directly at
constexpr double kStrong = 0.08; ///< least coupling, relative to both diagonals, that is aggregated
constexpr double kTop = 2.0; ///< bound on the eigenvalues of D^-1 A where the diagonal outweighs
                             ///< its row, as on the finest level
constexpr double kLow = 0.2; ///< share of the bound the smoother reaches down to
constexpr int kDegree = 2;   ///< of the smoother's polynomial

Matrix transpose(const Matrix& a) {
    Matrix t;
    t.cols = a.rows();
    t.ptr.assign(static_cast<std::size_t>(a.cols) + 1, 0);
    for (int c : a.col)
        ++t.ptr[c + 1];
    for (int c = 0; c < a.cols; ++c)
        t.ptr[c + 1] += t.ptr[c];
    t.col.resize(a.col.size());
    t.val.resize(a.col.size());
    auto next = t.ptr;
    for (int i = 0; i < a.rows(); ++i)
        for (int k = a.ptr[i]; k < a.ptr[i + 1]; ++k) {
            t.col[next[a.col[k]]] = i;
            t.val[next[a.col[k]]++] = a.val[k];
        }
    return t;
}

/// a * b; with `square`, each row's diagonal comes first.
Matrix product(const Matrix& a, const Matrix& b, bool square) {
    Matrix c;
    c.cols = b.cols;
    c.ptr.assign(static_cast<std::size_t>(a.rows()) + 1, 0);
    std::vector<int> at(static_cast<std::size_t>(b.cols), -1);
    for (int i = 0; i < a.rows(); ++i) {
        const int begin = static_cast<int>(c.col.size());
        if (square) {
            at[i] = begin;
            c.col.push_back(i);
            c.val.push_back(0.);
        }
        for (int k = a.ptr[i]; k < a.ptr[i + 1]; ++k)
            for (int l = b.ptr[a.col[k]]; l < b.ptr[a.col[k] + 1]; ++l) {
                const int j = b.col[l];
                if (at[j] < begin) {
                    at[j] = static_cast<int>(c.col.size());
                    c.col.push_back(j);
                    c.val.push_back(0.);
                }
                c.val[at[j]] += a.val[k] * b.val[l];
            }
        c.ptr[i + 1] = static_cast<int>(c.col.size());
    }
    return c;
}

/// y = b - a x.
void residual(const Matrix& a, const std::vector<double>& b, const std::vector<double>& x,
              std::vector<double>& y) {
    const int n = a.rows();
    y.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        double sum = b[i];
        for (int k = a.ptr[i]; k < a.ptr[i + 1]; ++k)
            sum -= a.val[k] * x[a.col[k]];
        y[i] = sum;
    }
}
} // namespace

void GwMultigrid::build() {
    coarse_.clear();
    factor_.clear();
    double strong = kStrong;
    for (;;) {
        const Matrix& a = coarse_.empty() ? fine_ : coarse_.back().a;
        const double top = coarse_.empty() ? kTop : coarse_.back().top;
        const int n = a.rows();
        if (n <= kDense)
            break;
        const auto coupled = [&](int i, int k) {
            const double v = a.val[k];
            return v * v > strong * strong * a.val[a.ptr[i]] * a.val[a.ptr[a.col[k]]];
        };
        // Aggregates: a root for every row whose strong neighbours are all free, taken in row
        // order, which makes the roots a maximal set at distance three or more; what is left joins
        // a neighbour. A row with no strong coupling stays out: its diagonal rules, and the
        // smoother solves it.
        std::vector<int> group(static_cast<std::size_t>(n), -1);
        int groups = 0;
        for (int i = 0; i < n; ++i) {
            bool free = group[i] < 0, alone = true;
            for (int k = a.ptr[i] + 1; k < a.ptr[i + 1] && free; ++k)
                if (coupled(i, k)) {
                    alone = false;
                    free = group[a.col[k]] < 0;
                }
            if (!free || alone)
                continue;
            for (int k = a.ptr[i] + 1; k < a.ptr[i + 1]; ++k)
                if (coupled(i, k))
                    group[a.col[k]] = groups;
            group[i] = groups++;
        }
        const auto roots = group;
        for (int i = 0; i < n; ++i) {
            double most = 0.;
            for (int k = a.ptr[i] + 1; k < a.ptr[i + 1] && roots[i] < 0; ++k)
                if (coupled(i, k) && roots[a.col[k]] >= 0 && -a.val[k] > most) {
                    most = -a.val[k];
                    group[i] = roots[a.col[k]];
                }
        }
        if (groups == 0 || groups > n / 2)
            break;
        // Prolongation: constant on each aggregate, smoothed by one damped Jacobi step with the
        // weak couplings moved to the diagonal.
        Matrix up;
        up.cols = groups;
        up.ptr.assign(static_cast<std::size_t>(n) + 1, 0);
        std::vector<int> at(static_cast<std::size_t>(groups), -1);
        for (int i = 0; i < n; ++i) {
            const int begin = static_cast<int>(up.col.size());
            double diag = a.val[a.ptr[i]];
            for (int k = a.ptr[i] + 1; k < a.ptr[i + 1]; ++k)
                if (!coupled(i, k))
                    diag += a.val[k];
            const double w = 4. / (3. * top) / diag;
            const auto add = [&](int g, double v) {
                if (g < 0)
                    return;
                if (at[g] < begin) {
                    at[g] = static_cast<int>(up.col.size());
                    up.col.push_back(g);
                    up.val.push_back(0.);
                }
                up.val[at[g]] += v;
            };
            add(group[i], 1. - w * diag);
            for (int k = a.ptr[i] + 1; k < a.ptr[i + 1]; ++k)
                if (coupled(i, k))
                    add(group[a.col[k]], -w * a.val[k]);
            up.ptr[i + 1] = static_cast<int>(up.col.size());
        }
        Level next;
        next.down = transpose(up);
        next.a = product(next.down, product(a, up, false), true);
        next.up = std::move(up);
        next.top = 0.;
        for (int i = 0; i < groups; ++i) {
            double sum = 0.;
            for (int k = next.a.ptr[i]; k < next.a.ptr[i + 1]; ++k)
                sum += std::abs(next.a.val[k]);
            next.top = std::max(next.top, sum / next.a.val[next.a.ptr[i]]);
        }
        coarse_.push_back(std::move(next));
        strong *= .5;
    }
    const Matrix& a = coarse_.empty() ? fine_ : coarse_.back().a;
    const int n = a.rows();
    if (n > kDense)
        return; // it does not coarsen further: its diagonal rules
    factor_.assign(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0.);
    for (int i = 0; i < n; ++i) {
        for (int k = a.ptr[i]; k < a.ptr[i + 1]; ++k)
            if (a.col[k] <= i)
                factor_[i * n + a.col[k]] = a.val[k];
        for (int j = 0; j <= i; ++j) {
            double sum = factor_[i * n + j];
            for (int k = 0; k < j; ++k)
                sum -= factor_[i * n + k] * factor_[j * n + k];
            factor_[i * n + j] = i == j ? std::sqrt(sum) : sum / factor_[j * n + j];
        }
    }
}

// Chebyshev polynomial in D^-1 A on [kLow top, top], from x or from zero.
void GwMultigrid::smooth(const Matrix& a, double top, const std::vector<double>& b,
                         std::vector<double>& x, bool zero) {
    const double mid = .5 * top * (1. + kLow), half = .5 * top * (1. - kLow);
    const int n = a.rows();
    move_.assign(static_cast<std::size_t>(n), 0.);
    if (zero)
        x.assign(static_cast<std::size_t>(n), 0.);
    double rho = 0.;
    for (int step = 0; step < kDegree; ++step) {
        const double next = step == 0 ? half / mid : 1. / (2. * mid / half - rho);
        const double keep = step == 0 ? 0. : next * rho,
                     take = step == 0 ? 1. / mid : 2. * next / half;
        for (int i = 0; i < n; ++i) {
            const int first = a.ptr[i];
            double sum = b[i];
            if (step > 0 || !zero)
                for (int k = first; k < a.ptr[i + 1]; ++k)
                    sum -= a.val[k] * x[a.col[k]];
            move_[i] = keep * move_[i] + take * sum / a.val[first];
        }
        for (int i = 0; i < n; ++i)
            x[i] += move_[i];
        rho = next;
    }
}

void GwMultigrid::apply(const std::vector<double>& r, std::vector<double>& z) {
    const std::size_t depth = coarse_.size();
    const auto matrix = [&](std::size_t l) -> const Matrix& {
        return l == 0 ? fine_ : coarse_[l - 1].a;
    };
    const auto right = [&](std::size_t l) -> const std::vector<double>& {
        return l == 0 ? r : coarse_[l - 1].b;
    };
    const auto left = [&](std::size_t l) -> std::vector<double>& {
        return l == 0 ? z : coarse_[l - 1].x;
    };
    const auto top = [&](std::size_t l) { return l == 0 ? kTop : coarse_[l - 1].top; };
    for (std::size_t l = 0; l < depth; ++l) {
        smooth(matrix(l), top(l), right(l), left(l), true);
        residual(matrix(l), right(l), left(l), left_);
        auto& next = coarse_[l];
        next.b.resize(static_cast<std::size_t>(next.a.rows()));
        for (int i = 0; i < next.a.rows(); ++i) {
            double sum = 0.;
            for (int k = next.down.ptr[i]; k < next.down.ptr[i + 1]; ++k)
                sum += next.down.val[k] * left_[next.down.col[k]];
            next.b[i] = sum;
        }
    }
    auto& x = left(depth);
    if (factor_.empty())
        smooth(matrix(depth), top(depth), right(depth), x, true);
    else {
        const int n = matrix(depth).rows();
        x = right(depth);
        for (int i = 0; i < n; ++i) {
            for (int k = 0; k < i; ++k)
                x[i] -= factor_[i * n + k] * x[k];
            x[i] /= factor_[i * n + i];
        }
        for (int i = n - 1; i >= 0; --i) {
            x[i] /= factor_[i * n + i];
            for (int k = 0; k < i; ++k)
                x[k] -= factor_[i * n + k] * x[i];
        }
    }
    for (std::size_t l = depth; l-- > 0;) {
        const auto& next = coarse_[l];
        auto& to = left(l);
        for (int i = 0; i < next.up.rows(); ++i)
            for (int k = next.up.ptr[i]; k < next.up.ptr[i + 1]; ++k)
                to[i] += next.up.val[k] * next.x[next.up.col[k]];
        smooth(matrix(l), top(l), right(l), to, false);
    }
}

double GwMultigrid::complexity() const noexcept {
    double entries = static_cast<double>(fine_.col.size());
    for (const auto& level : coarse_)
        entries += static_cast<double>(level.a.col.size());
    return entries / static_cast<double>(std::max<std::size_t>(1, fine_.col.size()));
}
} // namespace openswmm::twoD
