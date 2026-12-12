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
 * @file      Transect.cpp
 * @brief     Irregular transect — numerically identical to legacy transect.c.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../core/Constants.hpp"
#include "../core/FileIO.hpp"
#include "Transect.hpp"
#include "../data/InfraData.hpp"
#include <cmath>
#include <algorithm>
#include <numeric>
#include <cstdio> // env-gated A3 transect-table parity dump
#include <cstdlib>

namespace openswmm {
namespace transect {

// Faithful 1:1 port of legacy transect.c (transect_validate + createTables +
// getGeometry + getSliceGeom + getFlow). AREA and WIDTH are the same geometric
// integrals as a simple area/perimeter sweep, but the hydraulic radius is NOT
// area/perimeter — legacy back-solves an *effective* hyd-radius from the
// divided-channel composite-roughness conveyance, so that (used with the main
// channel n) it reproduces the total normal flow. A lumped geometric hrad is
// too SMALL on overbank / multi-roughness sections (e.g. user5 T171: R=2.46 vs
// legacy 3.22 at full depth), over-stating friction and collapsing the initial
// flow on q0 transect conduits (extran8a). See src/legacy/engine/transect.c.
void buildTables(TransectData& td, bool add_end_walls) {
    int n_in = static_cast<int>(td.stations.size());
    if (n_in < 2 || static_cast<int>(td.elevations.size()) != n_in)
        return;

    double nChannel = td.n_channel;
    if (nChannel <= 0.0)
        return;
    double nLeft = (td.n_left > 0.0) ? td.n_left : nChannel;
    double nRight = (td.n_right > 0.0) ? td.n_right : nChannel;

    double lFactor = (td.length_factor > 0.0) ? td.length_factor : 1.0;
    nChannel *= std::sqrt(lFactor);

    const double xLeftBank = td.x_left_bank;
    const double xRightBank = td.x_right_bank;

    double ymin = td.elevations[0], ymax = td.elevations[0];
    for (int i = 1; i < n_in; ++i) {
        ymin = std::min(ymin, td.elevations[i]);
        ymax = std::max(ymax, td.elevations[i]);
    }
    td.y_full = ymax - ymin;
    if (td.y_full <= 0.0)
        return;

    // add vertical end-walls reaching full height (legacy transect_validate)
    int N = n_in;
    // N+3, not N+2: getFlow() below reads X[k+1] at k == Nsta == N+1 when the
    // right-bank branch is taken, which is one past the last written element.
    // Legacy indexes fixed `static double Station[MAXSTATION+1]` arrays, so the
    // same read lands on zero-initialised slack rather than out of bounds — the
    // trailing element here is value-initialised to 0.0 to match it.
    //
    // Reachable only when accumulated `y` overshoots ymax by a rounding step,
    // so the last end-wall segment is not skipped by `ylo >= y`. That made it a
    // silent over-read on Linux and an abort on the Windows debug STL
    // ("vector subscript out of range", exit 0xc0000409) — dependent on the
    // deck: 7-station flood-plain transects trip it, 3-station V-notches do not.
    std::vector<double> X(static_cast<size_t>(N) + 3);
    std::vector<double> Y(static_cast<size_t>(N) + 3);
    int Nsta;
    if (add_end_walls) {
        X
        [0] = td.stations[0];
        Y[0] = ymax;
        for (int i = 0; i < N; ++i) {
            X
            [static_cast<size_t>(i + 1)] = td.stations[static_cast<size_t>(i)];
            Y[static_cast<size_t>(i + 1)] = td.elevations[static_cast<size_t>(i)];
        }
        X
        [static_cast<size_t>(N + 1)] = td.stations[static_cast<size_t>(N - 1)];
        Y[static_cast<size_t>(N + 1)] = ymax;
        Nsta = N + 1;
    } else {
        // A street's points already include its end walls, so they are laid
        // out exactly as legacy's Station[0..Nstations] (transect.c
        // createStreetTransect -> createTables) with Nstations = N - 1.
        for (int i = 0; i < N; ++i) {
            X
            [static_cast<size_t>(i)] = td.stations[static_cast<size_t>(i)];
            Y[static_cast<size_t>(i)] = td.elevations[static_cast<size_t>(i)];
        }
        Nsta = N - 1;
    }

    // A transect's right end wall belongs to its last sub-section, as the left
    // end wall belongs to the first; a street keeps its last slice separate.
    const int lastSlice = add_end_walls ? Nsta : Nsta - 1;

    auto getFlow = [&](int k, double a, double wp, bool findFlow) -> double {
        if (!findFlow) {
            if (k == lastSlice) {
                findFlow = true;
            } else if (X[static_cast<size_t>(k)] == xLeftBank) {
                if (nLeft != nChannel && X[static_cast<size_t>(k)] != X[static_cast<size_t>(k - 1)])
                    findFlow = true;
            } else if (X[static_cast<size_t>(k)] == xRightBank) {
                if (nRight != nChannel &&
                    X[static_cast<size_t>(k)] != X[static_cast<size_t>(k + 1)])
                    findFlow = true;
            }
        }
        if (findFlow) {
            double n = nChannel;
            if (X[static_cast<size_t>(k - 1)] < xLeftBank)
                n = nLeft;
            if (X[static_cast<size_t>(k)] > xRightBank)
                n = nRight;
            return constants::PHI / n * a * std::pow(a / wp, 2.0 / 3.0);
        }
        return 0.0;
    };

    const double dy = td.y_full / static_cast<double>(N_TRANSECT_TBL - 1);

    td.area_tbl[0] = 0.0;
    td.hrad_tbl[0] = 0.0;
    td.width_tbl[0] = 0.0;

    // PARITY: legacy createTables (transect.c:281-289) ACCUMULATES the depth
    // `y = ymin; y += dy` each row rather than recomputing `ymin + idx*dy`.
    // The accumulated rounding path makes ALL transect tables — including
    // a_full/r_full/w_max — bit-identical to legacy. (This is one of the three
    // coupled pieces of the IRREGULAR parity fix; the other two are the
    // physical s_max/a_max computed below and the getTransectParams propagation
    // in PostParseResolver + the getAofS getAmax IRREGULAR path.)
    double y = ymin;
    for (int idx = 1; idx < N_TRANSECT_TBL; ++idx) {
        y += dy;
        double wpSum = 0.0, aSum = 0.0, qSum = 0.0;
        double areaT = 0.0, widthT = 0.0;

        for (int k = 1; k <= Nsta; ++k) {
            const double ek = Y[static_cast<size_t>(k)];
            const double ekm = Y[static_cast<size_t>(k - 1)];
            const double yhi = std::max(ekm, ek);
            const double ylo = std::min(ekm, ek);
            if (ylo >= y)
                continue;

            const double width =
                std::fabs(X[static_cast<size_t>(k)] - X[static_cast<size_t>(k - 1)]);
            double w = width;
            double wp = std::sqrt(width * width + (yhi - ylo) * (yhi - ylo));
            double a = 0.0;
            if (y > yhi) {
                a = width * ((y - yhi) + (y - ylo)) / 2.0;
            } else if (yhi > ylo) {
                const double ratio = (y - ylo) / (yhi - ylo);
                a = width * (yhi - ylo) / 2.0 * ratio * ratio;
                w *= ratio;
                wp *= ratio;
            }

            wpSum += wp;
            aSum += a;
            areaT += a;
            widthT += w;

            const bool findFlow = (ek >= y);
            const double q = getFlow(k, aSum, wpSum, findFlow);
            if (q > 0.0) {
                qSum += q;
                aSum = 0.0;
                wpSum = 0.0;
            }
        }

        td.area_tbl[idx] = areaT;
        td.width_tbl[idx] = widthT;
        if (areaT == 0.0)
            td.hrad_tbl[idx] = td.hrad_tbl[idx - 1];
        else
            td.hrad_tbl[idx] = std::pow(qSum * nChannel / constants::PHI / areaT, 1.5);
    }

    // PARITY: legacy setMaxSectionFactor (transect.c:596-618) — the physical
    // maximum section factor and the area at which it occurs, computed on the
    // UNNORMALIZED tables BEFORE the normalization below. Stored ABSOLUTE (real
    // ft units), unlike the unit-height CUSTOM s_max/a_max (buildCustomTables)
    // that the caller scales by yFull. The IRREGULAR propagation in
    // PostParseResolver uses these directly for xsect sMax / aBot. For channels
    // whose section factor peaks below full depth (vertical end-walls raise the
    // wetted perimeter faster than the area near the top) aMax < aFull and
    // sMax > sFull; getAofS's Newton bracket then needs aMax, not aFull.
    td.s_max = 0.0;
    td.a_max = 0.0;
    for (int i = 1; i < N_TRANSECT_TBL; ++i) {
        double sf = td.area_tbl[i] * std::pow(td.hrad_tbl[i], 2.0 / 3.0);
        if (sf > td.s_max) {
            td.s_max = sf;
            td.a_max = td.area_tbl[i];
        }
    }

    const int nLast = N_TRANSECT_TBL - 1;
    td.a_full = td.area_tbl[nLast];
    td.r_full = td.hrad_tbl[nLast];
    td.w_max = td.width_tbl[nLast];

    for (int i = 1; i <= nLast; ++i) {
        if (td.a_full > 0.0)
            td.area_tbl[i] /= td.a_full;
        if (td.r_full > 0.0)
            td.hrad_tbl[i] /= td.r_full;
        if (td.w_max > 0.0)
            td.width_tbl[i] /= td.w_max;
    }
    // width at zero depth = width at first increment (legacy createTables:309)
    td.width_tbl[0] = td.width_tbl[1];

    // Bucket map for the getYofA inversion (plan XSECT_LOOKUP_ACCEL A1) — a
    // search accelerator only; it returns the same bracketing index bisection
    // would, so the interpolated depth is unchanged.
    xsect::build_invlookup_lut(td.area_lut, td.area_tbl, N_TRANSECT_TBL);

    // --- A3 transect-table parity dump (env-gated), mirrors legacy transect.c
    if (const char* p = openswmm::io::trace_env("SWMM_TRACE_TRANSECT")) {
        if (*p) {
            char fn[512];
            std::snprintf(fn, sizeof(fn), "%s.ref.%s", p, td.name.c_str());
            if (FILE* tf = openswmm::io::fopen_write(fn, "w")) {
                std::fprintf(tf, "yFull=%a aFull=%a rFull=%a wMax=%a\n", td.y_full, td.a_full,
                             td.r_full, td.w_max);
                for (int q = 0; q < N_TRANSECT_TBL; ++q)
                    std::fprintf(tf, "%d,%a,%a,%a\n", q, td.area_tbl[q], td.hrad_tbl[q],
                                 td.width_tbl[q]);
                std::fclose(tf);
            }
        }
    }
}

// ============================================================================
// PARITY helpers — op-for-op transliterations of legacy src/legacy/engine/
// shape.c. Every expression keeps legacy grouping and operand order so the
// 51-entry CUSTOM geometry tables are bit-identical to legacy TShape tables.
// ============================================================================
namespace {

// shape.c:307-324 getWidth. NOTE grouping: (y-y1)/(y2-y1) evaluated FIRST,
// then multiplied by (w2-w1) — not (w2-w1)*(y-y1)/(y2-y1).
/**
 * @brief Interpolate the width of one unit-height custom-shape interval.
 *
 * Preserves the legacy divide-before-multiply rounding order.
 *
 * @param[in] y Dimensionless evaluation depth; no clamping to the interval.
 * @param[in] y1 Dimensionless lower endpoint depth.
 * @param[in] y2 Dimensionless upper endpoint depth.
 * @param[in] w1 Nonnegative unit-height width at y1.
 * @param[in] w2 Nonnegative unit-height width at y2.
 * @return Interpolated width, or w2 for repeated depths y1==y2.
 */
inline double shapeGetWidth(double y, double y1, double y2, double w1, double w2) {
    if (y2 == y1)
        return w2;
    return w1 + (y - y1) / (y2 - y1) * (w2 - w1);
}

// shape.c:328-349 getArea — trapezoid as (wMin + (wMax-wMin)/2)*(y-y1),
// NOT 0.5*(w1+w)*(y-y1) (same value mathematically, different rounding).
/**
 * @brief Integrate the trapezoid between two unit-height custom-shape samples.
 *
 * @param[in] y Upper dimensionless depth.
 * @param[in] w Width at y.
 * @param[in] y1 Lower dimensionless depth; caller supplies y>=y1.
 * @param[in] w1 Width at y1.
 * @return Unit-height cross-sectional area increment; preserves legacy operation ordering.
 */
inline double shapeGetArea(double y, double w, double y1, double w1) {
    double wMin, wMax;
    if (w > w1) {
        wMin = w1;
        wMax = w;
    } else {
        wMin = w;
        wMax = w1;
    }
    return (wMin + (wMax - wMin) / 2.0) * (y - y1);
}

// shape.c:353-369 getPerim
/**
 * @brief Measure both sloping side walls of a custom-shape interval.
 *
 * @param[in] y Upper dimensionless depth.
 * @param[in] w Unit-height width at y.
 * @param[in] y1 Lower dimensionless depth.
 * @param[in] w1 Unit-height width at y1.
 * @return Twice hypot(y-y1,abs(w-w1)/2), in unit-height length units; horizontal top/bottom edges
 *     are excluded.
 */
inline double shapeGetPerim(double y, double w, double y1, double w1) {
    double dy = y - y1;
    double dw = std::fabs(w - w1) / 2.0;
    return 2.0 * std::sqrt(dy * dy + dw * dw);
}

// shape.c:246-303 getNextInterval. Atotal/Ptotal are the legacy file-scope
// statics passed by reference; the cursor ci replaces table_getNextEntry.
// yLast/wLast are by value, exactly like legacy (caller re-syncs from y1/w1).
/**
 * @brief Advance custom-shape interpolation while accumulating crossed interval geometry.
 *
 * Failure leaves cursor, endpoints and accumulated geometry partially updated. The routine borrows
 * arrays for this call only, allocates nothing, and does not diagnose NaN values.
 *
 * @param[in] curve_x Readable n_pts-element unit-height depth array; finite nondecreasing entries
 *     are expected.
 * @param[in] curve_y Readable n_pts-element nonnegative unit-height width array.
 * @param[in] n_pts Curve entry count; ci must initially lie in [0,n_pts].
 * @param[in,out] ci Index of next unread entry; incremented as entries are consumed.
 * @param[in] y Target dimensionless depth, <=1 in the calling table builder.
 * @param[in] yLast Last integrated dimensionless depth, copied locally; caller resynchronizes from
 *     y1 afterward.
 * @param[in] wLast Width at yLast, copied locally.
 * @param[in,out] y1 Lower endpoint depth; advanced to the preceding upper endpoint.
 * @param[in,out] y2 Upper endpoint depth; clipped to 1 after reading, or set to 1 at curve
 *     exhaustion.
 * @param[in,out] w1 Lower endpoint width; advanced with y1.
 * @param[in,out] w2 Upper endpoint width; retained when the curve is exhausted.
 * @param[in,out] wMax Largest width encountered; updated before entry validation.
 * @param[in,out] Atotal Accumulated unit-height area; crossed subintervals are added.
 * @param[in,out] Ptotal Accumulated unit-height wetted side perimeter; crossed subintervals are
 *     added.
 * @return False on a newly read decreasing depth or negative width; true once the interval contains
 *     y or entries are exhausted.
 */
inline bool shapeGetNextInterval(const double* curve_x, const double* curve_y, int n_pts, int& ci,
                                 double y, double yLast, double wLast, double& y1, double& y2,
                                 double& w1, double& w2, double& wMax, double& Atotal,
                                 double& Ptotal) {
    while (y > y2) {
        // shape.c:272-277 — book the sub-interval up to the curve boundary
        // using the CURVE's endpoint width w2 (no interpolation).
        if (y2 > yLast) {
            Atotal += shapeGetArea(y2, w2, yLast, wLast);
            Ptotal += shapeGetPerim(y2, w2, yLast, wLast);
            yLast = y2;
            wLast = w2;
        }
        // shape.c:280-285 — advance to the next curve table interval
        y1 = y2;
        w1 = w2;
        if (ci >= n_pts) { // table_getNextEntry failed
            y2 = 1.0;      // shape.c:284
            return true;
        }
        y2 = curve_x[ci];
        w2 = curve_y[ci];
        ++ci;
        if (w2 > wMax)
            wMax = w2; // shape.c:288-290
        if (y2 < y1 || w2 < 0.0)
            return false; // shape.c:293-295
        if (y2 > 1.0)
            y2 = 1.0; // shape.c:297-299
    }
    return true;
}

} // namespace

void buildCustomTables(TransectData& td, double y_full, const double* curve_x,
                       const double* curve_y, int n_pts) {
    if (n_pts < 1 || y_full <= 0.0)
        return;

    // ================================================================
    // PARITY: op-for-op transliteration of legacy shape.c shape_validate
    //   = computeShapeTables (shape.c:64) + getSmax (shape.c:189)
    //   + normalizeShapeTables (shape.c:216),
    // then scaled to physical units exactly as xsect_setCustomXsectParams
    // does (xsect.c:681-686). The shape curve is width v. height for a
    // section of UNIT height; tables are built in that space.
    // ================================================================

    td.y_full = y_full;

    // --- get first entry of user's shape curve (shape.c:81-89)
    double y1 = curve_x[0], w1 = curve_y[0];
    if (y1 < 0.0 || y1 >= 1.0 || w1 < 0.0)
        return;
    double wMax = w1;

    double y2, w2;
    int ci = 1; // curve cursor == legacy table iterator position

    // --- if first entry not at zero ht. then add an initial entry (shape.c:92-97)
    if (y1 != 0.0) {
        y2 = y1;
        w2 = w1;
        y1 = 0.0;
        w1 = 0.0;
    }
    // --- otherwise get next entry in the user's shape curve (shape.c:99-115)
    else {
        if (ci >= n_pts)
            return;
        y2 = curve_x[ci];
        w2 = curve_y[ci];
        ++ci;
        if (y2 < y1 || w2 < 0.0)
            return;
        if (y2 > 1.0)
            y2 = 1.0;
        if (w2 > wMax)
            wMax = w2;
    }

    // --- number of entries & interval size in geom. tables (shape.c:118-120)
    const int n = N_TRANSECT_TBL - 1; // == legacy N_SHAPE_TBL - 1
    const double dy = 1.0 / static_cast<double>(n);

    // --- initialize geometry tables (shape.c:123-127)
    td.area_tbl[0] = 0.0;
    td.hrad_tbl[0] = 0.0;
    td.width_tbl[0] = w1;
    double Ptotal = w1;
    double Atotal = 0.0;

    // --- fill in rest of geometry tables (shape.c:130-174)
    double y = 0.0;
    double w = w1;
    for (int i = 1; i <= n; ++i) {
        double yLast = y;
        double wLast = w;
        y = y + dy;

        // do not allow height to exceed 1.0 (shape.c:140-142, TINY = 1e-6)
        if (std::fabs(y - 1.0) < 1.0e-6)
            y = 1.0;

        // if height exceeds current curve interval, move to next one
        // (shape.c:146-154 — an if, not a loop; getNextInterval loops inside)
        if (y > y2) {
            if (!shapeGetNextInterval(curve_x, curve_y, n_pts, ci, y, yLast, wLast, y1, y2, w1, w2,
                                      wMax, Atotal, Ptotal))
                return;
            yLast = y1;
            wLast = w1;
        }

        // top width, area & perimeter of current interval (shape.c:157-159)
        w = shapeGetWidth(y, y1, y2, w1, w2);
        Atotal += shapeGetArea(y, w, yLast, wLast);
        Ptotal += shapeGetPerim(y, w, yLast, wLast);

        // add top width to total perimeter if at top of shape
        // (shape.c:162-164 — legacy adds w2, NOT the interpolated w)
        if (y == 1.0)
            Ptotal += w2;

        // update table values (shape.c:167-173)
        td.width_tbl[i] = w;
        td.area_tbl[i] = Atotal;
        if (Ptotal > 0.0)
            td.hrad_tbl[i] = Atotal / Ptotal;
        else
            td.hrad_tbl[i] = 0.0;
    }

    // --- unit-height full-depth properties (shape.c:177-178)
    double aFull = td.area_tbl[n];
    double rFull = td.hrad_tbl[n];

    // --- max. section factor & its area (getSmax, shape.c:189-212), computed
    //     on the UNNORMALIZED tables before normalization, like legacy.
    double sMax = 0.0, aMax = 0.0;
    for (int i = 1; i <= n; ++i) {
        double sf = td.area_tbl[i] * std::pow(td.hrad_tbl[i], 2.0 / 3.0);
        if (sf > sMax) {
            sMax = sf;
            aMax = td.area_tbl[i];
        }
    }
    td.s_max = sMax; // unit-height values; caller scales per xsect.c:685-686
    td.a_max = aMax;

    // --- normalize tables (normalizeShapeTables, shape.c:229-239)
    if (aFull == 0.0 || rFull == 0.0 || wMax == 0.0)
        return;
    for (int i = 0; i <= n; ++i) {
        td.area_tbl[i] /= aFull;
        td.hrad_tbl[i] /= rFull;
        td.width_tbl[i] /= wMax;
    }

    // --- scale to physical units (xsect_setCustomXsectParams, xsect.c:681-683)
    td.w_max = wMax * y_full;
    td.a_full = aFull * y_full * y_full;
    td.r_full = rFull * y_full;

    xsect::build_invlookup_lut(td.area_lut, td.area_tbl, N_TRANSECT_TBL);
}

bool buildFromStore(const TransectStore& ts, int index, double ucf_length, TransectData& td) {
    const auto ut = static_cast<std::size_t>(index);
    td.name = ts.names[ut];
    td.n_left = ts.n_left[ut];
    td.n_right = ts.n_right[ut];
    td.n_channel = ts.n_channel[ut];
    if (td.n_channel <= 0.0)
        return false;
    td.stations = ts.stations[ut];
    td.elevations = ts.elevations[ut];
    td.length_factor = ts.length_factor[ut];
    // PARITY: legacy transect setParams/addStation (transect.c:360-410)
    // transform the raw [TRANSECTS] GR data BEFORE building the tables:
    //   Station = x * Xfactor / UCF(LENGTH)          (mult, then divide)
    //   Elev    = (y + Yfactor) / UCF(LENGTH),  Yfactor = x9 / UCF
    //   Xbank   = xbank * Xfactor / UCF(LENGTH)      (as the stations, so
    //             getFlow's exact Station == Xbank test finds the banks)
    // The elevation OFFSET (x9, e.g. 799/798 in extran8a) is the load-
    // bearing part: legacy builds every slice area/width/hrad at the
    // real bed elevation (~800 ft), so `y - yhi` rounds at that
    // magnitude. Building on the raw ~0-ft elevations rounds
    // differently (~1e-13 per entry) and breaks bit-parity even though
    // the geometry is offset-invariant in exact arithmetic. Applied to
    // the td COPY only, so [TRANSECTS] round-trips the raw GR values.
    double xFactor = ts.x_factor[ut]; // parse-time 0→1 default
    if (xFactor == 0.0)
        xFactor = 1.0;
    const double yFactor = ts.y_factor[ut] / ucf_length; // x9 / UCF
    for (auto& s : td.stations)
        s = s * xFactor / ucf_length;
    for (auto& e : td.elevations)
        e = (e + yFactor) / ucf_length;
    td.x_left_bank = ts.x_left_bank[ut] * xFactor / ucf_length;
    td.x_right_bank = ts.x_right_bank[ut] * xFactor / ucf_length;
    buildTables(td);
    return true;
}

} // namespace transect
} // namespace openswmm
