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
 * @file      Infil2D.cpp
 * @brief     Per-cell infiltration for the 2D overland-flow mesh (track I).
 *
 * @see Infil2D.hpp — the contract, and plan §5.5 (D-I1…D-I6).
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Infil2D.hpp"
#include "../../hydrology/InfiltrationKernels.hpp"

#include "../data/MeshData.hpp"
#include "../data/SurfaceStateData.hpp"
#include "../../core/SimulationOptions.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string_view>

namespace openswmm::twoD {

namespace {

// ---------------------------------------------------------------------------
// SI ⇄ legacy-kernel units
// ---------------------------------------------------------------------------
// The 2D solver is SI (m, m/s); infil::*_getInfil is ft, ft/s for every
// project (US or SI) — see §5.5.1. Conversion happens only here, at the call
// boundary, so the kernels keep bit-parity with legacy infil.c.

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

/**
 * @brief Case-insensitive comparison (file tokens are case-insensitive on input).
 *
 * @param[in] a Borrowed complete string view, not retained.
 * @param[in] b Borrowed complete string view, not retained.
 * @return True when equal-length byte sequences match under std::toupper with unsigned-byte
 * conversion. No Unicode folding, allocation or mutation.
 */
bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

/**
 * @brief Validate authored rows before resolving ownership or applying precedence.
 *
 * @param[in] row Borrowed authored project-unit infiltration specification.
 * @param[in] who Borrowed diagnostic context (tag or cell label).
 * @param[out] err Assigned a human-readable refusal message on false; may remain unchanged on
 * success.
 * @par Unnamed argument The bool compatibility flag aquifer_2d is ignored; obsolete AQUIFER_2D
 * is always refused.
 * @return False for obsolete destinations, unknown methods or checked method bounds; true
 * otherwise. No-method rows bypass parameter validation after the destination check.
 * @note This helper uses range comparisons and does not independently reject every nonfinite
 * parameter. Diagnostics may allocate/throw; input rows are unchanged and no input references
 * are retained.
 */
bool validateRow(const Infil2DRow& row, const std::string& who, bool /*aquifer_2d*/,
                 std::string& err) {
    if (row.dest == Infil2DDest::AQUIFER_2D) {
        err = "2D infiltration " + who +
              ": destination AQUIFER_2D is obsolete; "
              "remove the surface infiltration row on aquifer-owned cells. "
              "The aquifer now computes its own receiving capacity.";
        return false;
    }
    if (!row.has_method)
        return true;

    switch (row.method) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON:
        if (row.p[0] < 0.0 || row.p[1] < 0.0) {
            err = "2D infiltration " + who + ": Horton rates f0 and fmin must be >= 0";
            return false;
        }
        break;

    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT:
        if (row.p[1] < 0.0) {
            err = "2D infiltration " + who + ": Green-Ampt conductivity Ks must be >= 0";
            return false;
        }
        if (row.p[2] < 0.0 || row.p[2] > 1.0) {
            err = "2D infiltration " + who +
                  ": Green-Ampt initial moisture deficit IMD must be in 0..1";
            return false;
        }
        break;

    case InfilModel::CURVE_NUM:
        if (row.p[0] < 1.0 || row.p[0] > 100.0) {
            err = "2D infiltration " + who + ": curve number must be in 1..100";
            return false;
        }
        break;

    case InfilModel::CONSTANT:
        if (row.p[0] < 0.0) {
            err = "2D infiltration " + who + ": constant rate must be >= 0";
            return false;
        }
        break;

    default:
        err = "2D infiltration " + who + ": unknown infiltration method";
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Free helpers
// ============================================================================

bool parseInfil2DMethod(const std::string& token, InfilModel& method, bool& has_method) {
    if (iequals(token, "NONE")) {
        method = InfilModel::HORTON; // meaningless when has_method is false
        has_method = false;
        return true;
    }

    has_method = true;
    if (iequals(token, "HORTON")) {
        method = InfilModel::HORTON;
        return true;
    }
    if (iequals(token, "MODIFIED_HORTON")) {
        method = InfilModel::MOD_HORTON;
        return true;
    }
    if (iequals(token, "GREEN_AMPT")) {
        method = InfilModel::GREEN_AMPT;
        return true;
    }
    if (iequals(token, "MODIFIED_GREEN_AMPT")) {
        method = InfilModel::MOD_GREEN_AMPT;
        return true;
    }
    if (iequals(token, "CURVE_NUMBER")) {
        method = InfilModel::CURVE_NUM;
        return true;
    }
    if (iequals(token, "CONSTANT")) {
        method = InfilModel::CONSTANT;
        return true;
    }

    has_method = false;
    return false;
}

const char* infil2DMethodToken(const Infil2DRow& row) {
    if (!row.has_method)
        return "NONE";
    switch (row.method) {
    case InfilModel::HORTON:
        return "HORTON";
    case InfilModel::MOD_HORTON:
        return "MODIFIED_HORTON";
    case InfilModel::GREEN_AMPT:
        return "GREEN_AMPT";
    case InfilModel::MOD_GREEN_AMPT:
        return "MODIFIED_GREEN_AMPT";
    case InfilModel::CURVE_NUM:
        return "CURVE_NUMBER";
    case InfilModel::CONSTANT:
        return "CONSTANT";
    }
    return "NONE";
}

bool parseInfil2DDest(const std::string& token, Infil2DDest& dest) {
    if (iequals(token, "LOST")) {
        dest = Infil2DDest::LOST;
        return true;
    }
    if (iequals(token, "SUBCATCH_AQUIFER")) {
        dest = Infil2DDest::SUBCATCH_AQUIFER;
        return true;
    }
    if (iequals(token, "AQUIFER_2D")) {
        dest = Infil2DDest::AQUIFER_2D;
        return true;
    }
    return false;
}

const char* infil2DDestToken(Infil2DDest dest) {
    switch (dest) {
    case Infil2DDest::LOST:
        return "LOST";
    case Infil2DDest::SUBCATCH_AQUIFER:
        return "SUBCATCH_AQUIFER";
    case Infil2DDest::AQUIFER_2D:
        return "AQUIFER_2D";
    }
    return "LOST";
}

int infil2DParamCount(InfilModel method) {
    switch (method) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON:
        return 5; // f0 fmin decay dry_time Fmax
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT:
        return 3; // S Ks IMD
    case InfilModel::CURVE_NUM:
        return 3; // CN (unused) dry_time
    case InfilModel::CONSTANT:
        return 1; // rate
    }
    return 0;
}

// ============================================================================
// Infil2D
// ============================================================================

bool Infil2D::resolve(const MeshData& mesh, const SimulationOptions& opts, std::string& err) {
    Infil2D candidate = *this;
    if (!candidate.resolveImpl(mesh, opts, err))
        return false;
    *this = std::move(candidate);
    return true;
}

/**
 * @brief Build resolved infiltration state directly inside a private resolution candidate.
 * @param[in] mesh Borrowed mixed mesh with cell count/tags used for exact precedence.
 * @param[in] opts Borrowed simulation units and wet-step fallback; project parameters convert
 * through InfilBank.
 * @param[out] err Refusal diagnostic on false; not cleared on success.
 * @return True after valid ownership/parameter resolution, false for invalid coverage, row
 * destination/bounds or explicit aquifer-owner conflicts.
 * @post Mutates arrays/bank/diagnostics progressively and may leave partial state on false.
 * Public resolve() runs this on a copy and publishes only success. Allocations may throw. No
 * caller references are retained.
 */
bool Infil2D::resolveImpl(const MeshData& mesh, const SimulationOptions& opts, std::string& err) {
    const int nt = mesh.n_triangles();
    const auto nt_u = static_cast<std::size_t>(nt);

    active_ = false;
    ownership_messages_.clear();
    if (aquifer_owners_.empty())
        aquifer_owners_.assign(nt_u, aquifer_2d_available_ ? 1 : 0);
    if (aquifer_owners_.size() != nt_u) {
        err = "2D infiltration: invalid aquifer coverage size";
        return false;
    }
    // D-I1: the cadence is INFIL_STEP, falling back to the project WET_STEP
    // (SimulationOptions::wet_step is already in seconds).
    step_seconds_ = (options_.infil_step > 0.0) ? options_.infil_step : opts.wet_step;

    // Nothing authored and no aquifer-owned cell: nothing can resolve. Leave the
    // unconfigured fast path (the end of this function's result) without first
    // building a row per cell -- on a large mesh that was a sixth of initialize,
    // and clear() kept the rows' memory. The cadence above is set either way.
    if (defaults_.empty() && overrides_.empty() &&
        std::none_of(aquifer_owners_.begin(), aquifer_owners_.end(),
                     [](uint8_t o) { return o != 0; })) {
        resolved_ = {};
        prov_ = {};
        bank_.clear();
        return true;
    }
    resolved_.assign(nt_u, Infil2DRow{});
    prov_.assign(nt_u, Infil2DProvenance::NONE);
    bank_.init(nt);
    const auto owned = [this](std::size_t i) { return aquifer_owners_[i] != 0; };
    for (const auto& d : defaults_) {
        int applied = 0, skipped = 0;
        for (std::size_t i = 0; i < nt_u; ++i) {
            if (d.tag != "*" && (i >= mesh.tri_tag.size() || mesh.tri_tag[i] != d.tag))
                continue;
            if (owned(i))
                ++skipped;
            else
                ++applied;
        }
        ownership_messages_.push_back("2D infiltration default '" + d.tag +
                                      "': " + std::to_string(applied) + " applied, " +
                                      std::to_string(skipped) + " skipped (aquifer-owned)");
    }

    // --- D-I3 precedence, least specific first: '*' → tag → override -------

    const Infil2DDefault* star = nullptr;
    for (const auto& d : defaults_) {
        if (!validateRow(d.row, "tag '" + d.tag + "'", aquifer_2d_available_, err))
            return false;
        if (d.tag == "*")
            star = &d;
    }

    if (star != nullptr && star->row.has_method) {
        for (std::size_t i = 0; i < nt_u; ++i) {
            if (owned(i))
                continue;
            resolved_[i] = star->row;
            prov_[i] = Infil2DProvenance::STAR;
        }
    }

    // A tag row spelled NONE deliberately clears the '*' default for its cells.
    const std::size_t n_tagged = std::min(nt_u, mesh.tri_tag.size());
    for (const auto& d : defaults_) {
        if (d.tag == "*")
            continue;
        for (std::size_t i = 0; i < n_tagged; ++i) {
            if (mesh.tri_tag[i] != d.tag || owned(i))
                continue;
            if (d.row.has_method) {
                resolved_[i] = d.row;
                prov_[i] = Infil2DProvenance::TAG;
            } else {
                resolved_[i] = Infil2DRow{};
                prov_[i] = Infil2DProvenance::NONE;
            }
        }
    }

    for (const auto& o : overrides_) {
        if (o.tri < 0 || o.tri >= nt) {
            err = "2D infiltration cell " + std::to_string(o.tri + 1) +
                  ": triangle index out of range (mesh has " + std::to_string(nt) + " triangles)";
            return false;
        }
        if (!validateRow(o.row, "cell " + std::to_string(o.tri + 1), aquifer_2d_available_, err))
            return false;

        const auto ui = static_cast<std::size_t>(o.tri);
        if (owned(ui) && o.row.has_method) {
            err = "2D infiltration cell " + std::to_string(o.tri + 1) +
                  ": explicit surface method conflicts with aquifer ownership; remove this row";
            return false;
        }
        if (o.row.has_method) {
            resolved_[ui] = o.row;
            prov_[ui] = Infil2DProvenance::OVERRIDE;
        } else {
            resolved_[ui] = Infil2DRow{};
            prov_[ui] = Infil2DProvenance::NONE;
        }
    }

    // --- kernel state, from the PROJECT-UNIT parameters (§5.5.1) -----------

    for (std::size_t i = 0; i < nt_u; ++i) {
        if (owned(i)) {
            bank_.setOwner(static_cast<int>(i), surface::InfilBank::Owner::EXTERNAL);
            active_ = true;
            continue;
        }
        const Infil2DRow& r = resolved_[i];
        if (!r.has_method) {
            // No kernel, so no state in the bank: exportHistory() must not look for one (#489).
            bank_.setOwner(static_cast<int>(i), surface::InfilBank::Owner::EXTERNAL);
            continue;
        }
        active_ = true;

        bank_.setMethod(static_cast<int>(i), r.method, r.p, opts);
    }

    // Nothing resolved: drop back to the unconfigured fast path so the
    // bitwise-regression gate (I7) holds with no arrays allocated.
    if (!active_) {
        resolved_.clear();
        prov_.clear();
        bank_.clear();
    }

    return true;
}

void Infil2D::updateRates(const MeshData& mesh, SurfaceStateData& state, double dt,
                          surface::InfilBank::Factors factors) {
    updateRates(mesh, state, dt, factors, 1);
}

void Infil2D::updateRates(const MeshData& mesh, SurfaceStateData& state, double dt,
                          surface::InfilBank::Factors factors, int num_threads,
                          const std::vector<double>* open) {
    (void)mesh;
    if (!active_ || dt <= 0.0)
        return;

    // §5.5.2: advance EVERY model-carrying cell, active or not — a cell that
    // sat inactive must not present full initial capacity when rain arrives.
    const std::size_t n = std::min(resolved_.size(), state.infil_rate.size());
    const int threads = std::max(1, num_threads);
    const auto update_cell = [&](std::size_t i) {
        const Infil2DRow& r = resolved_[i];
        if (!r.has_method)
            return;

        if (bank_.owner(static_cast<int>(i)) == surface::InfilBank::Owner::EXTERNAL)
            return;
        const double share = open && i < open->size() ? (*open)[i] : 1.0;
        if (share <= 0.0) {
            state.infil_rate[i] = 0.0; // fully frozen: no intake, model memory held
            return;
        }
        if (applied_memory_)
            bank_.snapshot(static_cast<int>(i)); // the history before this offer's advance
        state.infil_rate[i] =
            bank_.rate(static_cast<int>(i), state.liquidRainfall(static_cast<int>(i)), 0.0,
                       state.depth[i], dt, factors);
        if (share < 1.0)
            state.infil_rate[i] *= share;
    };
    if (threads > 1 && n >= 512) {
        const auto count = static_cast<std::ptrdiff_t>(n);
#pragma omp parallel for schedule(static) num_threads(threads)
        for (std::ptrdiff_t i = 0; i < count; ++i)
            update_cell(static_cast<std::size_t>(i));
    } else
        for (std::size_t i = 0; i < n; ++i)
            update_cell(i);
    ++state.infil_epoch;
}

void Infil2D::commitApplied(const std::vector<double>& applied, const std::vector<double>& offered,
                            double elapsed, surface::InfilBank::Factors factors, int num_threads) {
    if (!active_ || !applied_memory_ || elapsed <= 0.0)
        return;
    const std::size_t n = std::min({resolved_.size(), applied.size(), offered.size()});
    const int threads = std::max(1, num_threads);
    const auto commit_cell = [&](std::size_t i) {
        const Infil2DRow& r = resolved_[i];
        if (!r.has_method ||
            bank_.owner(static_cast<int>(i)) == surface::InfilBank::Owner::EXTERNAL)
            return;
        if (!bank_.hasSnapshot(static_cast<int>(i)))
            return;
        // The surface took the whole offer: the refresh's advance was the right one.
        if (applied[i] >= offered[i] * (1.0 - 1.0e-9))
            return;
        bank_.commitApplied(static_cast<int>(i), applied[i], elapsed, factors);
    };
    if (threads > 1 && n >= 512) {
        const auto count = static_cast<std::ptrdiff_t>(n);
#pragma omp parallel for schedule(static) num_threads(threads)
        for (std::ptrdiff_t i = 0; i < count; ++i)
            commit_cell(static_cast<std::size_t>(i));
    } else
        for (std::size_t i = 0; i < n; ++i)
            commit_cell(i);
}

void Infil2D::exportHistory(InfiltrationHistory& out) const {
    bank_.exportHistory(out);
}

void Infil2D::reset() {
    defaults_.clear();
    overrides_.clear();
    aquifer_owners_.clear();
    ownership_messages_.clear();
    options_ = Infil2DOptions{};

    active_ = false;
    step_seconds_ = 0.0;
    aquifer_2d_available_ = false;

    resolved_.clear();
    prov_.clear();
    bank_.clear();
}

} // namespace openswmm::twoD
