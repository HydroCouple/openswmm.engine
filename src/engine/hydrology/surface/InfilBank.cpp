// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      InfilBank.cpp
 * @brief     Infiltration state and operations for surface water owners.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "InfilBank.hpp"
#include "../../core/SimulationOptions.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../core/DateTime.hpp"
#include "../../core/UnitConversion.hpp"
#include "../InfiltrationKernels.hpp"
#include <algorithm>

namespace openswmm::surface {
InfilBank::Factors infiltrationFactors(const SimulationContext& ctx, double elapsed_s) {
    const int month =
        datetime::monthOfYear(datetime::addSeconds(ctx.options.start_date, elapsed_s)) - 1;
    InfilBank::Factors result{ctx.adjust_hydcon[month], 1.0};
    const int pattern = ctx.climate_state.recovery_pat_index;
    if (pattern >= 0 && static_cast<std::size_t>(pattern) < ctx.patterns.factors.size()) {
        const auto& values = ctx.patterns.factors[pattern];
        if (static_cast<std::size_t>(month) < values.size())
            result.recovery = values[month];
    }
    return result;
}

void InfilBank::init(int n) {
    clear();
    methods_.assign(n, InfilModel::HORTON);
    owners_.assign(n, Owner::BANK);
    constant_.assign(n, 0.0);
    cumulative_.assign(n, 0.0);
}
void InfilBank::clear() {
    methods_.clear();
    owners_.clear();
    horton_.clear();
    grnampt_.clear();
    curvenum_.clear();
    constant_.clear();
    cumulative_.clear();
    saved_.clear();
    saved_valid_.clear();
}
void InfilBank::setMethod(int e, InfilModel method, const double p[5],
                          const SimulationOptions& opts) {
    methods_[e] = method;
    switch (method) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON:
        if (horton_.empty())
            horton_.resize(methods_.size());
        infil::horton_init(horton_[e], p[0], p[1], p[2], p[3], p[4], opts);
        break;
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT:
        if (grnampt_.empty())
            grnampt_.resize(methods_.size());
        infil::grnampt_init(grnampt_[e], p[0], p[1], p[2], opts);
        break;
    case InfilModel::CURVE_NUM:
        if (curvenum_.empty())
            curvenum_.resize(methods_.size());
        infil::curvenum_init(curvenum_[e], p[0], p[2]);
        break;
    case InfilModel::CONSTANT:
        // Dedicated stateless rate, preserving the original init operation order.
        constant_[e] = p[0] / ucf::UCF(ucf::RAINFALL, opts);
        break;
    }
}
double InfilBank::rateFeet(int e, double precip, double runon, double depth, double dt,
                           Factors factors) {
    if (owners_[e] == Owner::EXTERNAL || dt <= 0.0)
        return 0.0;
    const double f = evaluate(e, precip, runon, depth, dt, factors);
    cumulative_[e] += std::max(0.0, f * ucf::FT_TO_M) * dt;
    return f;
}
void InfilBank::snapshot(int e) {
    const std::size_t n = methods_.size();
    if (e < 0 || static_cast<std::size_t>(e) >= n)
        return;
    if (saved_.size() != 7 * n) {
        saved_.assign(7 * n, 0.0);
        saved_valid_.assign(n, 0);
    }
    const auto ue = static_cast<std::size_t>(e);
    int model = 0;
    pack(e, model, &saved_[7 * ue]);
    saved_[7 * ue + 6] = ue < cumulative_.size() ? cumulative_[ue] : 0.0;
    saved_valid_[ue] = 1;
}

bool InfilBank::hasSnapshot(int e) const noexcept {
    return e >= 0 && static_cast<std::size_t>(e) < saved_valid_.size() &&
           saved_valid_[static_cast<std::size_t>(e)] != 0;
}

double InfilBank::commitApplied(int e, double applied_m, double dt, Factors factors) {
    if (!hasSnapshot(e) || dt <= 0.0)
        return 0.0;
    const auto ue = static_cast<std::size_t>(e);
    saved_valid_[ue] = 0;
    if (owners_[ue] == Owner::EXTERNAL)
        return 0.0;
    unpack(e, static_cast<int>(methods_[ue]), &saved_[7 * ue]);
    if (ue < cumulative_.size())
        cumulative_[ue] = saved_[7 * ue + 6];
    // The applied depth as the whole supply over the span: the kernel takes
    // min(capacity, supply) and advances its history by exactly what the surface took.
    const double supply = std::max(0.0, applied_m) / dt;
    return rate(e, supply, 0.0, 0.0, dt, factors) * dt;
}

double InfilBank::rate(int e, double precip, double runon, double depth, double dt,
                       Factors factors) {
    constexpr double feet_per_metre = 1.0 / ucf::FT_TO_M; // == 3.280839895013123 bit for bit
    return std::max(0.0, rateFeet(e, precip * feet_per_metre, runon * feet_per_metre,
                                  depth * feet_per_metre, dt, factors) *
                             ucf::FT_TO_M);
}
double InfilBank::evaluate(int i, double precip, double runon, double depth, double dt,
                           Factors factors) {
    const auto ui = static_cast<std::size_t>(i);
    double infil = 0.0;
    const InfilModel im = methods_[ui];
    switch (im) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON: {
        infil = infil::kernel::hortonStep(horton_[ui], im == InfilModel::MOD_HORTON, precip, runon,
                                          depth, dt, factors.infiltration, factors.recovery);
        break;
    }
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT: {
        // Legacy applies InfilFactor and Evap.recoveryFactor inside
        // grnampt_getInfil, per call, from the unscaled state (ks = Ks*IF,
        // lu = Lu*sqrt(IF), Fumax = IMDmax*Lu*sqrt(IF), kr = lu/90000*RF,
        // T = 5400/lu/RF). Baking them into Ks/Lu/Fumax changed both the
        // operation order and Fumax (which scaled by IF instead of sqrt(IF)).
        infil = infil::grnampt_getInfil(grnampt_[ui], precip + runon, depth, dt, im,
                                        factors.infiltration, factors.recovery);
        break;
    }
    case InfilModel::CURVE_NUM: {
        auto& cs = curvenum_[ui];
        // Gap #7: CN treats runon as ponded depth, not as a rainfall rate.
        // Legacy infil.c lines 318-319: depth += runon * tstep; then pass
        // only rainfall (not rainfall+runon) as the rate argument.
        double cn_depth = depth + runon * dt;
        infil = infil::curvenum_getInfil(cs, precip, cn_depth, dt, factors.recovery);
        break;
    }
    case InfilModel::CONSTANT:
        infil = infil::constant_getInfil(constant_[ui] * factors.infiltration, precip + runon,
                                         depth, dt);
        break;
    }
    return infil;
}

void InfilBank::pack(int i, int& model, double state[6]) const noexcept {
    std::fill(state, state + 6, 0.0);
    if (i < 0 || static_cast<std::size_t>(i) >= methods_.size()) {
        model = 0;
        return;
    }
    const auto ui = static_cast<std::size_t>(i);
    model = static_cast<int>(methods_[ui]);
    if (owners_[ui] == Owner::EXTERNAL)
        return;

    switch (methods_[ui]) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON: {
        const auto& h = horton_[ui];
        state[0] = h.tp;
        state[1] = h.Fe;
        state[2] = h.Fmh;
        break;
    }
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT: {
        const auto& g = grnampt_[ui];
        state[0] = g.IMD;
        state[1] = g.F;
        state[2] = g.Fu;
        state[3] = g.T;
        state[4] = g.saturated ? 1.0 : 0.0;
        break;
    }
    case InfilModel::CURVE_NUM: {
        const auto& c = curvenum_[ui];
        state[0] = c.S;
        state[1] = c.Se;
        state[2] = c.P;
        state[3] = c.F;
        state[4] = c.f;
        state[5] = c.T;
        break;
    }
    case InfilModel::CONSTANT:
        break; // 2D-only, stateless — nothing to save
    }
}

void InfilBank::unpack(int i, int model, const double state[6]) noexcept {
    if (i < 0 || static_cast<std::size_t>(i) >= methods_.size())
        return;
    const auto ui = static_cast<std::size_t>(i);

    if (owners_[ui] == Owner::EXTERNAL)
        return;
    // Only restore if model matches the initialised type
    if (model != static_cast<int>(methods_[ui]))
        return;

    switch (methods_[ui]) {
    case InfilModel::HORTON:
    case InfilModel::MOD_HORTON: {
        auto& h = horton_[ui];
        h.tp = state[0];
        h.Fe = state[1];
        h.Fmh = state[2];
        break;
    }
    case InfilModel::GREEN_AMPT:
    case InfilModel::MOD_GREEN_AMPT: {
        auto& g = grnampt_[ui];
        g.IMD = state[0];
        g.F = state[1];
        g.Fu = state[2];
        g.T = state[3];
        g.saturated = (state[4] != 0.0);
        break;
    }
    case InfilModel::CURVE_NUM: {
        auto& c = curvenum_[ui];
        c.S = state[0];
        c.Se = state[1];
        c.P = state[2];
        c.F = state[3];
        c.f = state[4];
        c.T = state[5];
        break;
    }
    case InfilModel::CONSTANT:
        break; // 2D-only, stateless — nothing to restore
    }
}

void InfilBank::exportHistory(InfiltrationHistory& out) const {
    const std::size_t n = methods_.size();
    out = InfiltrationHistory{};
    out.n = static_cast<int>(n);
    out.method.assign(n, -1);
    for (std::size_t i = 0; i < n; ++i) {
        if (owners_[i] == Owner::EXTERNAL)
            continue;
        out.method[i] = static_cast<int>(methods_[i]);
        int slots = 0;
        switch (methods_[i]) {
        case InfilModel::HORTON:
        case InfilModel::MOD_HORTON:
            slots = 3;
            break;
        case InfilModel::GREEN_AMPT:
        case InfilModel::MOD_GREEN_AMPT:
            slots = 5;
            break;
        case InfilModel::CURVE_NUM:
            slots = 6;
            break;
        case InfilModel::CONSTANT:
            break;
        }
        out.slots = std::max(out.slots, slots);
    }
    const auto rows = static_cast<std::size_t>(out.slots);
    out.params.assign(InfiltrationHistory::kParams * n, 0.0);
    out.state.assign(rows * n, 0.0);
    out.cumulative = cumulative_;
    out.saved.assign((rows + 1) * n, 0.0);
    out.saved_valid.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (out.method[i] < 0)
            continue;
        double p[InfiltrationHistory::kParams] = {0.0, 0.0, 0.0, 0.0, 0.0};
        switch (methods_[i]) {
        case InfilModel::HORTON:
        case InfilModel::MOD_HORTON: {
            const auto& h = horton_[i];
            p[0] = h.f0, p[1] = h.fmin, p[2] = h.decay, p[3] = h.regen, p[4] = h.Fmax;
            break;
        }
        case InfilModel::GREEN_AMPT:
        case InfilModel::MOD_GREEN_AMPT: {
            const auto& g = grnampt_[i];
            p[0] = g.S, p[1] = g.Ks, p[2] = g.IMDmax, p[3] = g.Lu;
            break;
        }
        case InfilModel::CURVE_NUM: {
            const auto& c = curvenum_[i];
            p[0] = c.Smax, p[1] = c.regen, p[2] = c.Tmax;
            break;
        }
        case InfilModel::CONSTANT:
            p[0] = constant_[i];
            break;
        }
        for (std::size_t r = 0; r < InfiltrationHistory::kParams; ++r)
            out.params[r * n + i] = p[r];
        int model = 0;
        double state[6];
        pack(static_cast<int>(i), model, state);
        for (std::size_t r = 0; r < rows; ++r)
            out.state[r * n + i] = state[r];
        if (hasSnapshot(static_cast<int>(i))) {
            out.saved_valid[i] = 1;
            for (std::size_t r = 0; r < rows; ++r)
                out.saved[r * n + i] = saved_[7 * i + r];
            out.saved[rows * n + i] = saved_[7 * i + 6];
        }
    }
}

} // namespace openswmm::surface
