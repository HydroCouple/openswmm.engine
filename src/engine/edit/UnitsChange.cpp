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
 * @file      UnitsChange.cpp
 * @brief     Flow-units change: restate the stored numbers, or keep them and reopen.
 *
 * @details The context holds unit-bearing numbers three ways (class A internal ft/cfs, class B
 *          the authored number converted where it is used, class C the raw Geom1-4 beside derived
 *          internal geometry). A convert-values change leaves class A alone (the API boundary
 *          already restates it), restates every class B and C number with the engine's own unit
 *          factors, so the internal number each consumer computes is unchanged, then flips the
 *          option. Nothing derived is rebuilt and no object index moves.
 *
 * @ingroup engine_edit
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "UnitsChange.hpp"

#include "../controls/Controls.hpp"
#include "../core/Constants.hpp"
#include "../core/FileIO.hpp"
#include "../core/InpWriter.hpp"
#include "../core/SWMMEngine.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/openswmm_api_common.hpp"
#include "../../../include/openswmm/engine/openswmm_tables.h"
#include "../data/StorageGeometry.hpp"
#include "../hydraulics/ForceMain.hpp"
#include "../input/InputParseUtils.hpp"

#ifdef OPENSWMM_HAS_2D
#include "../2d/data/BoundaryData.hpp"
#include "../2d/data/PendingRows2D.hpp"
#include "../2d/gw/GwTransportData.hpp"
#include "../2d/infil/Infil2D.hpp"
#include "../2d/quality/SurfaceQuality2D.hpp"
#include "../2d/subsurface/SubsurfaceSections.hpp"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace openswmm::edit::units {

// ============================================================================
// Factors
// ============================================================================

namespace {

/// Values at or below this are the MISSING sentinel (-1e10) or a relative of it: never converted.
constexpr double kSentinel = -1.0e9;

/// Weir discharge in SI is computed in m³/s and divided by this (legacy M3perFT3, link.c).
double weirCubic(int sys) {
    return sys == 1 ? ucf::FT3_TO_M3 : 1.0;
}

/// Roadway weir: an SI discharge coefficient is divided by 0.552 before use (roadway.c).
double roadwayCd(int sys) {
    return sys == 1 ? 0.552 : 1.0;
}

} // namespace

/// Display number = internal number × factor, in the engine's own factors (UnitConversion.hpp).
static double factorOf(Quantity q, int sys, int fu) {
    const auto s = static_cast<std::size_t>(sys);
    switch (q) {
    case Quantity::Length:
    case Quantity::Velocity:
        return ucf::Ucf[ucf::LENGTH][s];
    case Quantity::Area: {
        const double len = ucf::Ucf[ucf::LENGTH][s];
        return len * len;
    }
    case Quantity::LandArea:
        return ucf::Ucf[ucf::LANDAREA][s];
    case Quantity::Volume:
        return ucf::Ucf[ucf::VOLUME][s];
    case Quantity::Flow:
        return ucf::Qcf[static_cast<std::size_t>(fu)];
    case Quantity::RainDepth:
        return ucf::Ucf[ucf::RAINDEPTH][s];
    case Quantity::Rainfall:
        return ucf::Ucf[ucf::RAINFALL][s];
    case Quantity::EvapRate:
        return ucf::Ucf[ucf::EVAPRATE][s];
    case Quantity::WindSpeed:
        return ucf::Ucf[ucf::WINDSPEED][s];
    case Quantity::Mass:
        return ucf::Ucf[ucf::MASS][s];
    case Quantity::MassPerLandArea:
        return ucf::Ucf[ucf::MASS][s] / ucf::Ucf[ucf::LANDAREA][s];
    case Quantity::FlowPerLength:
        return 1.0 / ucf::FLOW_TO_M3S_EXACT[static_cast<std::size_t>(fu)];
    case Quantity::MeltCoeff:
        // NativeSnow: internal = display × UCF(TEMPERATURE) / UCF(RAINFALL) (legacy snow.c:365)
        return ucf::Ucf[ucf::RAINFALL][s] / ucf::Ucf[ucf::TEMPERATURE][s];
    case Quantity::InverseRainDepth:
        return 1.0 / ucf::Ucf[ucf::RAINDEPTH][s];
    case Quantity::InverseLength:
        return 1.0 / ucf::Ucf[ucf::LENGTH][s];
    case Quantity::GwFlow:
        return ucf::Ucf[ucf::GWFLOW][s];
    case Quantity::StorageVolume:
        return sys == 1 ? ucf::FT3_TO_M3_EXACT : 1.0;
    default:
        return 1.0;
    }
}

/// One quantity's factor in the old and the new unit set. An empirical law's factor is a product
/// of powers of these, so that a coefficient converts as x / old × new, as a linear quantity does,
/// and a change and its reverse use the same two numbers.
struct Factors {
    double o = 1.0; ///< old unit set
    double n = 1.0; ///< new unit set
};
Factors operator*(Factors a, Factors b) {
    return {a.o * b.o, a.n * b.n};
}
Factors operator/(Factors a, Factors b) {
    return {a.o / b.o, a.n / b.n};
}
Factors pow(Factors a, double e) {
    return {std::pow(a.o, e), std::pow(a.n, e)};
}

// ============================================================================
// Context
// ============================================================================

/// One call's state: the two unit sets, dry-run switch, counters and the detail sink.
struct Context {
    SWMMEngine& engine;
    SimulationContext& ctx;
    int fu_old = 0;
    int fu_new = 0;
    int sys_old = 0;
    int sys_new = 0;
    bool apply = false; ///< false: count only (dry run)
    std::vector<UnitsChangeDetail>& details;
    int review_items = 0;
    int rules_changed = 0;

    /// One snapping guard level: snap the forward result only if snapping it back lands on @p v.
    template <class Fwd, class Back> static double guard1(double v, Fwd fwd, Back back) {
        const double q = fwd(v);
        const double s = snap_display(q);
        if (s == q)
            return q;
        return snap_display(back(s)) == v ? s : q;
    }

    /**
     * @brief Convert with the engine's factors and keep the nearest short decimal when the
     *        reverse change (snapping by the same rule) returns exactly @p v.
     * @details An unconditional snap breaks A → B → A for ~3.7 % of values; no snap leaves
     *          ugly tails. Two guard levels give exact round trips and snap ~21 % of values
     *          (tests/unit/engine/data/units_change/out/roundtrip_probe).
     */
    template <class Fwd, class Back> static double guarded(double v, Fwd fwd, Back back) {
        const double q = fwd(v);
        const double s = snap_display(q);
        if (s == q)
            return q;
        return guard1(s, back, fwd) == v ? s : q;
    }

    double linear(double v, Quantity q) const {
        const double fo = factorOf(q, sys_old, fu_old);
        const double fn = factorOf(q, sys_new, fu_new);
        if (fo == fn)
            return v;
        return guarded(
            v, [fo, fn](double x) { return x / fo * fn; },
            [fo, fn](double x) { return x / fn * fo; });
    }

    /// Absolute temperature: SI °C = (°F − 32) · 5/9, the inverse of 9/5 · °C + 32 (Climate).
    double temperature(double v) const {
        if (sys_old == sys_new)
            return v;
        auto toC = [](double x) { return (x - constants::F_AT_0C) * 5.0 / 9.0; };
        auto toF = [](double x) { return 9. / 5. * x + constants::F_AT_0C; };
        return sys_new == 1 ? guarded(v, toC, toF) : guarded(v, toF, toC);
    }

    /// A degree difference (ADJUSTMENTS TEMP): × 9/5 into °F (SWMMEngine adjust_temp).
    double temperatureDelta(double v) const {
        if (sys_old == sys_new)
            return v;
        auto toC = [](double x) { return x * 5.0 / 9.0; };
        auto toF = [](double x) { return x * (9.0 / 5.0); };
        return sys_new == 1 ? guarded(v, toC, toF) : guarded(v, toF, toC);
    }

    /// Restate by a law's factors (empirical coefficients): x / old × new.
    static double scaled(double v, Factors f) {
        if (f.o == f.n)
            return v;
        return guarded(
            v, [f](double x) { return x / f.o * f.n; }, [f](double x) { return x / f.n * f.o; });
    }

    double convert(double v, Quantity q) const {
        switch (q) {
        case Quantity::None:
            return v;
        case Quantity::Temperature:
            return temperature(v);
        case Quantity::TemperatureDelta:
            return temperatureDelta(v);
        default:
            return linear(v, q);
        }
    }

    static bool skip(double v) { return !std::isfinite(v) || v == 0.0 || v <= kSentinel; }

    /// An absolute temperature of 0 is a real value (0 °C is 32 °F); only zero scales to zero.
    static bool skip(double v, Quantity q) {
        return q == Quantity::Temperature ? (!std::isfinite(v) || v <= kSentinel) : skip(v);
    }

    /// Store @p nv into @p v (unless dry run); 1 when the number changes.
    int set(double& v, double nv) const {
        if (nv == v)
            return 0;
        if (apply)
            v = nv;
        return 1;
    }

    int one(double& v, Quantity q) const { return skip(v, q) ? 0 : set(v, convert(v, q)); }

    int oneScaled(double& v, Factors f) const { return skip(v) ? 0 : set(v, scaled(v, f)); }

    int vec(std::vector<double>& a, Quantity q) const {
        int n = 0;
        for (auto& v : a)
            n += one(v, q);
        return n;
    }

    template <std::size_t N>
    int col(std::vector<std::array<double, N>>& a, std::size_t k, Quantity q) const {
        int n = 0;
        for (auto& row : a)
            n += one(row[k], q);
        return n;
    }

    /// Unit-system ratio new/old of a quantity's factor.
    double ratio(Quantity q) const {
        return factorOf(q, sys_new, fu_new) / factorOf(q, sys_old, fu_old);
    }

    /// A quantity's factor in both unit sets (empirical laws).
    Factors factors(Quantity q) const {
        return {factorOf(q, sys_old, fu_old), factorOf(q, sys_new, fu_new)};
    }

    void review(const std::string& subject, const std::string& reason) {
        UnitsChangeDetail d;
        d.kind = 2;
        d.count = 1;
        d.subject = subject;
        d.before = reason;
        details.push_back(std::move(d));
        ++review_items;
    }
};

// ============================================================================
// Empirical coefficients (D5): a rule is applied only once its proof test
// (tests/unit/engine/test_units_change_empirical.cpp) shows a micro-model gives
// the same results before and after. Until then the number is left as it is and
// listed for review.
// ============================================================================

namespace {

enum class Law : int {
    WeirCd,       ///< WEIRS Cd, Cd2 and WEIR curve Cd: q = Cd·L·h^1.5 in display units
    RoadwayCd,    ///< ROADWAY weir Cd: divided by 0.552 in SI
    OutletC1,     ///< OUTLETS FUNCTIONAL C1: q = C1·h^C2 / UCF(FLOW)
    DividerCWeir, ///< DIVIDERS WEIR cWeir: q = cWeir·dh^1.5 / UCF(FLOW)
    StorageFunc,  ///< STORAGE FUNCTIONAL A0, A1: A = A0 + A1·d^A2
    LidDrain,     ///< LID_CONTROLS DRAIN Coeff: q = C·h^n / UCF(RAINFALL)
    GwFlowTerms,  ///< GROUNDWATER A1, A2, A3: (A1·Δh^B1 − A2·Δh^B2 + A3·h·h) / UCF(GWFLOW)
    Buildup,      ///< BUILDUP mass per normalizer
    Loading,      ///< LOADINGS initial buildup per land area
    Loading2D,    ///< 2D_LOADINGS initial buildup per land area (2D surface quality)
    Washoff       ///< WASHOFF EXP / RC coefficient
};

/// Laws whose proof test passes. Edited only together with that test.
bool proven(Law law) {
    switch (law) {
    case Law::WeirCd:
    case Law::RoadwayCd:
    case Law::OutletC1:
    case Law::DividerCWeir:
    case Law::StorageFunc:
    case Law::LidDrain:
    case Law::GwFlowTerms:
    case Law::Buildup:
    case Law::Loading:
    case Law::Loading2D:
    case Law::Washoff:
        // test_units_change_physics EmpiricalLawMicroModel/<law>. DividerCWeir's micro-model
        // compares the divider's own flows under steady routing (#333): kinematic-wave results
        // move with FLOW_UNITS for physically identical decks, also in the legacy solver.
        return true;
    default:
        return false;
    }
}

const char* lawName(Law law) {
    switch (law) {
    case Law::WeirCd:
        return "weir discharge coefficient";
    case Law::RoadwayCd:
        return "roadway weir discharge coefficient";
    case Law::OutletC1:
        return "outlet rating coefficient C1";
    case Law::DividerCWeir:
        return "divider weir coefficient";
    case Law::StorageFunc:
        return "functional storage coefficient";
    case Law::LidDrain:
        return "LID drain coefficient";
    case Law::GwFlowTerms:
        return "groundwater flow coefficient";
    case Law::Buildup:
        return "buildup coefficient";
    case Law::Loading:
        return "initial buildup";
    case Law::Loading2D:
        return "2D initial buildup";
    case Law::Washoff:
        return "washoff coefficient";
    }
    return "coefficient";
}

/// Apply an empirical law to one number, or list it for review when the law is not proven.
int empirical(Context& c, Law law, double& v, Factors f, const std::string& subject) {
    if (Context::skip(v) || f.o == f.n)
        return 0;
    if (!proven(law)) {
        c.review(subject, std::string("empirical ") + lawName(law) +
                              " left unchanged: no proven conversion rule");
        return 0;
    }
    return c.oneScaled(v, f);
}

/// Weir discharge in display units divided by the SI cubic factor: Cd·L^a·h^b with a + b = 2.5.
Factors weirFactors(const Context& c) {
    return Factors{weirCubic(c.sys_old), weirCubic(c.sys_new)} /
           pow(c.factors(Quantity::Length), 2.5);
}

/// A pollutant's buildup mass: lb or kg, or counts in both systems.
Factors massFactors(const Context& c, int p) {
    const auto& units = c.ctx.pollutants.units;
    if (p < 0 || static_cast<std::size_t>(p) >= units.size())
        return {};
    return units[static_cast<std::size_t>(p)] == MassUnits::COUNTS_PER_L
               ? Factors{}
               : c.factors(Quantity::Mass);
}

/// Land area as the 2D surface store measures it: exact acres or hectares per square metre
/// (SurfaceQuality2D.cpp kSqMPerAcre, kSqMPerHa), not the legacy UCF table of [LOADINGS].
Factors meshLandAreaFactors(const Context& c) {
    auto perSqM = [](int sys) { return sys == 1 ? 1.0 / 10000.0 : 1.0 / 4046.8564224; };
    return {perSqM(c.sys_old), perSqM(c.sys_new)};
}

std::string nodeName(const Context& c, int i) {
    return c.ctx.node_names.name_of(i);
}
std::string linkName(const Context& c, int j) {
    return c.ctx.link_names.name_of(j);
}

} // namespace

// ============================================================================
// Column appliers
// ============================================================================

Quantity xsectGeomQuantity(XsectShape s, int k, bool darcy_weisbach) {
    if (s == XsectShape::IRREGULAR || s == XsectShape::STREET_XSECT || s == XsectShape::DUMMY)
        return Quantity::None; // a name, or no geometry
    if (k == 1)
        return Quantity::Length; // depth, diameter, height or scale
    if (s == XsectShape::POLYGON || s == XsectShape::CUSTOM)
        return Quantity::None; // Geom2 is the open flag / the shape curve name
    if (k == 2) {
        // Hazen-Williams C is unitless; a Darcy-Weisbach roughness height is in in | mm
        // (PostParseResolver resolve_standard_section, legacy link.c:1037).
        if (s == XsectShape::FORCE_MAIN)
            return darcy_weisbach ? Quantity::RainDepth : Quantity::None;
        return Quantity::Length;
    }
    // Geom3 is a length only for these shapes (mirrors convert_inputs_to_internal).
    if (k == 3 && (s == XsectShape::RECT_TRIANG || s == XsectShape::RECT_ROUND ||
                   s == XsectShape::MODBASKETHANDLE))
        return Quantity::Length;
    return Quantity::None;
}

namespace {

int xsections(Context& c) {
    auto& L = c.ctx.links;
    int n = 0;
    const bool dw =
        c.ctx.options.force_main_eqn == static_cast<int>(forcemain::FrictionModel::DARCY_WEISBACH);
    for (int j = 0; j < c.ctx.n_links(); ++j) {
        const auto u = static_cast<std::size_t>(j);
        // A link built without the raw Geom1-4 is written from the derived (class A) fields.
        if (L.xsect_geom1[u] == 0.0)
            continue;
        double* geom[] = {&L.xsect_geom1[u], &L.xsect_geom2[u], &L.xsect_geom3[u]};
        for (int k = 1; k <= 3; ++k)
            if (const Quantity q = xsectGeomQuantity(L.xsect_shape[u], k, dw); q != Quantity::None)
                n += c.one(*geom[k - 1], q);
    }
    return n;
}

int storageGeometry(Context& c) {
    auto& S = c.ctx.node_subtypes.storages;
    int n = 0;
    for (std::size_t r = 0; r < S.shape.size(); ++r) {
        const StorageShape sh = S.shape[r];
        if (!storage_shape_is_geometric(sh))
            continue;
        n += c.one(S.p1[r], Quantity::Length);
        n += c.one(S.p2[r], Quantity::Length);
        if (sh == StorageShape::PARABOLOID) // p3 is the height; a side slope otherwise
            n += c.one(S.p3[r], Quantity::Length);
        double a = 0.0, b = 0.0, cc = 0.0;
        if (c.apply && storage_shape_coeffs(sh, S.p1[r], S.p2[r], S.p3[r], a, b, cc)) {
            S.a[r] = a;
            S.b[r] = b;
            S.c[r] = cc;
        }
    }
    return n;
}

int storageFunctional(Context& c) {
    auto& S = c.ctx.node_subtypes.storages;
    int n = 0;
    const Factors fa = c.factors(Quantity::Area);
    const Factors fl = c.factors(Quantity::Length);
    for (std::size_t r = 0; r < S.shape.size(); ++r) {
        if (S.shape[r] != StorageShape::FUNCTIONAL)
            continue;
        const std::string who = "STORAGE " + nodeName(c, S.node_idx[r]);
        n += empirical(c, Law::StorageFunc, S.c[r], fa, who + " A0");
        n += empirical(c, Law::StorageFunc, S.a[r], fa / pow(fl, S.b[r]), who + " A1");
    }
    return n;
}

int dividerWeir(Context& c) {
    auto& D = c.ctx.node_subtypes.dividers;
    int n = 0;
    const Factors r = c.factors(Quantity::Flow) / pow(c.factors(Quantity::Length), 1.5);
    for (std::size_t k = 0; k < D.cd.size(); ++k) {
        if (D.method.size() > k && D.method[k] != DividerType::WEIR)
            continue;
        n += empirical(c, Law::DividerCWeir, D.cd[k], r,
                       "DIVIDERS " + nodeName(c, D.node_idx[k]) + " cWeir");
    }
    return n;
}

int dividerDhMax(Context& c) {
    auto& D = c.ctx.node_subtypes.dividers;
    int n = 0;
    for (std::size_t k = 0; k < D.max_depth.size(); ++k)
        if (D.method.size() <= k || D.method[k] == DividerType::WEIR)
            n += c.one(D.max_depth[k], Quantity::Length);
    return n;
}

int weirCd(Context& c) {
    auto& W = c.ctx.link_subtypes.weirs;
    int n = 0;
    const Factors rw = weirFactors(c);
    const Factors rr{roadwayCd(c.sys_old), roadwayCd(c.sys_new)};
    for (std::size_t k = 0; k < W.cd.size(); ++k) {
        const std::string who = "WEIRS " + linkName(c, W.link_idx[k]);
        if (static_cast<int>(W.weir_type[k]) == 4) {
            n += empirical(c, Law::RoadwayCd, W.cd[k], rr, who + " Cd");
            continue;
        }
        n += empirical(c, Law::WeirCd, W.cd[k], rw, who + " Cd");
        n += empirical(c, Law::WeirCd, W.cd2[k], rw, who + " Cd2");
    }
    return n;
}

int outletC1(Context& c) {
    auto& O = c.ctx.link_subtypes.outlets;
    int n = 0;
    const Factors fq = c.factors(Quantity::Flow);
    const Factors fl = c.factors(Quantity::Length);
    for (std::size_t k = 0; k < O.coeff.size(); ++k) {
        if (O.curve[k] >= 0)
            continue; // tabular: the rating curve converts by type
        n += empirical(c, Law::OutletC1, O.coeff[k], fq / pow(fl, O.expon[k]),
                       "OUTLETS " + linkName(c, O.link_idx[k]) + " C1");
    }
    return n;
}

int infiltration(Context& c) {
    auto& S = c.ctx.subcatches;
    int n = 0;
    for (std::size_t i = 0; i < S.infil_model.size(); ++i) {
        switch (static_cast<InfiltrationModel>(S.infil_model[i])) {
        case InfiltrationModel::HORTON:
        case InfiltrationModel::MOD_HORTON:
            n += c.one(S.infil_p1[i], Quantity::Rainfall);  // f0
            n += c.one(S.infil_p2[i], Quantity::Rainfall);  // fmin
            n += c.one(S.infil_p5[i], Quantity::RainDepth); // Fmax
            break;
        case InfiltrationModel::GREEN_AMPT:
        case InfiltrationModel::MOD_GREEN_AMPT:
            n += c.one(S.infil_p1[i], Quantity::RainDepth); // suction
            n += c.one(S.infil_p2[i], Quantity::Rainfall);  // Ksat
            break;
        default:
            break; // CURVE_NUMBER: CN, (unused Ksat), dry days
        }
    }
    return n;
}

int lidControls(Context& c) {
    auto& L = c.ctx.lid_controls;
    int n = 0;
    n += c.col(L.surface, 0, Quantity::RainDepth);
    n += c.col(L.soil, 0, Quantity::RainDepth);
    n += c.col(L.soil, 4, Quantity::Rainfall);
    n += c.col(L.soil, 6, Quantity::RainDepth);
    n += c.col(L.storage, 0, Quantity::RainDepth);
    n += c.col(L.storage, 2, Quantity::Rainfall);
    n += c.col(L.pavement, 0, Quantity::RainDepth);
    n += c.col(L.pavement, 3, Quantity::Rainfall);
    n += c.col(L.drain, 2, Quantity::RainDepth);
    n += c.col(L.drain, 4, Quantity::RainDepth);
    n += c.col(L.drain, 5, Quantity::RainDepth);
    n += c.col(L.drainmat, 0, Quantity::RainDepth);
    const Factors fq = c.factors(Quantity::Rainfall);
    const Factors fd = c.factors(Quantity::RainDepth);
    for (std::size_t k = 0; k < L.drain.size(); ++k)
        n += empirical(c, Law::LidDrain, L.drain[k][0], fq / pow(fd, L.drain[k][1]),
                       "LID_CONTROLS " + L.names[k] + " DRAIN Coeff");
    return n;
}

int groundwaterTerms(Context& c) {
    auto& S = c.ctx.subcatches;
    int n = 0;
    const Factors fg = c.factors(Quantity::GwFlow);
    const Factors fl = c.factors(Quantity::Length);
    for (std::size_t i = 0; i < S.gw_a1.size(); ++i) {
        if (S.gw_aquifer.size() > i && S.gw_aquifer[i] < 0)
            continue;
        const std::string who = "GROUNDWATER " + c.ctx.subcatch_names.name_of(static_cast<int>(i));
        n += empirical(c, Law::GwFlowTerms, S.gw_a1[i], fg / pow(fl, S.gw_b1[i]), who + " A1");
        n += empirical(c, Law::GwFlowTerms, S.gw_a2[i], fg / pow(fl, S.gw_b2[i]), who + " A2");
        n += empirical(c, Law::GwFlowTerms, S.gw_a3[i], fg / (fl * fl), who + " A3");
    }
    return n;
}

int snowpacks(Context& c) {
    auto& P = c.ctx.snowpacks;
    int n = 0;
    for (auto* rows : {&P.plowable, &P.impervious, &P.pervious}) {
        n += c.col(*rows, 0, Quantity::MeltCoeff);   // Cmin
        n += c.col(*rows, 1, Quantity::MeltCoeff);   // Cmax
        n += c.col(*rows, 2, Quantity::Temperature); // Tbase
        n += c.col(*rows, 4, Quantity::RainDepth);   // SD0
        n += c.col(*rows, 5, Quantity::RainDepth);   // FW0
    }
    n += c.col(P.impervious, 6, Quantity::RainDepth); // SD100 (PLOWABLE [6] is SNN0)
    n += c.col(P.pervious, 6, Quantity::RainDepth);
    n += c.col(P.removal, 0, Quantity::RainDepth); // plowing depth
    return n;
}

int buildup(Context& c) {
    auto& B = c.ctx.buildup;
    int n = 0;
    const int np = c.ctx.n_pollutants();
    for (std::size_t k = 0; k < B.func_type.size(); ++k) {
        const int lu = np > 0 ? static_cast<int>(k) / np : 0;
        const int p = np > 0 ? static_cast<int>(k) % np : 0;
        const int f = B.func_type[k];
        if (f == 0)
            continue;
        const Factors norm =
            B.normalizer[k] == 1 ? c.factors(Quantity::Length) : c.factors(Quantity::LandArea);
        const Factors r = massFactors(c, p) / norm;
        const std::string who =
            "BUILDUP " + c.ctx.landuse_names.name_of(lu) + " " + c.ctx.pollutant_names.name_of(p);
        n += empirical(c, Law::Buildup, B.coeff1[k], r, who + " C1");
        if (f == 1 || f == 4) // POWER rate constant / EXT scaling factor carry mass per normalizer
            n += empirical(c, Law::Buildup, B.coeff2[k], r, who + " C2");
    }
    return n;
}

int washoff(Context& c) {
    auto& Wo = c.ctx.washoff;
    int n = 0;
    const int np = c.ctx.n_pollutants();
    for (std::size_t k = 0; k < Wo.func_type.size(); ++k) {
        const int lu = np > 0 ? static_cast<int>(k) / np : 0;
        const int p = np > 0 ? static_cast<int>(k) % np : 0;
        const std::string who = "WASHOFF " + c.ctx.landuse_names.name_of(lu) + " " +
                                c.ctx.pollutant_names.name_of(p) + " Coeff";
        if (Wo.func_type[k] == 1) // EXP: runoff rate in in/hr | mm/hr
            n += empirical(c, Law::Washoff, Wo.coeff[k],
                           Factors{} / pow(c.factors(Quantity::Rainfall), Wo.expon[k]), who);
        else if (Wo.func_type[k] == 2) // RC: flow in project flow units, load in the
                                       // concentration's mass per second in both systems
                                       // (SurfaceSpeciesKernel RATING)
            n += empirical(c, Law::Washoff, Wo.coeff[k],
                           Factors{} / pow(c.factors(Quantity::Flow), Wo.expon[k]), who);
    }
    return n;
}

int loadings(Context& c) {
    auto& S = c.ctx.subcatches;
    int n = 0;
    const int np = c.ctx.n_pollutants();
    if (np <= 0)
        return 0;
    for (std::size_t k = 0; k < S.init_loading.size(); ++k) {
        const int p = static_cast<int>(k) % np;
        const int s = static_cast<int>(k) / np;
        n += empirical(
            c, Law::Loading, S.init_loading[k], massFactors(c, p) / c.factors(Quantity::LandArea),
            "LOADINGS " + c.ctx.subcatch_names.name_of(s) + " " + c.ctx.pollutant_names.name_of(p));
    }
    return n;
}

int transects(Context& c) {
    auto& T = c.ctx.transects;
    int n = 0;
    n += c.vec(T.x_left_bank, Quantity::Length);
    n += c.vec(T.x_right_bank, Quantity::Length);
    n += c.vec(T.x_left_encroachment, Quantity::Length);
    n += c.vec(T.x_right_encroachment, Quantity::Length);
    n += c.vec(T.y_factor, Quantity::Length); // X1 elevation offset
    for (auto& v : T.stations)
        n += c.vec(v, Quantity::Length);
    for (auto& v : T.elevations)
        n += c.vec(v, Quantity::Length);
    return n;
}

int inflowBaseline(Context& c) {
    auto& I = c.ctx.ext_inflows;
    int n = 0;
    for (std::size_t k = 0; k < I.baseline.size(); ++k)
        if (input::legacy_match(I.inflow_type[k], "FLOW") ||
            input::legacy_match(I.constituent[k], "FLOW"))
            n += c.one(I.baseline[k], Quantity::Flow);
    return n;
}

int dwfAverage(Context& c) {
    auto& D = c.ctx.dwf_inflows;
    int n = 0;
    for (std::size_t k = 0; k < D.avg_value.size(); ++k)
        if (input::legacy_match(D.constituent[k], "FLOW"))
            n += c.one(D.avg_value[k], Quantity::Flow);
    return n;
}

int unitHydrographs(Context& c) {
    int n = 0;
    for (auto& e : c.ctx.unit_hyds.entries) {
        n += c.one(e.dmax, Quantity::RainDepth);
        n += c.one(e.drecov, Quantity::RainDepth);
        n += c.one(e.dinit, Quantity::RainDepth);
    }
    return n;
}

int rdiiDecay(Context& c) {
    int n = 0;
    for (auto& e : c.ctx.rdii_decay.entries) {
        n += c.one(e.k_dep, Quantity::InverseRainDepth);
        n += c.one(e.snow_ddf, Quantity::RainDepth);
    }
    return n;
}

int humidity(Context& c) {
    if (c.ctx.options.humidity_var != 1)
        return 0; // relative humidity, %
    int n = 0;
    for (double& h : c.ctx.options.humidity)
        n += c.one(h, Quantity::Temperature);
    return n;
}

template <std::size_t N> int monthly(Context& c, double (&a)[N], Quantity q) {
    int n = 0;
    for (double& v : a)
        n += c.one(v, q);
    return n;
}

} // namespace

// ============================================================================
// Control rules (D12): rewrite the numeric literal on the right of a premise
// ============================================================================

namespace {

constexpr std::string_view kRuleWords[] = {"RULE", "IF", "AND", "OR", "THEN", "ELSE", "PRIORITY"};
constexpr std::string_view kObjectWords[] = {"GAGE",    "NODE", "LINK",   "CONDUIT",   "PUMP",
                                             "ORIFICE", "WEIR", "OUTLET", "SIMULATION"};
constexpr std::string_view kAttribWords[] = {
    "DEPTH",      "MAXDEPTH", "HEAD",    "VOLUME",    "INFLOW",    "FLOW",     "FULLFLOW",
    "FULLDEPTH",  "STATUS",   "SETTING", "LENGTH",    "SLOPE",     "VELOCITY", "TIMEOPEN",
    "TIMECLOSED", "TIME",     "DATE",    "CLOCKTIME", "DAYOFYEAR", "DAY",      "MONTH"};

template <std::size_t N> int findWord(const std::string& tok, const std::string_view (&words)[N]) {
    return input::legacy_findmatch(tok, words);
}

/// Quantity a premise compares, in the restated units of Controls.cpp evaluate (:516-645).
Quantity premiseQuantity(const SimulationContext& ctx, const std::string& obj,
                         const std::string& id, const std::string& attr) {
    const int o = findWord(obj, kObjectWords);
    if (o < 0 || o == 8) // unknown, SIMULATION clock attributes
        return Quantity::None;
    if (o == 0) // GAGE: INTENSITY or n-HR_DEPTH
        return input::legacy_match(attr, "INTENSITY") ? Quantity::Rainfall : Quantity::RainDepth;
    const int a = findWord(attr, kAttribWords);
    if (o == 1) { // NODE
        switch (a) {
        case 0: // DEPTH
        case 1: // MAXDEPTH
        case 2: // HEAD
            return Quantity::Length;
        case 3: {
            const int n = ctx.node_names.find(id);
            return n >= 0 && ctx.nodes.type[static_cast<std::size_t>(n)] == NodeType::STORAGE
                       ? Quantity::StorageVolume
                       : Quantity::Volume;
        }
        case 4:
            return Quantity::Flow;
        default:
            return Quantity::None;
        }
    }
    switch (a) { // links
    case 5:      // FLOW
    case 6:      // FULLFLOW
        return Quantity::Flow;
    case 0:  // DEPTH
    case 7:  // FULLDEPTH
    case 10: // LENGTH
        return Quantity::Length;
    case 12:
        return Quantity::Velocity;
    default:
        return Quantity::None; // STATUS, SETTING, SLOPE, TIMEOPEN, TIMECLOSED
    }
}

struct Span {
    std::size_t pos = 0;
    std::size_t len = 0;
};

/// Whitespace tokens of text[b, e), stopping at a ';' comment.
std::vector<Span> spans(const std::string& text, std::size_t b, std::size_t e) {
    std::vector<Span> out;
    std::size_t i = b;
    while (i < e) {
        while (i < e && std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        if (i >= e || text[i] == ';')
            break;
        const std::size_t s = i;
        while (i < e && !std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        out.push_back({s, i - s});
    }
    return out;
}

/// Shortest decimal that reads back as exactly @p v, without an exponent in the usual range.
std::string formatNumber(double v) {
    char buf[64] = {0};
    int p = 1;
    for (; p <= 17; ++p) {
        std::snprintf(buf, sizeof(buf), "%.*g", p, v);
        if (std::strtod(buf, nullptr) == v)
            break;
    }
    const double a = std::fabs(v);
    if (std::strchr(buf, 'e') && a >= 1e-6 && a < 1e15) {
        const int mag = static_cast<int>(std::floor(std::log10(a)));
        const int decimals = std::max(0, p - 1 - mag);
        char fixed[64] = {0};
        std::snprintf(fixed, sizeof(fixed), "%.*f", decimals, v);
        if (std::strtod(fixed, nullptr) == v)
            return fixed;
    }
    return buf;
}

bool parseNumber(const std::string& s, double& v) {
    if (s.empty())
        return false;
    char* end = nullptr;
    v = std::strtod(s.c_str(), &end);
    return end && *end == '\0' && std::isfinite(v);
}

/// Names a program declares, in order: VARIABLE quantities and EXPRESSION names.
struct RuleNames {
    std::map<std::string, Quantity> variables;
    std::set<std::string> expressions;
};

struct RuleRewrite {
    std::string name;
    std::string text;
    int literals = 0;
    bool uses_expression = false;
    std::vector<std::pair<std::string, Quantity>>
        curves;                      ///< CURVE actions with the premise quantity
    std::vector<std::string> series; ///< TIMESERIES actions
};

/// Rewrite one stored rule block; @p names carries VARIABLE / EXPRESSION lines across blocks.
RuleRewrite rewriteRule(const Context& c, const std::string& block, RuleNames& names) {
    RuleRewrite out;
    std::string text = block;
    bool in_premise = false;
    Quantity first_premise = Quantity::None;
    bool have_first = false;
    std::size_t b = 0;
    while (b <= text.size()) {
        std::size_t e = text.find('\n', b);
        if (e == std::string::npos)
            e = text.size();
        const auto t = spans(text, b, e);
        auto tok = [&](std::size_t k) {
            return k < t.size() ? text.substr(t[k].pos, t[k].len) : std::string();
        };
        if (!t.empty()) {
            const std::string kw0 = tok(0);
            std::string kw;
            if (input::legacy_match(kw0, "VARIABLE"))
                kw = "VARIABLE";
            else if (input::legacy_match(kw0, "EXPRESSION"))
                kw = "EXPRESSION";
            else {
                const int r = findWord(kw0, kRuleWords);
                kw = r >= 0 ? std::string(kRuleWords[r]) : std::string();
            }
            if (kw == "VARIABLE" && t.size() >= 5) {
                // VARIABLE <name> = <object> <id> <attribute> | SIMULATION <attribute>
                names.variables[tok(1)] = premiseQuantity(c.ctx, tok(3), tok(4), tok(5));
            } else if (kw == "EXPRESSION" && t.size() >= 2) {
                names.expressions.insert(tok(1));
            } else if (kw == "RULE") {
                out.name = tok(1);
                in_premise = false;
            } else if (kw == "IF" || ((kw == "AND" || kw == "OR") && in_premise)) {
                in_premise = true;
                std::size_t k = 1;
                Quantity q = Quantity::None;
                const std::string lhs = tok(k);
                if (names.expressions.count(lhs)) {
                    out.uses_expression = true;
                    k += 1;
                } else if (names.variables.count(lhs)) {
                    q = names.variables[lhs];
                    k += 1;
                } else {
                    const int o = findWord(lhs, kObjectWords);
                    if (o == 8) { // SIMULATION attribute
                        k += 2;
                    } else if (o >= 0) {
                        q = premiseQuantity(c.ctx, lhs, tok(k + 1), tok(k + 2));
                        k += 3;
                    }
                }
                if (!have_first) {
                    first_premise = q;
                    have_first = true;
                }
                k += 1; // relational operator
                if (k < t.size() && q != Quantity::None) {
                    const std::string rhs = tok(k);
                    double v = 0.0;
                    if (!names.variables.count(rhs) && findWord(rhs, kObjectWords) < 0 &&
                        parseNumber(rhs, v)) {
                        const double nv = c.convert(v, q);
                        if (nv != v) {
                            const std::string s = formatNumber(nv);
                            text.replace(t[k].pos, t[k].len, s);
                            e = e + s.size() - t[k].len;
                            ++out.literals;
                        }
                    }
                }
            } else if (kw == "THEN" || kw == "ELSE" || kw == "AND" || kw == "OR") {
                in_premise = false;
                // <object> <id> <attribute> = CURVE <name> | TIMESERIES <name> | PID ...
                for (std::size_t k = 1; k + 1 < t.size(); ++k) {
                    if (input::legacy_match(tok(k), "CURVE"))
                        out.curves.emplace_back(tok(k + 1), first_premise);
                    else if (input::legacy_match(tok(k), "TIMESERIES"))
                        out.series.push_back(tok(k + 1));
                }
            }
        }
        if (e >= text.size())
            break;
        b = e + 1;
    }
    out.text = std::move(text);
    return out;
}

/// Parse a whole program with a throw-away rule engine (swmm_control_validate_rule's check).
bool programParses(SimulationContext& ctx, const std::vector<std::string>& blocks) {
    std::string program;
    for (const auto& s : blocks) {
        program += s;
        program += '\n';
    }
    controls::ControlEngine sandbox;
    return sandbox.parseRuleText(program, ctx) >= 0;
}

} // namespace

// ============================================================================
// Curves by type, time series and control curves by consumer
// ============================================================================

namespace {

struct Use {
    Quantity q = Quantity::None; ///< a series' values, or a curve's x
    std::string who;
    Quantity y = Quantity::None; ///< a curve's y, when its consumer fixes both axes
};

using Uses = std::map<int, std::vector<Use>>;

void addUse(const Context& c, Uses& uses, const std::string& name, bool series, Quantity q,
            std::string who, Quantity y = Quantity::None) {
    if (name.empty())
        return;
    const int t = c.ctx.tables.find_by_kind(name, series);
    if (t >= 0)
        uses[t].push_back({q, std::move(who), y});
}

Uses consumers(Context& c, const std::vector<RuleRewrite>& rules) {
    Uses uses;
    auto& ctx = c.ctx;
    for (int g = 0; g < ctx.n_gages(); ++g) {
        const auto u = static_cast<std::size_t>(g);
        if (ctx.gages.source[u] != RainSource::TIMESERIES)
            continue;
        const Quantity q = ctx.gages.rain_type[u] == 0 ? Quantity::Rainfall : Quantity::RainDepth;
        const std::string who = "RAINGAGES " + ctx.gage_names.name_of(g);
        if (ctx.gages.ts_index[u] >= 0)
            uses[ctx.gages.ts_index[u]].push_back({q, who});
        else
            addUse(c, uses, ctx.gages.ts_name[u], true, q, who);
    }
    for (std::size_t k = 0; k < ctx.ext_inflows.ts_name.size(); ++k) {
        const bool flow = input::legacy_match(ctx.ext_inflows.inflow_type[k], "FLOW") ||
                          input::legacy_match(ctx.ext_inflows.constituent[k], "FLOW");
        addUse(c, uses, ctx.ext_inflows.ts_name[k], true, flow ? Quantity::Flow : Quantity::None,
               "INFLOWS " + ctx.ext_inflows.node_name[k] + " " + ctx.ext_inflows.constituent[k]);
    }
    const auto& O = ctx.node_subtypes.outfalls;
    for (std::size_t r = 0; r < O.bc_type.size(); ++r)
        if (O.bc_type[r] == OutfallType::TIMESERIES) {
            const std::string who = "OUTFALLS " + nodeName(c, O.node_idx[r]);
            if (O.param[r] >= 0.0 && O.param_name[r].empty())
                uses[static_cast<int>(O.param[r])].push_back({Quantity::Length, who});
            else
                addUse(c, uses, O.param_name[r], true, Quantity::Length, who);
        }
    const auto& opt = ctx.options;
    if (opt.evap_type == 2)
        addUse(c, uses, opt.evap_ts_name, true, Quantity::EvapRate, "EVAPORATION TIMESERIES");
    if (opt.temp_source == 1)
        addUse(c, uses, opt.temp_ts_name, true, Quantity::Temperature, "TEMPERATURE TIMESERIES");
    if (opt.humidity_type == 2)
        addUse(c, uses, opt.humidity_ts_name, true,
               opt.humidity_var == 1 ? Quantity::Temperature : Quantity::None,
               "TEMPERATURE HUMIDITY TIMESERIES");
    for (std::size_t k = 0; k < ctx.buildup.func_type.size(); ++k)
        if (ctx.buildup.func_type[k] == 4 && ctx.buildup.coeff3[k] >= 0.0)
            uses[static_cast<int>(ctx.buildup.coeff3[k])].push_back(
                {Quantity::None, "BUILDUP EXT (scaled by its C2)"});
    for (std::size_t k = 0; k < ctx.lid_controls.drain_curve.size(); ++k)
        addUse(c, uses, ctx.lid_controls.drain_curve[k], false, Quantity::RainDepth,
               "LID_CONTROLS " + ctx.lid_controls.names[k] + " DRAIN curve");
    for (const auto& r : rules) {
        for (const auto& [name, q] : r.curves)
            addUse(c, uses, name, false, q, "CONTROLS rule " + r.name);
        for (const auto& name : r.series)
            addUse(c, uses, name, true, Quantity::None, "CONTROLS rule " + r.name);
    }
#ifdef OPENSWMM_HAS_2D
    // 2D boundaries: stage series and rating stage follow FLOW_UNITS (SurfaceRouter2D.cpp:394);
    // flow is display flow units per metre of edge, scaled by the exact factor (:404).
    const auto& io = ctx.twod_io;
    if (io.pending_bc)
        for (const auto& r : *io.pending_bc) {
            const std::string who =
                "2D_BOUNDARY_CONDITIONS " + std::to_string(r.tri) + " " + std::to_string(r.edge);
            switch (static_cast<twoD::BoundaryType>(r.bc_type)) {
            case twoD::BoundaryType::SPECIFIED_STAGE:
                addUse(c, uses, r.name, true, Quantity::Length, who);
                break;
            case twoD::BoundaryType::SPECIFIED_FLOW:
                addUse(c, uses, r.name, true, Quantity::FlowPerLength, who);
                break;
            case twoD::BoundaryType::RATING_CURVE:
                addUse(c, uses, r.name, false, Quantity::Length, who, Quantity::FlowPerLength);
                break;
            default:
                break;
            }
        }
    // Groundwater: a HEAD series is a project length (GwBoundaryForcing.cpp:130); FLOW series
    // are m3/s and quality series are concentrations, in either unit system.
    if (io.aquifer)
        for (const auto& b : io.aquifer->boundaries)
            addUse(c, uses, b.series, true, b.head ? Quantity::Length : Quantity::None,
                   "2D_AQUIFER_BOUNDARIES " + std::to_string(b.cell + 1) + " " +
                       std::to_string(b.edge));
    if (io.gw) {
        for (const auto& b : io.gw->boundary_quality)
            addUse(c, uses, b.ts_name, true, Quantity::None, "GW_BOUNDARY_QUALITY " + b.species);
        for (const auto& src : io.gw->sources) {
            addUse(c, uses, src.flow_ts, true, Quantity::None, "GW_SOURCES " + src.name + " FLOW");
            for (const auto& t : src.species)
                addUse(c, uses, t.ts_name, true, Quantity::None,
                       "GW_SOURCES " + src.name + " " + t.species);
        }
    }
#endif
    return uses;
}

struct Axes {
    Quantity x = Quantity::None;
    Quantity y = Quantity::None;
    bool weir_cd = false; ///< y is a weir discharge coefficient (empirical)
};

Axes curveAxes(TableType t) {
    switch (t) {
    case TableType::CURVE_STORAGE:
        return {Quantity::Length, Quantity::Area};
    case TableType::CURVE_DIVERSION:
        return {Quantity::Flow, Quantity::Flow};
    case TableType::CURVE_RATING:
        return {Quantity::Length, Quantity::Flow};
    case TableType::CURVE_TIDAL:
        return {Quantity::None, Quantity::Length};
    case TableType::CURVE_PUMP1:
        return {Quantity::Volume, Quantity::Flow};
    case TableType::CURVE_PUMP2:
    case TableType::CURVE_PUMP3:
    case TableType::CURVE_PUMP4:
    case TableType::CURVE_PUMP5:
        return {Quantity::Length, Quantity::Flow};
    case TableType::CURVE_WEIR:
        return {Quantity::Length, Quantity::None, true};
    default:
        return {}; // SHAPE, XPOLYGON: normalised; CONTROL and TIMESERIES go by consumer
    }
}

std::string listConsumers(const std::vector<Use>& v) {
    std::string s;
    for (const auto& u : v) {
        if (!s.empty())
            s += ", ";
        s += u.who;
    }
    return s;
}

/// Convert every table; returns {curve values, series values}.
std::pair<int, int> tables(Context& c, const Uses& uses) {
    int ncurve = 0, nseries = 0;
    auto& T = c.ctx.tables.tables;
    for (std::size_t i = 0; i < T.size(); ++i) {
        auto& tb = T[i];
        const bool series = tb.type == TableType::TIMESERIES;
        const auto it = uses.find(static_cast<int>(i));
        bool two_axes = false; // a curve whose consumer fixes both axes (a 2D boundary)
        if (!series && it != uses.end())
            for (const auto& u : it->second)
                two_axes = two_axes || u.y != Quantity::None;
        const bool by_consumer = series || tb.type == TableType::CURVE_CONTROL || two_axes;
        const std::string who = std::string(series ? "TIMESERIES " : "CURVES ") + tb.id;
        if (!by_consumer) {
            Axes a = curveAxes(tb.type);
            if (tb.type == TableType::CURVE_PUMP1) {
                // The wet-well volume reads as the inlet node's volume (StorageVolume).
                const auto& P = c.ctx.link_subtypes.pumps;
                int storage = 0, other = 0;
                for (std::size_t k = 0; k < P.curve.size(); ++k) {
                    if (P.curve[k] != static_cast<int>(i))
                        continue;
                    const int n1 = c.ctx.links.node1[static_cast<std::size_t>(P.link_idx[k])];
                    (n1 >= 0 && c.ctx.nodes.type[static_cast<std::size_t>(n1)] == NodeType::STORAGE
                         ? storage
                         : other)++;
                }
                if (storage > 0 && other > 0) {
                    c.review(who, "pump curve used by wet wells that are storage nodes and "
                                  "junctions, whose volumes read differently: left unchanged");
                    continue;
                }
                if (storage > 0)
                    a.x = Quantity::StorageVolume;
            }
            ncurve += c.vec(tb.x, a.x);
            ncurve += c.vec(tb.y, a.y);
            if (a.weir_cd) {
                for (double& v : tb.y)
                    ncurve += empirical(c, Law::WeirCd, v, weirFactors(c), who + " Cd");
            }
            continue;
        }
        std::set<std::pair<Quantity, Quantity>> kinds;
        if (it != uses.end())
            for (const auto& u : it->second)
                kinds.insert({u.q, u.y});
        if (kinds.empty()) {
            c.review(who, "no consumer: left unchanged");
            continue;
        }
        if (kinds.size() > 1) {
            c.review(who, "consumers of different quantities (" + listConsumers(it->second) +
                              "): left unchanged");
            continue;
        }
        const auto [q, qy] = *kinds.begin();
        if (q == Quantity::None && qy == Quantity::None)
            continue;
        if (tb.is_file_based) {
            c.review(who, "values in an external file (" + std::string(tb.file_path) +
                              "): not opened, left unchanged");
            continue;
        }
        if (series) {
            nseries += c.vec(tb.y, q);
        } else {
            ncurve += c.vec(tb.x, q); // control curve: x is the controller's value
            if (qy != Quantity::None)
                ncurve += c.vec(tb.y, qy);
        }
    }
    return {ncurve, nseries};
}

} // namespace

// ============================================================================
// The table
// ============================================================================

namespace {

constexpr const char* kClassA = "class A: stored in ft / cfs, the API restates it";

/// Section-level appliers that the per-column rows share.
int optionsRows(Context& c) {
    auto& o = c.ctx.options;
    int n = 0;
    n += c.one(o.min_surf_area, Quantity::Area);
    n += c.one(o.head_tol, Quantity::Length);
    n += c.one(o.fv.cell_length, Quantity::Length);
    n += c.one(o.fv.slot_celerity, Quantity::Velocity); // 0 = default, not converted
    n += c.one(o.fv.dispersion, Quantity::Area);        // L²/s
    n += c.one(o.tpa_celerity, Quantity::Velocity);
    return n;
}

} // namespace

const std::vector<FieldRow>& fieldTable() {
    using Q = Quantity;
    using S = Store;
    using R = Rule;
    static const std::vector<FieldRow> rows = {
        // OPTIONS
        {"OPTIONS", "MIN_SURFAREA", Q::Area, S::Raw, R::Linear, "",
         +[](Context& c) { return optionsRows(c); }},
        {"OPTIONS", "HEAD_TOLERANCE", Q::Length, S::Raw, R::Linear, "with MIN_SURFAREA", nullptr},
        {"OPTIONS", "FV_CELL_LENGTH", Q::Length, S::Raw, R::Linear, "with MIN_SURFAREA", nullptr},
        {"OPTIONS", "FV_SLOT_CELERITY", Q::Velocity, S::Raw, R::Linear,
         "with MIN_SURFAREA; 0 = default", nullptr},
        {"OPTIONS", "FV_DISPERSION", Q::Area, S::Raw, R::Linear, "with MIN_SURFAREA; L2/s",
         nullptr},
        {"OPTIONS", "TPA_CELERITY", Q::Velocity, S::Raw, R::Linear, "with MIN_SURFAREA", nullptr},
        {"OPTIONS", "DPS_CELERITY", Q::None, S::Raw, R::None,
         "m/s in both unit systems (DynamicWave.cpp:993)", nullptr},
        {"OPTIONS", "FLOW_UNITS", Q::None, S::None, R::None, "the option this call changes",
         nullptr},
        {"OPTIONS", "Option Value", Q::None, S::None, R::None, "header words; the keys follow",
         nullptr},
        {"OPTIONS",
         "FLOW_ROUTING INFILTRATION LINK_OFFSETS ALLOW_PONDING SKIP_STEADY_STATE IGNORE_RAINFALL IGNORE_SNOWMELT "
         "IGNORE_GROUNDWATER IGNORE_RDII IGNORE_ROUTING IGNORE_QUALITY IGNORE_2D INERTIAL_DAMPING NORMAL_FLOW_LIMITED "
         "FORCE_MAIN_EQUATION SURCHARGE_METHOD UNSTEADY_FRICTION SLOPE_WEIGHTING COMPATIBILITY RUNOFF_ODE_SOLVER "
         "OUTFALL_BACKFLOW_QUALITY HEAT_TRANSPORT WATER_AGE QUALITY_SOLVER DISPERSION NODE_CONTINUITY "
         "REPORT_SIGNED_HEADS VIRTUAL_JUNCTION_MOMENTUM XSECT_GEOMETRY WRITE_ABSOLUTE_PATHS ANDERSON_ACCEL CRS TEMPDIR "
         "FV_RIEMANN FV_ORDER FV_LIMITER FV_SCALAR_SCHEME FV_TIME_INTEGRATION FV_BACKEND FV_LTS FV_JUNCTION_MODEL "
         "FV_NODE_COUPLING FV_NODE_CELL_COUPLING FV_NODE_PICARD FV_PRESSURE_CLOSURE FV_PRESSURIZED_IMPLICIT "
         "FV_STRUCTURE_COUPLING FV_COMPACTION RECORD_MODULATED_CONTROLS",
         Q::None, S::None, R::None, "switches, methods, names and paths", nullptr},
        {"OPTIONS",
         "START_DATE START_TIME REPORT_START_DATE REPORT_START_TIME END_DATE END_TIME SWEEP_START SWEEP_END DRY_DAYS "
         "REPORT_STEP WET_STEP DRY_STEP ROUTING_STEP RULE_STEP LENGTHENING_STEP MINIMUM_STEP QUALITY_STEP "
         "DPS_DECAY_TIME FV_NODE_DT FV_NODE_FEEDBACK_DT FV_CFL_CENSUS_INTERVAL",
         Q::None, S::None, R::None, "dates, times and steps", nullptr},
        {"OPTIONS",
         "MIN_SLOPE VARIABLE_STEP MAX_TRIALS SYS_FLOW_TOL LAT_FLOW_TOL THREADS UF_K3 DPS_ALPHA FV_MIN_CELLS FV_CFL "
         "FV_MIN_PARALLEL_CELLS FV_LTS_MAX_TIERS FV_LTS_CROWN_TIER MAX_SEGMENTS_PER_LINK RWPT_SEED PRESSURE_RATIO "
         "MODULATED_CONTROL_TOLERANCE",
         Q::None, S::None, R::None, "counts, percents, fractions and dimensionless factors",
         nullptr},
        {"OPTIONS",
         "WATER_DENSITY WATER_SPECIFIC_HEAT_CAPACITY WIND_FUNC_COEFF_A WIND_FUNC_COEFF_B", Q::None,
         S::None, R::None,
         "heat constants, SI in both unit systems (SimulationOptions.hpp:444-457)", nullptr},
        // Nodes
        {"JUNCTIONS", "Name Elev MaxDepth InitDepth SurDepth Aponded StorageArea", Q::Length,
         S::Internal, R::None, kClassA, nullptr},
        {"VIRTUAL_JUNCTIONS", "Name Elev RimDepth", Q::Length, S::Internal, R::None, kClassA,
         nullptr},
        {"INLET_JUNCTIONS", "Name Elev Rim", Q::Length, S::Internal, R::None, kClassA, nullptr},
        {"OUTFALLS", "Name Elev Stage Type Gated Route To", Q::Length, S::Internal, R::None,
         kClassA, nullptr},
        {"OUTFALLS", "Data", Q::Length, S::Text, R::ByConsumer, "converted in CURVES / TIMESERIES",
         nullptr},
        {"DIVIDERS", "Name Elev DivLink Type Cutoff MaxDepth InitDepth SurDepth Aponded", Q::Length,
         S::Internal, R::None, kClassA, nullptr},
        {"DIVIDERS", "dhMax", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) { return dividerDhMax(c); }},
        {"DIVIDERS", "cWeir", Q::None, S::Raw, R::PowerLaw, "cWeir x r(FLOW) / r(LENGTH)^1.5",
         +[](Context& c) { return dividerWeir(c); }},
        {"DIVIDERS", "Curve", Q::Flow, S::Text, R::ByCurveType, "converted in CURVES", nullptr},
        {"STORAGE", "Name Elev MaxDepth InitDepth SurDepth Shape", Q::Length, S::Internal, R::None,
         kClassA, nullptr},
        {"STORAGE", "Curve", Q::Area, S::Text, R::ByCurveType, "converted in CURVES", nullptr},
        {"STORAGE", "A1 A0", Q::Area, S::Raw, R::PowerLaw, "A0 x r(L)^2, A1 x r(L)^(2-A2)",
         +[](Context& c) { return storageFunctional(c); }},
        {"STORAGE", "A2", Q::None, S::Raw, R::None, "exponent", nullptr},
        {"STORAGE", "L W Z", Q::Length, S::Raw, R::Linear,
         "Z is a side slope except the PARABOLIC height; derived coefficients recomputed",
         +[](Context& c) { return storageGeometry(c); }},
        {"STORAGE", "Fevap IMD", Q::None, S::Raw, R::None, "fractions", nullptr},
        {"STORAGE", "Psi", Q::RainDepth, S::Raw, R::Linear, "",
         +[](Context& c) {
             return c.vec(c.ctx.node_subtypes.storages.exfil_suction, Q::RainDepth);
         }},
        {"STORAGE", "Ksat", Q::Rainfall, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.node_subtypes.storages.exfil_ksat, Q::Rainfall); }},
        // Links
        {"CONDUITS", "Name FromNode ToNode Length InOffset OutOffset InitFlow MaxFlow", Q::Length,
         S::Internal, R::None, kClassA, nullptr},
        {"CONDUITS", "Roughness", Q::None, S::Raw, R::None, "Manning n", nullptr},
        {"PUMPS", "Name FromNode ToNode Status Startup Shutoff", Q::Length, S::Internal, R::None,
         kClassA, nullptr},
        {"PUMPS", "PumpCurve", Q::Flow, S::Text, R::ByCurveType, "converted in CURVES", nullptr},
        {"ORIFICES", "Name FromNode ToNode Type Offset Gated", Q::Length, S::Internal, R::None,
         kClassA, nullptr},
        {"ORIFICES", "Cd CloseTime", Q::None, S::Raw, R::None, "Cd used in internal ft; hours",
         nullptr},
        {"WEIRS", "Name FromNode ToNode Type CrestHt RoadWidth Gated Surcharge RoadSurf", Q::Length,
         S::Internal, R::None, kClassA, nullptr},
        {"WEIRS", "Cd EndCoeff", Q::None, S::Raw, R::PowerLaw,
         "Cd x k(new) / (k(old) r(L)^2.5); ROADWAY Cd x 0.552 ratio",
         +[](Context& c) { return weirCd(c); }},
        {"WEIRS", "EndCon", Q::None, S::Raw, R::None, "count", nullptr},
        {"WEIRS", "Coeff.Curve", Q::None, S::Text, R::ByCurveType, "converted in CURVES", nullptr},
        {"OUTLETS", "Name FromNode ToNode Offset Type", Q::Length, S::Internal, R::None, kClassA,
         nullptr},
        {"OUTLETS", "Coeff", Q::None, S::Raw, R::PowerLaw, "C1 x r(FLOW) / r(L)^C2",
         +[](Context& c) { return outletC1(c); }},
        {"OUTLETS", "Expon", Q::None, S::Raw, R::None, "exponent", nullptr},
        {"OUTLETS", "Curve", Q::Flow, S::Text, R::ByCurveType, "converted in CURVES", nullptr},
        {"XSECTIONS", "Geom1 Geom2 Geom3 Geom4", Q::Length, S::Dual, R::Linear,
         "raw Geom by shape; derived geometry untouched", +[](Context& c) { return xsections(c); }},
        {"XSECTIONS", "Link Shape Barrels Culvert", Q::None, S::Raw, R::None, "counts, codes",
         nullptr},
        {"LOSSES", "Link Kentry Kexit Kavg Flap", Q::None, S::Raw, R::None, "loss coefficients",
         nullptr},
        {"LOSSES", "Seepage", Q::Rainfall, S::Internal, R::None, kClassA, nullptr},
        {"TRANSECTS", "Xleft Xright Lencr Rencr Eoffset Station Elevation", Q::Length, S::Raw,
         R::Linear, "", +[](Context& c) { return transects(c); }},
        {"TRANSECTS", "Nleft Nright Nchanl Lfactor Wfactor", Q::None, S::Raw, R::None,
         "roughness, multipliers", nullptr},
        {"STREETS", "Tcrown Hcurb a Wdep Tback", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) {
             auto& s = c.ctx.streets;
             return c.vec(s.t_crown, Q::Length) + c.vec(s.h_curb, Q::Length) +
                    c.vec(s.gutter_depres, Q::Length) + c.vec(s.gutter_width, Q::Length) +
                    c.vec(s.back_width, Q::Length);
         }},
        {"STREETS", "Name Sx nRoad Sides Sback nBack", Q::None, S::Raw, R::None,
         "percents, roughness, count", nullptr},
        {"INLETS", "Length Width CurbLength CurbHeight", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) {
             auto& s = c.ctx.inlets;
             return c.vec(s.length, Q::Length) + c.vec(s.width, Q::Length) +
                    c.vec(s.curb_length, Q::Length) + c.vec(s.curb_height, Q::Length);
         }},
        {"INLETS", "SplashVeloc", Q::Velocity, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.inlets.splash_veloc, Q::Velocity); }},
        {"INLETS", "Name Type OpenArea GrateType ThroatType Curve", Q::None, S::Raw, R::None,
         "fraction, keywords; CUSTOM curve converted in CURVES", nullptr},
        {"INLET_USAGE", "Qmax", Q::Flow, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.inlet_usages.flow_limit, Q::Flow); }},
        {"INLET_USAGE", "aLocal wLocal", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) {
             return c.vec(c.ctx.inlet_usages.local_depress, Q::Length) +
                    c.vec(c.ctx.inlet_usages.local_width, Q::Length);
         }},
        {"INLET_USAGE", "Link Inlet Node #Inlets %Clog Placement", Q::None, S::Raw, R::None,
         "count, percent, keyword", nullptr},
        // Inflows
        {"INFLOWS", "Baseline", Q::Flow, S::Raw, R::Linear,
         "FLOW rows; concentration and mass rows none",
         +[](Context& c) { return inflowBaseline(c); }},
        {"INFLOWS", "Node Constituent Type Mfactor Sfactor Pattern", Q::None, S::Raw, R::None,
         "multipliers", nullptr},
        {"INFLOWS", "TimeSeries", Q::Flow, S::Text, R::ByConsumer, "converted in TIMESERIES",
         nullptr},
        {"DWF", "AvgValue", Q::Flow, S::Raw, R::Linear, "FLOW rows; concentrations none",
         +[](Context& c) { return dwfAverage(c); }},
        {"DWF", "Node Constituent Pat1 Pat2 Pat3 Pat4", Q::None, S::Text, R::None, "names",
         nullptr},
        {"RDII", "SewerArea", Q::LandArea, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.rdii_assigns.sewer_area, Q::LandArea); }},
        {"RDII", "Node UnitHyd", Q::None, S::Text, R::None, "names", nullptr},
        {"HYDROGRAPHS", "Dmax Drecov Dinit", Q::RainDepth, S::Raw, R::Linear, "",
         +[](Context& c) { return unitHydrographs(c); }},
        {"HYDROGRAPHS", "Name Month/Gage Response R T K", Q::None, S::Raw, R::None,
         "fraction, hours, ratio", nullptr},
        {"RDII_DECAY", "k_dep", Q::InverseRainDepth, S::Raw, R::Linear, "per display rain depth",
         +[](Context& c) { return rdiiDecay(c); }},
        {"RDII_DECAY", "snow_ddf", Q::RainDepth, S::Raw, R::Linear, "with k_dep", nullptr},
        {"RDII_DECAY", "k_0 k_T T_ref theta_rec T_freeze snow_T", Q::None, S::Raw, R::None,
         "per hour, deg C fixed", nullptr},
        {"CURVES", "Name Type X-Value Y-Value", Q::None, S::Raw, R::ByCurveType,
         "by curve type; CONTROL by consumer", nullptr},
        {"TIMESERIES", "Name Date/Time Value", Q::None, S::Raw, R::ByConsumer,
         "by consumer; mixed or unused left for review", nullptr},
        {"CONTROLS", "premise value", Q::None, S::Text, R::ByConsumer,
         "literal on the right of a premise, by its attribute", nullptr},
        // Hydrology
        {"RAINGAGES", "Name Format Intvl SCF Source", Q::None, S::Raw, R::None, "time, multiplier",
         nullptr},
        {"RAINGAGES", "File", Q::None, S::Text, R::Review,
         "external rain file: carries its own units keyword", nullptr},
        {"SUBCATCHMENTS", "Area", Q::LandArea, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.subcatches.area, Q::LandArea); }},
        {"SUBCATCHMENTS", "Width", Q::Length, S::Internal, R::None, kClassA, nullptr},
        {"SUBCATCHMENTS", "CurbLen", Q::Length, S::Raw, R::Linear, "buildup normaliser",
         +[](Context& c) { return c.vec(c.ctx.subcatches.curb_length, Q::Length); }},
        {"SUBCATCHMENTS", "Name RainGage Outlet %Imperv %Slope Snowpack RainScale SnowScale",
         Q::None, S::Raw, R::None, "percents", nullptr},
        {"SUBAREAS", "S-Imperv S-Perv", Q::RainDepth, S::Raw, R::Linear, "",
         +[](Context& c) {
             return c.vec(c.ctx.subcatches.ds_imperv, Q::RainDepth) +
                    c.vec(c.ctx.subcatches.ds_perv, Q::RainDepth);
         }},
        {"SUBAREAS", "Subcatch N-Imperv N-Perv %ZeroImp RouteTo PctRouted", Q::None, S::Raw,
         R::None, "roughness, percents", nullptr},
        {"INFILTRATION", "Param1 Param2 Param5", Q::Rainfall, S::Raw, R::Linear,
         "by model: Horton f0 fmin Fmax, Green-Ampt suction Ksat, CN none",
         +[](Context& c) { return infiltration(c); }},
        {"INFILTRATION", "Subcatch Param3 Param4", Q::None, S::Raw, R::None,
         "decay 1/hr, IMD, days", nullptr},
        {"LID_CONTROLS", "StorHt Thick Ksat Suction Offset hOpen hClose", Q::RainDepth, S::Raw,
         R::Linear, "per layer", +[](Context& c) { return lidControls(c); }},
        {"LID_CONTROLS", "DRAIN Coeff", Q::None, S::Raw, R::PowerLaw,
         "C x r(RAINFALL) / r(RAINDEPTH)^n; with StorHt", nullptr},
        {"LID_CONTROLS",
         "Name Type/Layer Parameters fractions roughness slopes clog regen delay expon", Q::None,
         S::Raw, R::None,
         "names, fractions, Manning n, slopes, clogging factors, days and exponents", nullptr},
        {"LID_USAGE", "Area", Q::Area, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.lid_usage.area, Q::Area); }},
        {"LID_USAGE", "Width", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) { return c.vec(c.ctx.lid_usage.width, Q::Length); }},
        {"LID_USAGE", "Subcatch LID Number InitSat FromImp ToPerv RptFile DrainTo FromPerv",
         Q::None, S::Raw, R::None, "names, counts, percents, switches and a file name", nullptr},
        {"AQUIFERS", "Ksat Seepage", Q::Rainfall, S::Raw, R::Linear, "",
         +[](Context& c) {
             auto& a = c.ctx.aquifers;
             return c.vec(a.conductivity, Q::Rainfall) + c.vec(a.lower_loss, Q::Rainfall);
         }},
        {"AQUIFERS", "Tslope ETs Ebot Egw", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) {
             auto& a = c.ctx.aquifers;
             return c.vec(a.tension_slope, Q::Length) + c.vec(a.lower_evap, Q::Length) +
                    c.vec(a.bottom_elev, Q::Length) + c.vec(a.water_table_elev, Q::Length);
         }},
        {"AQUIFERS", "Name Porosity WiltPoint FieldCap Kslope ETu Umc ETupat", Q::None, S::Raw,
         R::None, "fractions", nullptr},
        {"GROUNDWATER", "SurfElev Dsw Egwt Ebot Wgw", Q::Length, S::Raw, R::Linear, "MISSING kept",
         +[](Context& c) {
             auto& s = c.ctx.subcatches;
             return c.vec(s.gw_surf_elev, Q::Length) + c.vec(s.gw_tw, Q::Length) +
                    c.vec(s.gw_hstar, Q::Length) + c.vec(s.gw_bot_elev, Q::Length) +
                    c.vec(s.gw_wt_elev, Q::Length);
         }},
        {"GROUNDWATER", "A1 A2 A3", Q::GwFlow, S::Raw, R::PowerLaw,
         "A x r(GWFLOW) / r(L)^B; A3 / r(L)^2", +[](Context& c) { return groundwaterTerms(c); }},
        {"GROUNDWATER", "Subcatchment Aquifer Node B1 B2 Umc", Q::None, S::Raw, R::None,
         "exponents, fraction", nullptr},
        {"GWF", "expression", Q::None, S::Text, R::Review, "custom groundwater flow expression",
         nullptr},
        {"SNOWPACKS", "Cmin Cmax Tbase SD0 FW0 SD100 Dplow", Q::MeltCoeff, S::Raw, R::Linear,
         "melt coefficients use the engine factor UCF(RAINFALL)/UCF(TEMPERATURE)",
         +[](Context& c) { return snowpacks(c); }},
        {"SNOWPACKS", "Name Surface Parameters FWF SNN0 removal fractions", Q::None, S::Raw,
         R::None, "fractions", nullptr},
        {"EVAPORATION", "CONSTANT MONTHLY", Q::EvapRate, S::Raw, R::Linear, "",
         +[](Context& c) { return monthly(c, c.ctx.options.evap_values, Q::EvapRate); }},
        {"EVAPORATION", "TIMESERIES", Q::EvapRate, S::Text, R::ByConsumer,
         "converted in TIMESERIES", nullptr},
        {"EVAPORATION", "Type Parameters FILE pan coefficients DRY_ONLY RECOVERY", Q::None, S::Raw,
         R::None, "multipliers, keywords", nullptr},
        {"TEMPERATURE", "WINDSPEED MONTHLY", Q::WindSpeed, S::Raw, R::Linear, "",
         +[](Context& c) { return monthly(c, c.ctx.options.wind_speed, Q::WindSpeed); }},
        {"TEMPERATURE", "HUMIDITY DEWPOINT", Q::Temperature, S::Raw, R::Affine,
         "relative humidity none", +[](Context& c) { return humidity(c); }},
        {"TEMPERATURE", "SNOWMELT Stemp", Q::Temperature, S::Raw, R::Affine, "",
         +[](Context& c) { return c.one(c.ctx.options.snow_divt, Q::Temperature); }},
        {"TEMPERATURE", "SNOWMELT Elev", Q::Length, S::Raw, R::Linear, "",
         +[](Context& c) { return c.one(c.ctx.options.snow_elev, Q::Length); }},
        {"TEMPERATURE", "TIMESERIES", Q::Temperature, S::Text, R::ByConsumer,
         "converted in TIMESERIES", nullptr},
        {"TEMPERATURE", "FILE", Q::None, S::Text, R::Review,
         "external climate file: carries its own units keyword", nullptr},
        {"TEMPERATURE", "ATIwt RNM Lat DTLong ADC", Q::None, S::Raw, R::None,
         "fractions, degrees, minutes", nullptr},
        {"ADJUSTMENTS", "TEMPERATURE", Q::TemperatureDelta, S::Raw, R::Linear,
         "a degree difference",
         +[](Context& c) { return monthly(c, c.ctx.adjust_temp, Q::TemperatureDelta); }},
        {"ADJUSTMENTS", "EVAPORATION", Q::EvapRate, S::Raw, R::Linear, "",
         +[](Context& c) { return monthly(c, c.ctx.adjust_evap, Q::EvapRate); }},
        {"ADJUSTMENTS", "RAINFALL CONDUCTIVITY patterns", Q::None, S::Raw, R::None, "multipliers",
         nullptr},
        // Quality
        {"BUILDUP", "Coeff1 Coeff2", Q::MassPerLandArea, S::Raw, R::PowerLaw,
         "mass per normaliser: x r(MASS) / r(normaliser) (counts: no mass ratio)",
         +[](Context& c) { return buildup(c); }},
        {"BUILDUP", "LandUse Pollutant FuncType Coeff3 PerUnit", Q::None, S::Raw, R::None,
         "exponent, days, series, keyword", nullptr},
        {"WASHOFF", "Coeff", Q::None, S::Raw, R::PowerLaw,
         "EXP: / r(RAINFALL)^expon; RC: / r(FLOW)^expon; EMC none",
         +[](Context& c) { return washoff(c); }},
        {"WASHOFF", "LandUse Pollutant FuncType Expon SweepEff BmpEff", Q::None, S::Raw, R::None,
         "exponent, percents", nullptr},
        {"LOADINGS", "Buildup", Q::MassPerLandArea, S::Raw, R::PowerLaw,
         "x r(MASS) / r(LANDAREA) (counts: no mass ratio)",
         +[](Context& c) { return loadings(c); }},
        {"LOADINGS", "Subcatchment Pollutant", Q::None, S::Text, R::None, "names", nullptr},
        {"TREATMENT", "Node Pollutant Function", Q::None, S::Text, R::Review,
         "treatment expression", nullptr},
        // 2D (D8, D11): convert2D() restates these; a mesh section follows the mesh (unitless list)
        {"2D_NODE_COUPLING", "D PERIMETER SPREAD H_EPS", Q::Length, S::Raw, R::Linear,
         "convert2D: a project length whatever the mesh declares (ExchangeStructure.cpp:65-139)",
         nullptr},
        {"2D_NODE_COUPLING", "AREA CHAMBER_AREA", Q::Area, S::Raw, R::Linear,
         "convert2D: a project area", nullptr},
        {"2D_NODE_COUPLING",
         "Node Type KEY=VALUE LID_OPEN_FRACTION CREST COEFFS CW CSW COI COO LAW TAILWATER_RELAX BLOWOUT_DURATION",
         Q::None, S::Raw, R::None,
         "names, types, fractions, switches, dimensionless coefficients and seconds", nullptr},
        {"2D_BOUNDARY_CONDITIONS", "PARAM_1", Q::FlowPerLength, S::Raw, R::Linear,
         "convert2D: a SPECIFIED_FLOW constant by the flow ratio only (SurfaceRouter2D.cpp:404); a SPECIFIED_STAGE constant follows the mesh (:385); slopes and WALL_DRAG Cw are dimensionless; TS_* and RATING_CURVE name a series or curve (by consumer)",
         nullptr},
        {"2D_BOUNDARY_CONDITIONS", "TRI EDGE TYPE PARAM_2 GROUP", Q::None, S::Text, R::None,
         "cell, edge, type, unused, group name", nullptr},
        {"2D_INFILTRATION_DEFAULTS", "P1 P2 P3 P4 P5", Q::Rainfall, S::Raw, R::Linear,
         "convert2D, by METHOD as [INFILTRATION]; a CONSTANT rate is a rainfall rate", nullptr},
        {"2D_INFILTRATION_DEFAULTS", "TAG METHOD DEST", Q::None, S::Text, R::None,
         "tag, method and destination", nullptr},
        {"2D_INFILTRATION", "P1 P2 P3 P4 P5", Q::Rainfall, S::Raw, R::Linear,
         "convert2D, by METHOD as [INFILTRATION]", nullptr},
        {"2D_INFILTRATION", "CELL METHOD DEST", Q::None, S::Text, R::None,
         "cell, method and destination", nullptr},
        {"2D_LOADINGS", "Buildup", Q::MassPerLandArea, S::Raw, R::PowerLaw,
         "convert2D, as [LOADINGS]: x r(MASS) / r(LANDAREA) (counts: no mass ratio)", nullptr},
        {"2D_LOADINGS", "Scope Species", Q::None, S::Text, R::None, "scope and species names",
         nullptr},
        {"2D_CURB_LENGTH", "Length", Q::Length, S::Raw, R::Linear,
         "convert2D, as [SUBCATCHMENTS] CurbLen", nullptr},
        {"2D_CURB_LENGTH", "Scope", Q::None, S::Text, R::None, "cell scope", nullptr},
        {"2D_AQUIFER", "KS C_LOSS", Q::Rainfall, S::Raw, R::Linear,
         "convert2D: GwUnitFactors rate (SubsurfaceSections.cpp:689-703)", nullptr},
        {"2D_AQUIFER", "ZS PSI_B HG0", Q::Length, S::Raw, R::Linear,
         "convert2D: GwUnitFactors length; HG0 < 0 means the option default", nullptr},
        {"2D_AQUIFER", "Alpha", Q::InverseLength, S::Raw, R::Linear,
         "convert2D: GwUnitFactors inv_len", nullptr},
        {"2D_AQUIFER",
         "Scope CELL TAG Theta_s Theta_r Options LAMBDA N L SOIL_CHAR CLOSURE M_LAYERS", Q::None,
         S::Raw, R::None,
         "scope; water contents and soil-curve shapes are dimensionless; Options is the KEY value tail",
         nullptr},
        {"2D_AQUIFER_OPTIONS", "WILTING_SUCTION", Q::Length, S::Raw, R::Linear,
         "convert2D when authored (AUTO is 150 m)", nullptr},
        {"2D_AQUIFER_OPTIONS",
         "GW_CLOCK GW_BASE_STEP GW_MAX_STEP GW_BINDS_SURFACE_DT GW_BUDGET_FRACTION GW_HEAD_TOLERANCE SOIL_CHAR CLOSURE M_LAYERS GW_FACE_CAP CAPILLARY_DIFF FORCE_CLOSED_FORM DUNNE C_GW C_COL MODE NODE_ENROLMENT LINK_SEEPAGE GW_ET",
         Q::None, S::Raw, R::None, "seconds, fractions, switches and safety factors", nullptr},
        {"2D_AQUIFER_NODE", "KC", Q::Rainfall, S::Raw, R::Linear,
         "convert2D: GwUnitFactors rate (SubsurfaceSolver.cpp:472)", nullptr},
        {"2D_AQUIFER_NODE", "DC", Q::Length, S::Raw, R::Linear, "convert2D: GwUnitFactors length",
         nullptr},
        {"2D_AQUIFER_NODE", "AREA", Q::Area, S::Raw, R::Linear,
         "convert2D: GwUnitFactors area; 0 means the cell area", nullptr},
        {"2D_AQUIFER_NODE", "Node Cell AUTO Options EXCHANGE", Q::None, S::Text, R::None,
         "node name, cell or AUTO, the KEY value tail, switch", nullptr},
        {"2D_AQUIFER_LINKS", "KC", Q::Rainfall, S::Raw, R::Linear,
         "convert2D: [LOSSES] seepage units (SurfaceRouter2D.cpp:3869)", nullptr},
        {"2D_AQUIFER_LINKS", "DC", Q::Length, S::Raw, R::Linear,
         "convert2D: a project length (SubsurfaceSections.cpp:1446)", nullptr},
        {"2D_AQUIFER_LINKS", "Link Options EXCHANGE", Q::None, S::Text, R::None,
         "link name, the KEY value tail, switch", nullptr},
        {"2D_AQUIFER_BOUNDARIES", "HEAD", Q::Length, S::Raw, R::Linear,
         "convert2D: a CONST head (GwBoundaryForcing.cpp:130); a SERIES goes by consumer", nullptr},
        {"2D_AQUIFER_BOUNDARIES", "CELL EDGE FLOW CONST SERIES", Q::None, S::Text, R::None,
         "location and form words; FLOW is m3/s in both unit systems", nullptr},
    };
    return rows;
}

namespace {
constexpr const char* kReactionFile =
    "the .rxn file ([PROCESS_COMPONENTS] config=): no FLOW_UNITS factor in the reaction module";
} // namespace

const std::vector<SectionNote>& unitlessSections() {
    static const std::vector<SectionNote> notes = {
        {"TITLE", "text"},
        {"REPORT", "switches and names"},
        {"FILES", "file names (an interface or hot-start file is listed for review)"},
        {"RESTART", "file names and times (listed for review)"},
        {"EVENTS", "dates"},
        {"MAP", "map coordinates, never rescaled"},
        {"COORDINATES", "map coordinates, never rescaled"},
        {"VERTICES", "map coordinates, never rescaled"},
        {"POLYGONS", "map coordinates, never rescaled"},
        {"SYMBOLS", "map coordinates, never rescaled"},
        {"LABELS", "map annotations, passed through"},
        {"BACKDROP", "map backdrop, passed through"},
        {"PROFILE", "names, passed through"},
        {"PROFILES", "names, passed through"},
        {"TAGS", "text"},
        {"PATTERNS", "multipliers"},
        {"POLLUTANTS", "concentrations in pollutant units, decay per day"},
        {"LANDUSES", "days, percents"},
        {"COVERAGES", "percents"},
        {"INITIAL_QUALITY", "concentrations, hours, deg C"},
        {"LID_NODES", "names and fractions"},
        {"LID_NODE_OUTLETS", "names"},
        {"LID_RICHARDS", "fixed SI"},
        {"LID_LAYER_TREATMENT", "fractions and rate constants"},
        {"UEB_OPTIONS", "fixed SI, deg C"},
        {"FROZEN_GROUND", "fixed SI (FrozenGround.hpp)"},
        {"PLUGINS", "library names"},
        {"PROCESS_COMPONENTS", "component names and arguments"},
        {"USER_FLAGS", "names"},
        {"USER_FLAG_VALUES", "booleans"},
        {"GW_TRANSPORT_OPTIONS", "fixed SI"},
        {"GW_TRANSPORT_PARAMS", "fixed SI"},
        {"GW_SORPTION", "fixed SI"},
        {"GW_INITIAL_QUALITY", "concentrations, hours"},
        {"GW_BOUNDARY_QUALITY", "concentrations, hours"},
        {"GW_SOURCES", "m3/s and kg/s fixed, map coordinates"},
        {"2D_OPTIONS", "solver options: SI in both unit systems (plan 3.6), times and switches"},
        {"2D_MESH_FILE", "a path; D8 decides whether a US-SI change may proceed"},
        {"2D_VERTICES", "the mesh, in its declared units: never rescaled (D8)"},
        {"2D_TRIANGLES",
         "the mesh: Manning n, and initial depth in mesh units, never rescaled (D8)"},
        {"2D_QUADS", "the mesh: Manning n, and initial depth in mesh units, never rescaled (D8)"},
        {"2D_INITIAL_HGL", "the mesh datum: never rescaled (D8)"},
        {"2D_INITIAL_VELOCITY", "m/s in both unit systems (ExplicitInertialSolver.cpp:531-540)"},
        {"2D_VERTEX_NODE_MAP", "mesh indices, coefficients and coupling areas in mesh units (D8)"},
        {"2D_TRIANGLE_NODE_MAP",
         "mesh indices, coefficients and coupling areas in mesh units (D8)"},
        {"2D_REFINEMENT", "the mesh's refinement tree: vertex and node indices only"},
        {"2D_SUBCATCHMENT_CELL_MAP", "cells and fractions"},
        {"2D_EDGE_CONVEYANCE", "fractions"},
        {"2D_INFILTRATION_OPTIONS", "seconds"},
        {"2D_COVERAGES", "percents"},
        {"2D_RAINFALL", "tag and gage names, dimensionless factors"},
        {"2D_INITIAL_QUALITY", "concentrations, hours, deg C"},
        {"2D_INITIAL_BED_QUALITY", "concentrations"},
        {"2D_BOUNDARY_QUALITY", "concentrations"},
        {"2D_SURFACE_OWNERSHIP", "names and switches"},
        {"2D_SNOW_OPTIONS", "fixed SI: AEP m, QG W/m2, slope and aspect in degrees"},
        {"2D_SNOW_DEFAULTS", "fixed SI: AEP m, QG W/m2, slope and aspect in degrees"},
        {"2D_SNOW", "fixed SI: AEP m, QG W/m2, slope and aspect in degrees"},
        {"2D_FROZEN_GROUND", "fixed SI, deg C (FrozenGround.hpp)"},
        {"UNCERTAINTY", "layer, parameter and distribution names; perturbations are fractions"},
        {"2D_ROM",
         "counts, fractions and switches; correlation lengths and the exceedance depth are in "
         "mesh units, never rescaled (D8)"},
        {"SOFT_RAINGAGES",
         "CV spreads are dimensionless; SD and HALFRANGE spreads (in rain units) and CORR_LEN "
         "(map units) are never rescaled: a US-SI change lists SD and HALFRANGE gages for review"},
        {"SOFT_RAINFALL_GRID",
         "an HDF5 file with its own units, never rescaled: a US-SI change lists a configured "
         "source for review"},
        {"REACTION_BUILDUP", kReactionFile},
        {"REACTION_COEFFICIENTS", kReactionFile},
        {"REACTION_LIDS", kReactionFile},
        {"REACTION_OPTIONS", kReactionFile},
        {"REACTION_PARAMETERS", kReactionFile},
        {"REACTION_PATTERNS", kReactionFile},
        {"REACTION_QUALITY", kReactionFile},
        {"REACTION_RAINFALL", kReactionFile},
        {"REACTION_REPORT", kReactionFile},
        {"REACTION_SOURCES", kReactionFile},
        {"REACTION_SPECIES", kReactionFile},
        {"REACTION_SUBCATCHMENTS", kReactionFile},
        {"REACTION_SUBSURFACE", kReactionFile},
        {"REACTION_TERMS", kReactionFile},
        {"REACTION_WALLS", kReactionFile},
    };
    return notes;
}

// ============================================================================
// Review items: text and external files the change cannot restate
// ============================================================================

namespace {

void reviewText(Context& c) {
    auto& ctx = c.ctx;
    for (const auto& [key, value] : ctx.options.ext_options)
        if (key.rfind("GWF:", 0) == 0 && !value.empty())
            c.review("GWF " + key.substr(4), "custom groundwater flow expression in display "
                                             "units: left unchanged");
    const int np = ctx.treatment.n_pollutants > 0 ? ctx.treatment.n_pollutants : ctx.n_pollutants();
    for (std::size_t k = 0; k < ctx.treatment.expressions.size(); ++k)
        if (!ctx.treatment.expressions[k].empty() && np > 0)
            c.review("TREATMENT " + ctx.node_names.name_of(static_cast<int>(k) / np) + " " +
                         ctx.pollutant_names.name_of(static_cast<int>(k) % np),
                     "treatment expression (" + ctx.treatment.expressions[k] +
                         ") uses display units: left unchanged");
    for (int g = 0; g < ctx.n_gages(); ++g)
        if (ctx.gages.source[static_cast<std::size_t>(g)] == RainSource::FILE_RAIN)
            c.review("RAINGAGES " + ctx.gage_names.name_of(g),
                     "external rain file: not opened (its own units keyword stays in effect)");
    if (c.sys_old != c.sys_new) {
        const auto& sr = ctx.soft_rain;
        for (int g = 0; g < sr.count() && g < ctx.n_gages(); ++g) {
            const auto u = static_cast<std::size_t>(g);
            if (!sr.configured[u] || sr.spread_kind[u] == uncertainty::SoftSpreadKind::CV)
                continue;
            c.review("SOFT_RAINGAGES " + ctx.gage_names.name_of(g),
                     std::string(sr.spread_kind[u] == uncertainty::SoftSpreadKind::SD
                                     ? "SD"
                                     : "HALFRANGE") +
                         " spread is in the gage's rain units: not rescaled");
        }
        for (const auto& gs : c.engine.uncertaintyConfig().grid_sources)
            c.review("SOFT_RAINFALL_GRID " + gs.file_path,
                     "grid file holds values in the units it was written with: not opened");
    }
    const auto& o = ctx.options;
    if (o.temp_source == 2 || o.wind_type == 1 || o.evap_type == 4)
        c.review("TEMPERATURE FILE", "external climate file: not opened");
    const auto& f = ctx.files;
    if (f.rainfall_mode != FileMode::NONE || f.runoff_mode != FileMode::NONE ||
        f.rdii_mode != FileMode::NONE || !std::string(f.inflows_path).empty() ||
        !std::string(f.outflows_path).empty() || !std::string(f.hotstart_use_path).empty() ||
        !f.hotstart_saves.empty())
        c.review("FILES", "interface or hot-start files hold values in the units they were "
                          "written with: not opened");
    if (!std::string(ctx.restart.source_file).empty() ||
        !std::string(ctx.restart.record_file).empty())
        c.review("RESTART", "restart records hold the units they were written with: not opened");
}

} // namespace

// ============================================================================
// Keep values: write the model, change the FLOW_UNITS line, reopen
// ============================================================================

namespace {

const char* flowUnitsWord(int fu) {
    static const char* kWords[] = {"CFS", "GPM", "MGD", "CMS", "LPS", "MLD"};
    return (fu >= 0 && fu < 6) ? kWords[fu] : "CFS";
}

/// Replace the value of the [OPTIONS] FLOW_UNITS line; false when there is none.
bool replaceFlowUnitsLine(std::string& text, int fu) {
    std::size_t b = 0;
    bool in_options = false;
    while (b < text.size()) {
        std::size_t e = text.find('\n', b);
        if (e == std::string::npos)
            e = text.size();
        const auto t = spans(text, b, e);
        if (!t.empty()) {
            const std::string w = text.substr(t[0].pos, t[0].len);
            if (w.front() == '[')
                in_options = input::legacy_match(w, "[OPTIONS]");
            else if (in_options && t.size() >= 2 && input::legacy_match(w, "FLOW_UNITS")) {
                text.replace(t[1].pos, t[1].len, flowUnitsWord(fu));
                return true;
            }
        }
        b = e + 1;
    }
    return false;
}

/// Class A and C numbers that a reopen reads in the new units (the keep dry-run count).
int reinterpreted(const SimulationContext& ctx, int so, int sn, int fo, int fn) {
    const bool len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(so)] !=
                     ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(sn)];
    const bool flow =
        ucf::Qcf[static_cast<std::size_t>(fo)] != ucf::Qcf[static_cast<std::size_t>(fn)];
    auto nz = [](const std::vector<double>& v) {
        return static_cast<int>(std::count_if(v.begin(), v.end(), [](double x) {
            return x != 0.0 && std::isfinite(x) && x > kSentinel;
        }));
    };
    int n = 0;
    if (len) {
        const auto& N = ctx.nodes;
        n += nz(N.invert_elev) + nz(N.full_depth) + nz(N.init_depth) + nz(N.sur_depth) +
             nz(N.ponded_area) + nz(N.storage_area) + nz(N.rim_depth);
        const auto& L = ctx.links;
        n += nz(L.offset1) + nz(L.offset2) + nz(L.xsect_geom1) + nz(L.xsect_geom2) +
             nz(L.xsect_geom3);
        n += nz(ctx.link_subtypes.conduits.length) + nz(ctx.link_subtypes.weirs.crest_height) +
             nz(ctx.link_subtypes.weirs.road_width) + nz(ctx.link_subtypes.outlets.crest_height) +
             nz(ctx.link_subtypes.pumps.startup) + nz(ctx.link_subtypes.pumps.shutoff) +
             nz(ctx.link_subtypes.conduits.seep_rate) + nz(ctx.subcatches.width);
        const auto& O = ctx.node_subtypes.outfalls;
        for (std::size_t r = 0; r < O.bc_type.size(); ++r)
            n += (O.bc_type[r] == OutfallType::FIXED && O.param[r] != 0.0) ? 1 : 0;
    }
    if (flow) {
        n += nz(ctx.links.q0) + nz(ctx.links.q_limit) + nz(ctx.node_subtypes.dividers.cutoff);
    }
    return n;
}

bool endsWithInp(const std::string& p) {
    if (p.size() < 4)
        return false;
    std::string ext = p.substr(p.size() - 4);
    for (auto& ch : ext)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return ext == ".inp";
}

int keepValues(SWMMEngine& engine, int fn, bool dry_run, bool declare_mesh, Summary& s,
               std::vector<UnitsChangeDetail>& details) {
    auto& ctx = engine.context();
    const int fo = static_cast<int>(ctx.options.flow_units);
    const int so = ucf::getUnitSystem(fo), sn = ucf::getUnitSystem(fn);
    const std::string inp = ctx.inp_file_path;
    // The reopen needs the model's own .inp: an API-built model (no file) or a container
    // (GeoPackage / HDF5) keeps its values through the caller (write staged, patch, reopen).
    if (inp.empty() || !endsWithInp(inp) || ctx.gpkg_units_internal ||
        ctx.state != EngineState::OPENED) {
        UnitsChangeDetail d;
        d.kind = 2;
        d.count = 1;
        d.subject = "KEEP";
        d.before = "keep values needs a model opened from an .inp file";
        details.push_back(std::move(d));
        s.review_items = 1;
        return SWMM_ERR_BADPARAM;
    }
    s.values_changed = reinterpreted(ctx, so, sn, fo, fn);
    if (dry_run)
        return SWMM_OK;

    // D8: an undeclared mesh of an SI model is declared so the reopen still reads metres.
    bool declared = false;
#ifdef OPENSWMM_HAS_2D
    if (declare_mesh && ctx.twod_io.options && !ctx.twod_io.options->mesh_units_si) {
        ctx.twod_io.options->mesh_units_si = true;
        declared = true;
    }
#endif
    auto fail = [&](int rc) {
        (void)declared; // only 2D builds declare a mesh
#ifdef OPENSWMM_HAS_2D
        if (declared)
            ctx.twod_io.options->mesh_units_si = false;
#endif
        return rc;
    };

    // Beside the model, so every relative path and companion file resolves the same.
    const std::string rewrite = inp.substr(0, inp.size() - 4) + ".flow_units_keep.inp";
    std::string text = inp_writer::modelText(ctx, rewrite);
    if (!replaceFlowUnitsLine(text, fn))
        return fail(SWMM_ERR_IO);
    {
        std::FILE* f = openswmm::io::fopen_write(rewrite.c_str(), "wb");
        if (!f)
            return fail(SWMM_ERR_IO);
        const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
        if (std::fclose(f) != 0 || !ok) {
            std::remove(rewrite.c_str());
            return fail(SWMM_ERR_IO);
        }
    }
    // Prove the rewrite opens before closing the live model.
    {
        SWMMEngine scratch;
        const int rc = scratch.open(rewrite.c_str(), "", "", nullptr, false, false);
        scratch.close();
        if (rc != SWMM_OK) {
            std::remove(rewrite.c_str());
            return fail(SWMM_ERR_IO);
        }
    }
    const std::string rpt = engine.reportPath();
    const std::string out = engine.outputPath();
#ifdef OPENSWMM_HAS_2D
    const FilePathPair mesh_file =
        ctx.twod_io.options ? ctx.twod_io.options->mesh_file : FilePathPair{};
#endif
    engine.close();
    const int rc = engine.open(rewrite.c_str(), rpt.c_str(), out.c_str(), nullptr, false, false);
    std::remove(rewrite.c_str());
    if (rc != SWMM_OK)
        return SWMM_ERR_IO;
    auto& nctx = engine.context();
    nctx.inp_file_path = inp;
#ifdef OPENSWMM_HAS_2D
    if (nctx.twod_io.options && !std::string(mesh_file).empty())
        nctx.twod_io.options->mesh_file = mesh_file; // written back as the external mesh
#endif
    s.reloaded = 1;
    return SWMM_OK;
}

} // namespace

// ============================================================================
// 2D (D8, D11)
// ============================================================================

namespace {

/// Mesh state for the D8 refusal. A model opened with skip_2d_mesh knows only the mesh file
/// name, not its units header, and is treated as undeclared.
struct MeshState {
    bool present = false;
    bool metres = false; ///< declared SI (m) or already scaled to SI
};

MeshState meshState(const SimulationContext& ctx) {
    MeshState m;
#ifdef OPENSWMM_HAS_2D
    const auto* mesh = ctx.twod_io.mesh;
    const auto* opt = ctx.twod_io.options;
    m.present = (mesh && mesh->n_vertices() > 0) || (opt && !std::string(opt->mesh_file).empty());
    m.metres = opt && (opt->mesh_units_si || opt->mesh_scaled_to_si);
#else
    (void)ctx;
#endif
    return m;
}

/// 2D inputs that follow the project units; returns values changed per section.
std::map<std::string, int> convert2D(Context& c) {
    std::map<std::string, int> n;
#ifdef OPENSWMM_HAS_2D
    auto& ctx = c.ctx;
    auto& io = ctx.twod_io;

    // Coupling geometry is a project length whatever the mesh declares
    // (ExchangeStructure.cpp:65-139, SurfaceRouter2D.cpp:776). NaN = not authored.
    {
        using K = NodeCoupling2DKey;
        int k = 0;
        for (auto& p : ctx.node_coupling_2d.params) {
            for (const K key : {K::D, K::PERIMETER, K::SPREAD, K::H_EPS})
                k += c.one(p[static_cast<std::size_t>(key)], Quantity::Length);
            for (const K key : {K::AREA, K::CHAMBER_AREA})
                k += c.one(p[static_cast<std::size_t>(key)], Quantity::Area);
        }
        n["2D_NODE_COUPLING"] = k;
    }

    // Constant flow per metre of edge: the flow ratio only, the metre stays (:404, :615).
    // A constant stage follows the mesh (:385); series and curves go by consumer.
    if (io.pending_bc) {
        int k = 0;
        for (auto& r : *io.pending_bc)
            if (static_cast<twoD::BoundaryType>(r.bc_type) == twoD::BoundaryType::SPECIFIED_FLOW &&
                r.name.empty())
                k += c.one(r.param1, Quantity::FlowPerLength);
        n["2D_BOUNDARY_CONDITIONS"] = k;
    }

    // Per-cell infiltration, laid out as legacy [INFILTRATION] (Infil2D.hpp:97-113).
    if (io.infil) {
        auto row = [&c](twoD::Infil2DRow& r) {
            if (!r.has_method)
                return 0;
            switch (r.method) {
            case InfilModel::HORTON:
            case InfilModel::MOD_HORTON:
                return c.one(r.p[0], Quantity::Rainfall) + c.one(r.p[1], Quantity::Rainfall) +
                       c.one(r.p[4], Quantity::RainDepth);
            case InfilModel::GREEN_AMPT:
            case InfilModel::MOD_GREEN_AMPT:
                return c.one(r.p[0], Quantity::RainDepth) + c.one(r.p[1], Quantity::Rainfall);
            case InfilModel::CONSTANT:
                return c.one(r.p[0], Quantity::Rainfall);
            default:
                return 0; // CURVE_NUM: CN, unused, dry days
            }
        };
        int kd = 0, ko = 0;
        for (auto& d : io.infil->defaults())
            kd += row(d.row);
        for (auto& o : io.infil->overrides())
            ko += row(o.row);
        n["2D_INFILTRATION_DEFAULTS"] = kd;
        n["2D_INFILTRATION"] = ko;
    }

    // Curb length is a project length, as [SUBCATCHMENTS] CurbLen; loadings are mass per
    // land area as [LOADINGS], with the land area the 2D store measures (meshLandAreaFactors).
    if (io.surface_quality) {
        int k = 0;
        for (auto& r : io.surface_quality->curb_rows)
            k += c.one(r.length, Quantity::Length);
        n["2D_CURB_LENGTH"] = k;
        int kl = 0;
        for (auto& r : io.surface_quality->loading_rows)
            kl += empirical(c, Law::Loading2D, r.value,
                            massFactors(c, ctx.pollutant_names.find(r.species)) /
                                meshLandAreaFactors(c),
                            "2D_LOADINGS " + r.species);
        n["2D_LOADINGS"] = kl;
    }

    // Aquifer rows are kept in the user's units; GwUnitFactors converts them at resolve
    // (SubsurfaceSections.cpp:689-703, SubsurfaceSolver.cpp:246-261, :472-474).
    if (io.aquifer) {
        auto& A = *io.aquifer;
        int k = 0;
        for (auto& r : A.rows) {
            k += c.one(r.Ks, Quantity::Rainfall) + c.one(r.c_loss, Quantity::Rainfall);
            k += c.one(r.zs, Quantity::Length) + c.one(r.psi_b, Quantity::Length);
            k += c.one(r.alpha, Quantity::InverseLength);
            if (r.hg0 >= 0.0) // < 0: the option default seeds it
                k += c.one(r.hg0, Quantity::Length);
        }
        n["2D_AQUIFER"] = k;
        if (A.options.wilting_suction_set)
            n["2D_AQUIFER_OPTIONS"] = c.one(A.options.wilting_suction, Quantity::Length);
        int kn = 0;
        for (auto& b : A.node_beds)
            kn += c.one(b.Kc, Quantity::Rainfall) + c.one(b.dC, Quantity::Length) +
                  c.one(b.area, Quantity::Area);
        n["2D_AQUIFER_NODE"] = kn;
        int kk = 0;
        for (auto& l : A.link_rows) // Kc in [LOSSES] seepage units (SurfaceRouter2D.cpp:3869)
            kk += c.one(l.Kc, Quantity::Rainfall) + c.one(l.dC, Quantity::Length);
        n["2D_AQUIFER_LINKS"] = kk;
        int kb = 0;
        for (auto& b : A.boundaries)
            if (b.head && b.series.empty()) // FLOW is m3/s in either system
                kb += c.one(b.value, Quantity::Length);
        n["2D_AQUIFER_BOUNDARIES"] = kb;
    }
#else
    (void)c;
#endif
    return n;
}

} // namespace

// ============================================================================
// Entry point
// ============================================================================

int changeFlowUnits(SWMMEngine& engine, FlowUnits new_units, Mode mode, bool dry_run,
                    Summary& summary, std::vector<UnitsChangeDetail>& details) {
    summary = Summary{};
    details.clear();
    auto& ctx = engine.context();
    const int fo = static_cast<int>(ctx.options.flow_units);
    const int fn = static_cast<int>(new_units);
    if (fo == fn)
        return SWMM_OK;
    const int so = ucf::getUnitSystem(fo);
    const int sn = ucf::getUnitSystem(fn);

    // D8: a mesh stored in feet cannot follow a change of unit system, in either mode.
    const MeshState mesh = meshState(ctx);
    if (so != sn && mesh.present && !mesh.metres && so == 0) {
        summary.blocked = 1;
        UnitsChangeDetail d;
        d.kind = 2;
        d.count = 1;
        d.subject = "2D_MESH_FILE";
        d.before = "the 2D mesh is stored in feet (no ';; UNITS: SI (m)' declaration): "
                   "a change between US and SI units would rescale it";
        details.push_back(std::move(d));
        summary.review_items = 1;
        return SWMM_ERR_BADPARAM;
    }

    if (mode == Mode::KeepValues)
        return keepValues(engine, fn, dry_run, so != sn && mesh.present && !mesh.metres, summary,
                          details);

    std::vector<UnitsChangeDetail> reviews;
    Context c{engine, ctx, fo, fn, so, sn, !dry_run, reviews};

    // Control rules first: their CURVE actions name control-curve consumers.
    RuleNames names;
    std::vector<RuleRewrite> rules;
    for (const auto& block : ctx.control_rules.rule_text)
        rules.push_back(rewriteRule(c, block, names));
    const Uses uses = consumers(c, rules);

    std::vector<std::pair<std::string, int>> sections; // table order
    auto add = [&](const std::string& sec, int k) {
        for (auto& [s, v] : sections)
            if (s == sec) {
                v += k;
                return;
            }
        sections.emplace_back(sec, k);
    };
    for (const auto& row : fieldTable())
        if (row.apply)
            add(row.section, row.apply(c));
    const auto [ncurve, nseries] = tables(c, uses);
    add("CURVES", ncurve);
    add("TIMESERIES", nseries);
    for (const auto& [sec, k] : convert2D(c))
        add(sec, k);

    // Rules: keep a rewrite only if the whole program still parses with it.
    std::vector<UnitsChangeDetail> rule_rows;
    {
        std::vector<std::string> program = ctx.control_rules.rule_text;
        const bool parsed_before = programParses(ctx, program);
        int literals = 0;
        for (std::size_t i = 0; i < rules.size(); ++i) {
            const auto& r = rules[i];
            const std::string subject = "CONTROLS " + (r.name.empty() ? std::to_string(i) : r.name);
            if (r.uses_expression)
                c.review(subject, "a premise uses an EXPRESSION: left unchanged");
            if (r.literals == 0)
                continue;
            if (parsed_before) {
                std::vector<std::string> trial = program;
                trial[i] = r.text;
                if (!programParses(ctx, trial)) {
                    c.review(subject, "the converted rule no longer parses: left unchanged");
                    continue;
                }
                program = std::move(trial);
            }
            UnitsChangeDetail d;
            d.kind = 1;
            d.count = r.literals;
            d.subject = subject;
            d.before = ctx.control_rules.rule_text[i];
            d.after = r.text;
            rule_rows.push_back(std::move(d));
            literals += r.literals;
            if (!parsed_before)
                program[i] = r.text;
        }
        if (!parsed_before && !rule_rows.empty())
            c.review("CONTROLS", "the rules did not parse before the change: converted "
                                 "literals were not re-checked");
        if (c.apply)
            ctx.control_rules.rule_text = std::move(program);
        add("CONTROLS", literals);
        c.rules_changed = static_cast<int>(rule_rows.size());
    }

    reviewText(c);
    // D8 keeps map coordinates as they are, but the 2D model reads them in project length units
    // (SurfaceRouter2D.cpp:513-517, 1587, 1736, 1890; ChannelGround.cpp:174).
    if (so != sn && mesh.present)
        c.review("COORDINATES",
                 "the 2D model reads map coordinates in project length units and they are not "
                 "rescaled: rain-gage weights, located aquifer nodes, conduit seepage reaches and "
                 "subcatchment polygons move on the mesh");

    if (c.apply) {
        ctx.options.flow_units = new_units;
#ifdef OPENSWMM_HAS_2D
        // An undeclared mesh of an SI model is in metres: declare it so it keeps that meaning.
        if (so != sn && mesh.present && !mesh.metres && ctx.twod_io.options)
            ctx.twod_io.options->mesh_units_si = true;
#endif
    }

    for (const auto& [sec, k] : sections) {
        if (k <= 0)
            continue;
        UnitsChangeDetail d;
        d.kind = 0;
        d.count = k;
        d.subject = sec;
        details.push_back(std::move(d));
        summary.values_changed += k;
        ++summary.sections_changed;
    }
    for (auto& d : rule_rows)
        details.push_back(std::move(d));
    for (auto& d : reviews)
        details.push_back(std::move(d));
    summary.rules_changed = c.rules_changed;
    summary.review_items = c.review_items;
    return SWMM_OK;
}

int seriesQuantity(SWMMEngine& engine, int table, int& quantity) {
    auto& ctx = engine.context();
    const auto& T = ctx.tables.tables;
    if (table < 0 || static_cast<std::size_t>(table) >= T.size())
        return SWMM_ERR_BADINDEX;
    if (T[static_cast<std::size_t>(table)].type != TableType::TIMESERIES)
        return SWMM_ERR_BADPARAM;

    // The convert path's lookup, on a count-only context that keeps the current units.
    std::vector<UnitsChangeDetail> unused;
    const int fu = static_cast<int>(ctx.options.flow_units);
    const int sys = ucf::getUnitSystem(fu);
    Context c{engine, ctx, fu, fu, sys, sys, false, unused};
    RuleNames names;
    std::vector<RuleRewrite> rules;
    for (const auto& block : ctx.control_rules.rule_text)
        rules.push_back(rewriteRule(c, block, names));
    const Uses uses = consumers(c, rules);

    std::set<Quantity> kinds;
    if (const auto it = uses.find(table); it != uses.end())
        for (const auto& u : it->second)
            kinds.insert(u.q);
    if (kinds.size() != 1) {
        quantity = kinds.empty() ? SWMM_SERIES_UNUSED : SWMM_SERIES_MIXED;
        return SWMM_OK;
    }
    switch (*kinds.begin()) {
    case Quantity::Rainfall:
        quantity = SWMM_SERIES_RAINFALL;
        break;
    case Quantity::RainDepth:
        quantity = SWMM_SERIES_RAIN_DEPTH;
        break;
    case Quantity::Flow:
        quantity = SWMM_SERIES_FLOW;
        break;
    case Quantity::Length:
        quantity = SWMM_SERIES_LENGTH;
        break;
    case Quantity::EvapRate:
        quantity = SWMM_SERIES_EVAPORATION;
        break;
    case Quantity::Temperature:
        quantity = SWMM_SERIES_TEMPERATURE;
        break;
    case Quantity::FlowPerLength:
        quantity = SWMM_SERIES_FLOW_PER_LENGTH;
        break;
    default:
        quantity = SWMM_SERIES_NO_PROJECT_UNIT;
        break;
    }
    return SWMM_OK;
}

} // namespace openswmm::edit::units
