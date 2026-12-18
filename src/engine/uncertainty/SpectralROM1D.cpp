/**
 * @file SpectralROM1D.cpp
 * @brief Spectral ROM for 1D network uncertainty propagation — implementation.
 *
 * @ingroup engine_uncertainty
 */

#include "SpectralROM1D.hpp"
#include "LhsShuffle.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace openswmm::uncertainty {

// ============================================================================
// setExternalSamples
// ============================================================================

void SpectralROM1D::setExternalSamples(const std::vector<double>& mann,
                                        const std::vector<double>& runoff) {
    if (static_cast<int>(mann.size()) != n_ensemble ||
        static_cast<int>(runoff.size()) != n_ensemble)
        throw std::invalid_argument(
            "SpectralROM1D::setExternalSamples: sizes must equal n_ensemble");
    external_mann_  = mann;
    external_run_   = runoff;
    external_samples_set_ = true;
}

// ============================================================================
// softCoefficients / registered parameters
// ============================================================================

std::vector<double> SpectralROM1D::softCoefficients(DistType family) const {
    // One rank per member, u_i = shuffledStrata(M, sample_seed + 4), shared by
    // every family: UNIFORM gives the half-range band 2u - 1, NORMAL and
    // LOGNORMAL the standard-normal quantile z = probit(u) (LOGNORMAL through
    // the delta linearization; the caller scales the spread by its location).
    std::vector<double> c(soft_u_.size());
    for (std::size_t i = 0; i < c.size(); ++i)
        c[i] = (family == DistType::UNIFORM) ? 2.0 * soft_u_[i] - 1.0 : soft_z_[i];
    return c;
}

void SpectralROM1D::addRegisteredParam(ParamEntry entry,
                                       const std::vector<double>& column) {
    if (static_cast<int>(column.size()) != n_ensemble)
        throw std::invalid_argument(
            "SpectralROM1D::addRegisteredParam: column size must equal n_ensemble");
    if (entry == ParamEntry::FORCING_MULT || entry == ParamEntry::FORCING_VECTOR)
        throw std::invalid_argument(
            "SpectralROM1D::addRegisteredParam: additive parameters (FORCING_MULT, "
            "FORCING_VECTOR) are carried by the engine's full-order additive channel");
    ExtraParam ep;
    ep.entry  = entry;
    ep.column = column;
    extra_params_.push_back(std::move(ep));
}

void SpectralROM1D::clearRegisteredParams() {
    extra_params_.clear();
}

// ============================================================================
// initialize
// ============================================================================

void SpectralROM1D::initialize() {
    if (n_nodes <= 0)
        throw std::runtime_error("SpectralROM1D::initialize: n_nodes not set");
    if (n_ensemble < 2)
        throw std::runtime_error("SpectralROM1D::initialize: n_ensemble must be >= 2");

    q05.assign(static_cast<std::size_t>(n_nodes), 0.0);
    q50.assign(static_cast<std::size_t>(n_nodes), 0.0);
    q95.assign(static_cast<std::size_t>(n_nodes), 0.0);

    h_det_last_.assign(static_cast<std::size_t>(n_nodes), 0.0);

    // Build LHS design
    mannings_mult.resize(static_cast<std::size_t>(n_ensemble));
    runoff_mult.resize(static_cast<std::size_t>(n_ensemble));

    if (external_samples_set_) {
        mannings_mult = external_mann_;
        runoff_mult   = external_run_;
    } else {
        double m_lo = 1.0 - mannings_pert;
        double m_hi = 1.0 + mannings_pert;
        double r_lo = 1.0 - runoff_pert;
        double r_hi = 1.0 + runoff_pert;

        for (int i = 0; i < n_ensemble; ++i) {
            double t = (static_cast<double>(i) + 0.5) / static_cast<double>(n_ensemble);
            mannings_mult[static_cast<std::size_t>(i)] = m_lo + t * (m_hi - m_lo);
        }
        // Independent Fisher-Yates shuffle (sample_seed+1) of the same strata,
        // giving near-zero rank correlation with Manning instead of the exact
        // -1 a reversed column would give.
        const auto runoff_t = shuffledStrata(n_ensemble, sample_seed + 1);
        for (int i = 0; i < n_ensemble; ++i) {
            auto ui = static_cast<std::size_t>(i);
            runoff_mult[ui] = r_lo + runoff_t[ui] * (r_hi - r_lo);
        }
    }

    soft_z_.resize(static_cast<std::size_t>(n_ensemble));
    soft_u_.resize(static_cast<std::size_t>(n_ensemble));
    const auto soft_u = shuffledStrata(n_ensemble, sample_seed + 4);
    for (int i = 0; i < n_ensemble; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        soft_u_[ui] = soft_u[ui];
        soft_z_[ui] = probit(soft_u[ui]);
    }
    ready_ = true;
}

// ============================================================================
// seed / advance
// ============================================================================

void SpectralROM1D::seed(const double* h_nodes) {
    assert(is_ready());
    // Every member starts exactly on the deterministic trajectory. h_nodes
    // primes h_det_last_ for reconstructHead() until the first advance().
    h_det_last_.assign(h_nodes, h_nodes + static_cast<std::size_t>(n_nodes));
}

void SpectralROM1D::advance(const double* h_det_active) {
    assert(is_ready());
    assert(h_det_active != nullptr);
    h_det_last_.assign(h_det_active, h_det_active + static_cast<std::size_t>(n_nodes));
}

// ============================================================================
// computeQuantiles
// ============================================================================

void SpectralROM1D::computeQuantiles(const double* h_det_active,
                                      const double* invert_active) {
    assert(is_ready());
    assert(h_det_active != nullptr);

    auto nn = static_cast<std::size_t>(n_nodes);
    auto M  = static_cast<std::size_t>(n_ensemble);

    int idx05 = std::max(0, static_cast<int>(0.05 * (static_cast<double>(M) - 1.0) + 0.5));
    int idx50 = static_cast<int>(0.50 * (static_cast<double>(M) - 1.0) + 0.5);
    int idx95 = std::min(n_ensemble - 1,
                         static_cast<int>(0.95 * (static_cast<double>(M) - 1.0) + 0.5));

    // Deviation buffer: H[node, member] (nn x M), row-major, row = node.
    recon_buf_.assign(nn * M, 0.0);

    // PR H19: full-order deviations, sum_p kappa_ip * Psi_p.
    if (add_np_ > 0 && add_psi_.size() == add_np_ * nn &&
        add_kappa_.size() == M * add_np_) {
        for (std::size_t t = 0; t < nn; ++t) {
            double* row = &recon_buf_[t * M];
            for (std::size_t i = 0; i < M; ++i) {
                double v = 0.0;
                for (std::size_t p = 0; p < add_np_; ++p) v += add_kappa_[i * add_np_ + p] * add_psi_[p * nn + t];
                row[i] += v;
            }
        }
    }
    if (add_member_.size() == M * nn) {
        for (std::size_t t = 0; t < nn; ++t) {
            double* row = &recon_buf_[t * M];
            for (std::size_t i = 0; i < M; ++i) row[i] += add_member_[i * nn + t];
        }
    }

    // Spilling nodes: every member sits at the deterministic head (see
    // setPinnedNodes()). Applied after every deviation term.
    if (pinned_) {
        for (std::size_t t = 0; t < nn && t < pinned_->size(); ++t)
            if ((*pinned_)[t]) std::fill_n(&recon_buf_[t * M], M, 0.0);
    }

    // Add the deterministic reference, clamp to the physical floor (node
    // invert) when supplied, sort each node's row, extract quantiles.
    for (std::size_t t = 0; t < nn; ++t) {
        double* row = &recon_buf_[t * M];
        const double h_det = h_det_active[t];
        const double floor_t = invert_active ? invert_active[t] : 0.0;
        if (invert_active) {
            for (std::size_t i = 0; i < M; ++i)
                row[i] = std::max(h_det + row[i], floor_t);
        } else {
            for (std::size_t i = 0; i < M; ++i)
                row[i] = h_det + row[i];
        }
        std::sort(row, row + M);
        q05[t] = row[static_cast<std::size_t>(idx05)];
        q50[t] = row[static_cast<std::size_t>(idx50)];
        q95[t] = row[static_cast<std::size_t>(idx95)];
    }
}

std::vector<double> SpectralROM1D::manningCoefficients() const {
    std::vector<double> x(mannings_mult.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
        double v = mannings_mult[i];
        for (const auto& ep : extra_params_)
            if (ep.entry == ParamEntry::RATE_MULT && i < ep.column.size()) v *= ep.column[i];
        x[i] = v - 1.0;
    }
    return x;
}

void SpectralROM1D::setAdditivePlanes(int n_planes, const double* psi, const double* kappa) {
    add_np_ = (n_planes > 0 && psi && kappa) ? static_cast<std::size_t>(n_planes) : 0;
    const auto nn = static_cast<std::size_t>(n_nodes);
    const auto M = static_cast<std::size_t>(n_ensemble);
    add_psi_.assign(psi, psi + add_np_ * nn);
    add_kappa_.assign(kappa, kappa + M * add_np_);
}

void SpectralROM1D::setMemberAdditive(const double* corr) {
    if (corr == nullptr) { add_member_.clear(); return; }
    const auto n = static_cast<std::size_t>(n_ensemble) * static_cast<std::size_t>(n_nodes);
    add_member_.assign(corr, corr + n);
}

// ============================================================================
// reconstructHead
// ============================================================================

double SpectralROM1D::reconstructHead(int member, int active_node) const noexcept {
    auto ui = static_cast<std::size_t>(member);
    auto uk = static_cast<std::size_t>(active_node);
    auto nn = static_cast<std::size_t>(n_nodes);
    double h = h_det_last_[uk];   // deterministic reference (last advance/seed)
    if (isPinned(active_node)) return std::max(h, 0.0);   // spilling: rim holds every member
    if (add_np_ > 0 && add_psi_.size() == add_np_ * nn &&
        add_kappa_.size() == static_cast<std::size_t>(n_ensemble) * add_np_)
        for (std::size_t p = 0; p < add_np_; ++p) h += add_kappa_[ui * add_np_ + p] * add_psi_[p * nn + uk];
    if (add_member_.size() == static_cast<std::size_t>(n_ensemble) * nn) h += add_member_[ui * nn + uk];
    return std::max(h, 0.0);
}

double SpectralROM1D::reconstructHeadUnpinned(int member, int active_node) const noexcept {
    auto ui = static_cast<std::size_t>(member);
    auto uk = static_cast<std::size_t>(active_node);
    auto nn = static_cast<std::size_t>(n_nodes);
    double h = h_det_last_[uk];   // deterministic reference (last advance/seed)
    if (add_np_ > 0 && add_psi_.size() == add_np_ * nn &&
        add_kappa_.size() == static_cast<std::size_t>(n_ensemble) * add_np_)
        for (std::size_t p = 0; p < add_np_; ++p) h += add_kappa_[ui * add_np_ + p] * add_psi_[p * nn + uk];
    if (add_member_.size() == static_cast<std::size_t>(n_ensemble) * nn) h += add_member_[ui * nn + uk];
    return std::max(h, 0.0);
}

} // namespace openswmm::uncertainty
