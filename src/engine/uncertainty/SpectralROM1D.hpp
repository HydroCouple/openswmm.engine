/**
 * @file SpectralROM1D.hpp
 * @brief Ensemble container for 1D network uncertainty: member design,
 *        full-order deviation planes and quantile reconstruction.
 *
 * @details L-9 (docs/uncertainty/notes/L8L9_JOINT_SPEC.md): the 1D ROM holds no
 *          eigenbasis. Every deviation from the deterministic run is a
 *          full-order plane carried by the engine (the Manning plane, the rain
 *          planes, the outfall pond store) and handed over with
 *          setAdditivePlanes() / setMemberAdditive(). Member i's head is
 *
 *            h_i(k) = h_det(k) + sum_p kappa_ip * Psi_p(k) + (member correction)
 *
 *          then the pinned rule and the invert clamp. The nominal member has
 *          kappa = 0 in every plane, so the median tracks the deterministic run
 *          by construction. This class keeps the ensemble design (Manning and
 *          runoff multipliers, registered parameters, soft-rain coefficients)
 *          and the quantile / per-member reads the 2D coupling uses.
 *
 * @ingroup engine_uncertainty
 */

#ifndef OPENSWMM_ENGINE_UNCERTAINTY_SPECTRAL_ROM_1D_HPP
#define OPENSWMM_ENGINE_UNCERTAINTY_SPECTRAL_ROM_1D_HPP

#include "UncertaintyTypes.hpp"
#include <vector>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace openswmm::uncertainty {

/**
 * @brief 1D ensemble container (see the file comment).
 *
 * Lifecycle:
 *   1. Set n_nodes (active network nodes) and, optionally, n_ensemble,
 *      mannings_pert, runoff_pert.
 *   2. Call initialize().
 *   3. Call seed(h_nodes), then every step advance(h_det_active).
 *   4. The engine hands its planes over (setAdditivePlanes, setMemberAdditive);
 *      computeQuantiles(h_det_active, invert_active) when output is due.
 *   5. Read q05, q50, q95 per active node.
 */
struct SpectralROM1D {

    // -------------------------------------------------------------------------
    // Configuration (set before initialize())
    // -------------------------------------------------------------------------

    int    n_nodes       = 0;     ///< Number of active network nodes (set by the caller).
    int    n_ensemble    = 50;    ///< Number of ensemble members M.
    double mannings_pert = 0.20;  ///< Half-range: Manning's n in [1-p, 1+p] x base.
    double runoff_pert   = 0.20;  ///< Half-range: runoff multiplier in [1-p, 1+p].

    /// Seed for the internal-fallback LHS design (used only when
    /// setExternalSamples() was not called -- the production path shares
    /// samples via UncertaintyEnsemble instead). Runoff strata are shuffled
    /// with sample_seed + 1.
    uint64_t sample_seed = 42;

    // -------------------------------------------------------------------------
    // State (set by initialize())
    // -------------------------------------------------------------------------

    int n_full_nodes = 0;  ///< Total node count including outfalls (set externally).

    /// Parameter LHS design -- one entry per member.
    std::vector<double> mannings_mult;  ///< Ascending LHS in [1-p, 1+p].
    std::vector<double> runoff_mult;    ///< Shuffled LHS (decorrelated from Manning).

    // -------------------------------------------------------------------------
    // Quantile output (filled by computeQuantiles(); length n_nodes each)
    // -------------------------------------------------------------------------

    std::vector<double> q05;  ///< 5th-percentile head per active node (ft).
    std::vector<double> q50;  ///< Median head per active node (ft).
    std::vector<double> q95;  ///< 95th-percentile head per active node (ft).

    /// full_to_active[full_node_idx] = active ROM node index, or -1 if the
    /// node is an outfall / not in the ROM's active set. Used by the 2D
    /// coupling and the engine's own maps.
    std::vector<int> full_to_active;

    // -------------------------------------------------------------------------
    // Public methods
    // -------------------------------------------------------------------------

    /**
     * @brief Supply externally generated parameter samples.
     *
     * When called before initialize(), these replace the internal LHS design.
     * Intended for use with UncertaintyEnsemble to share sample columns
     * across 1D and 2D ROM instances.
     *
     * @throws std::invalid_argument if sizes do not match n_ensemble.
     */
    void setExternalSamples(const std::vector<double>& mann,
                            const std::vector<double>& runoff);

    /**
     * @brief Per-member coefficients of a soft-rain distribution family.
     *
     * One rank per member, u_i = shuffledStrata(M, sample_seed + 4), shared by
     * every family so a member sits at the same rank everywhere (COHERENCE
     * FULL): UNIFORM gives c_i = 2 u_i - 1 (half-range band); NORMAL and
     * LOGNORMAL give c_i = probit(u_i) (LOGNORMAL by the delta linearization,
     * the caller scaling the spread by its location). Valid after initialize().
     */
    std::vector<double> softCoefficients(DistType family) const;

    /**
     * @brief Register an additional uncertain parameter column (PR 9b).
     *
     * RATE_MULT multiplies the effective Manning multiplier
     * (mm_eff = mm * prod theta), i.e. the Manning plane's member coefficient.
     * COUPLING_MULT is accepted and ignored here (coupling reads cd_mult).
     * Additive entries (FORCING_MULT, FORCING_VECTOR) are carried by the
     * engine's full-order additive channel (H19) and are refused.
     *
     * Call after initialize(). @p column length must equal n_ensemble.
     * @throws std::invalid_argument on size mismatch or an additive entry.
     */
    void addRegisteredParam(ParamEntry entry, const std::vector<double>& column);

    /// Remove all registered extra parameters (restores built-in-only behavior).
    void clearRegisteredParams();

    /// PR H19 (docs/uncertainty/ADDITIVE_CHANNEL.md): the engine carries every
    /// deviation at full order; reconstruction adds sum_p kappa_ip * Psi_p.
    /// Psi: n_planes x n_nodes (row-major); kappa: n_ensemble x n_planes. Copied.
    void setAdditivePlanes(int n_planes, const double* psi, const double* kappa);

    /// Per-member additive correction (n_ensemble x n_nodes, row-major), added
    /// to member i's head next to sum_p kappa_ip * Psi_p. It carries what the
    /// shared planes cannot: deviations that are not kappa times one shape,
    /// such as a storage node whose outlet starts at a threshold (each member's
    /// own level, docs/uncertainty/ADDITIVE_CHANNEL.md section 7). Copied; nullptr clears.
    void setMemberAdditive(const double* corr);
    bool hasMemberAdditive() const noexcept { return !add_member_.empty(); }

    /**
     * @brief Allocate buffers and build the LHS parameter design.
     *        Must be called after setting n_nodes and the configuration fields.
     * @throws std::runtime_error if n_nodes <= 0 or n_ensemble < 2.
     */
    void initialize();

    /**
     * @brief Prime the deterministic reference with the initial head field.
     * @param h_nodes  Deterministic head at each active node (length n_nodes).
     */
    void seed(const double* h_nodes);

    /**
     * @brief Store this step's deterministic head as the reference of
     *        reconstructHead() (bookkeeping only: the deviations live in the
     *        planes the engine hands over).
     */
    void advance(const double* h_det_active);

    /**
     * @brief Reconstruct per-node head distribution and extract quantiles.
     *
     * Per node t, member i:  h = h_det(t) + sum_p kappa_ip Psi_p(t) + member
     * correction, zeroed deviation at pinned nodes, clamped to invert_active[t]
     * when invert_active is non-null. Writes q05, q50, q95 (length n_nodes).
     *
     * @param h_det_active   Deterministic head per active node (non-null).
     * @param invert_active  Node invert elevation per active node (physical
     *                       lower bound), or null for no clamping.
     */
    void computeQuantiles(const double* h_det_active,
                          const double* invert_active);

    /**
     * @brief PR H10 -- the per-node member values the last computeQuantiles()
     *        call sorted, as a read-only view. Node-major: row `t` is
     *        `[t*n_ensemble, (t+1)*n_ensemble)` and is sorted ASCENDING.
     *        Valid only after a computeQuantiles() call, invalidated by the
     *        next one. Empty before the first call.
     */
    const std::vector<double>& sortedMemberValues() const noexcept {
        return recon_buf_;
    }

    /**
     * @brief As reconstructHead() but ignoring setPinnedNodes(): at a spilling
     *        node it returns the head the member's deviation would give if the
     *        rim did not hold it, i.e. the member's extra water expressed as a
     *        level. The 2D coupling drives each member's spill with this; the
     *        pinned value would make every member spill identically (Bellinge,
     *        real storm: 2D coverage 0.23 with the pinned head).
     */
    double reconstructHeadUnpinned(int member, int active_node) const noexcept;

    /**
     * @brief Reconstruct absolute head for one ensemble member at one active node.
     *
     * Returns h_det_last_[active_node] plus the member's plane deviation,
     * guarded to >= 0 (numerical safety for the orifice coupling formula).
     * h_det_last_ is the head passed to the most recent advance()/seed() call --
     * at most one routing step old when called from the 2D coupling path.
     */
    double reconstructHead(int member, int active_node) const noexcept;

    /// Deterministic head the deviations are taken against at @p active_node
    /// (same frame and units as reconstructHead(): internal feet). A member's
    /// head deviation is reconstructHead(i, k) - detHead(k).
    double detHead(int active_node) const noexcept {
        return h_det_last_[static_cast<std::size_t>(active_node)];
    }

    /**
     * @brief Nodes whose head is set by a spill (overflowing at the rim), per
     *        active node; non-owning, may be null. At such a node every member
     *        reconstructs to the deterministic head: no roughness or inflow
     *        change can move a head that the rim holds, and the Monte Carlo
     *        says so (Bellinge 2026-10-21: 476 spilling manholes, members
     *        within 6 cm of the rim). Members that would stop spilling are not
     *        represented; see VALIDATION.md.
     */
    void setPinnedNodes(const std::vector<char>* pinned_active) noexcept { pinned_ = pinned_active; }

    /// x_i = mm_i * prod(registered RATE_MULT columns) - 1 (L-9 Manning plane).
    std::vector<double> manningCoefficients() const;

    bool isPinned(int active_node) const noexcept {
        return pinned_ && static_cast<std::size_t>(active_node) < pinned_->size()
               && (*pinned_)[static_cast<std::size_t>(active_node)] != 0;
    }

    /// true if initialize() succeeded.
    bool is_ready() const noexcept { return ready_; }

private:
    bool ready_ = false;

    /// Deterministic head passed to the most recent advance()/seed() call
    /// (length n_nodes). Used by reconstructHead().
    std::vector<double> h_det_last_;
    const std::vector<char>* pinned_ = nullptr;   ///< see setPinnedNodes()
    std::size_t add_np_ = 0;                    ///< H19 additive planes
    std::vector<double> add_psi_, add_kappa_;   ///< H19 Psi (P x n) and kappa (M x P)
    std::vector<double> add_member_;            ///< per-member correction (M x n), empty when none

    std::vector<double> soft_u_;             ///< Fixed shuffled-strata percentiles u_i.
    std::vector<double> soft_z_;             ///< probit(u_i) -- normal/lognormal coefficient.

    /// One registered extra parameter (PR 9b): RATE_MULT or COUPLING_MULT.
    struct ExtraParam {
        ParamEntry          entry;
        std::vector<double> column;         ///< theta_i per member (copied)
    };
    std::vector<ExtraParam> extra_params_;

    bool external_samples_set_ = false;
    std::vector<double> external_mann_;
    std::vector<double> external_run_;

    // PR 5 -- vectorized computeQuantiles scratch buffer (node-major: nn x M)
    std::vector<double> recon_buf_;
};

} // namespace openswmm::uncertainty

#endif // OPENSWMM_ENGINE_UNCERTAINTY_SPECTRAL_ROM_1D_HPP
