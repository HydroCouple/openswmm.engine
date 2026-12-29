// SPDX-License-Identifier: Apache-2.0
/**
 * @file      AuthoredValues2D.hpp
 * @brief     The 2D inputs that preparing a run changes, as the model gives them.
 *
 * @details SurfaceRouter2D::initialize() converts a mesh authored in feet to meters in place, and
 *          gives each coupled node its cells' footprint as ponded area, and the solvers lower
 *          CFL_NUMBER and LTS_TIERS in the options they are given. A run is stored with its model after that, and converting back is not exact (10 ft returns as
 *          9.999999999999998), so an unedited model would be stored as another one.
 *
 *          A kept value stands in for the current one only while the current one is still what the
 *          kept one became, so an edit made after initialize() is stored as edited.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_AUTHORED_VALUES_HPP
#define OPENSWMM_ENGINE_2D_AUTHORED_VALUES_HPP

#include <cstddef>
#include <vector>

namespace openswmm::twoD {

/// Values that were multiplied by a factor in place, for reading them as they were.
class ScaledValues {
public:
    /// Note @p values before they are multiplied by @p factor. Keeps nothing when multiplying by
    /// @p inverse, as authored() does, returns every one of them.
    template <class Values> void keep(const Values& values, double factor, double inverse) {
        factor_ = factor;
        kept_.clear();
        for (std::size_t i = 0; i < values.size(); ++i) {
            const double v = values[i];
            if (v == v && (v * factor) * inverse != v) {
                kept_.resize(values.size());
                for (std::size_t k = 0; k < values.size(); ++k)
                    kept_[k] = values[k];
                return;
            }
        }
    }
    /// Element @p i, now @p value, in the authored unit; @p inverse converts it when it was edited.
    double authored(std::size_t i, double value, double inverse) const {
        return i < kept_.size() && kept_[i] * factor_ == value ? kept_[i] : value * inverse;
    }

private:
    double factor_ = 1.0;
    std::vector<double> kept_;
};

/// A value the engine replaced.
template <class T> struct ReplacedValue {
    T authored{}, used{};
    /// Note what the value was and became. A value replaced again keeps its first authored one.
    void note(T before, T after) {
        authored = of(before);
        used = after;
    }
    T of(T current) const { return authored != used && current == used ? authored : current; }
};

struct AuthoredValues2D {
    ScaledValues vx, vy, vz;
    ScaledValues vert_coupling_area, tri_coupling_area, tri_couplings_area;
    ScaledValues tri_init_depth, tri_init_hgl;
    ReplacedValue<double> cfl_number;
    ReplacedValue<int> lts_tiers;
    /// Per node: a coupled node ponds on its cells' footprint instead of its own ponded area.
    std::vector<ReplacedValue<double>> ponded_area;
};

} // namespace openswmm::twoD

#endif
