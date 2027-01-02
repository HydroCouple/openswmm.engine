// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <vector>

namespace openswmm::twoD {
/// Smoothed aggregation multigrid for a symmetric matrix with a positive diagonal that outweighs
/// its non-positive off-diagonals, as the lateral groundwater system is. One symmetric V-cycle from
/// zero is the preconditioner of conjugate gradients (SubsurfaceSolver::solveHeads). Serial and
/// free of random choices, so the same matrix always gives the same cycle.
class GwMultigrid {
public:
    /// Compressed rows; a square matrix stores its diagonal first in each row.
    struct Matrix {
        int cols = 0;
        std::vector<int> ptr{0}, col;
        std::vector<double> val;
        int rows() const noexcept { return static_cast<int>(ptr.size()) - 1; }
    };
    /// The matrix the next cycles are for. Its values may be changed in place between cycles; the
    /// coarse levels then stay those of the last build(), which only costs iterations.
    Matrix& fine() noexcept { return fine_; }
    /// Coarse levels for fine() as it is now.
    void build();
    /// z = one V-cycle on r.
    void apply(const std::vector<double>& r, std::vector<double>& z);
    /// Levels, the finest included, and their stored entries over the finest level's.
    int levels() const noexcept { return static_cast<int>(coarse_.size()) + 1; }
    double complexity() const noexcept;

private:
    struct Level {
        Matrix a, up, down; // up: to the finer level; down: its transpose
        std::vector<double> x, b;
        double top = 2.; // bound on the eigenvalues of D^-1 a
    };
    void smooth(const Matrix& a, double top, const std::vector<double>& b, std::vector<double>& x,
                bool zero);
    Matrix fine_;
    std::vector<Level> coarse_;
    std::vector<double> factor_; // dense Cholesky factor of the coarsest level, by rows; or none
    std::vector<double> left_, move_;
};
} // namespace openswmm::twoD
