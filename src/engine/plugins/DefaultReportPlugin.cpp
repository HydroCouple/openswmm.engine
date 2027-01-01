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
 * @file      DefaultReportPlugin.cpp
 * @brief     DefaultReportPlugin — legacy SWMM-compatible .rpt report writer.
 *
 * @details Replicates the report format from EPA SWMM 5.x report.c,
 *          statsrpt.c, and inputrpt.c. Reference: src/legacy/engine/report.c,
 *          statsrpt.c, inputrpt.c, text.h for format strings.
 *
 * @see Legacy reference: src/legacy/engine/report.c, statsrpt.c, inputrpt.c
 * @ingroup engine_plugins
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../core/Constants.hpp"
#include "DefaultReportPlugin.hpp"
#include "core/FileIO.hpp" // issue #7: UTF-8 paths on Windows

#include "../../../include/openswmm/plugin_sdk/PluginState.hpp"
#include "../../../include/openswmm/plugin_sdk/SimulationSnapshot.hpp"
#include "../core/SimulationContext.hpp"
#include "../quality/MsxSurfaceQuality.hpp"
#include "../quality/MsxLidReactions.hpp"
#include "../transport/components/ReactionModule/ReactionGeometry.hpp" // attached inventories
#include "../core/UnitConversion.hpp"
#include "../core/DateTime.hpp"
#include "../output/ReportTables.hpp"   // G-08: summary tables shared with swmm_summary_*
#include "../hydraulics/Node.hpp"       // node::getVolume — storage volume from its depth-relation
#include "../hydraulics/Link.hpp"       // link::buildXSectParams — street spread at max depth
#include "../hydraulics/XSectBatch.hpp" // xsect::getWofY
#include "../hydraulics/Transect.hpp"   // shape / street geometry tables
#include "../hydraulics/Street.hpp"
#include "../input/PostParseResolver.hpp"     // conduit_transect — a conduit's transect by name
#include "../transport/TransportPolicy.hpp"   // E2: Domain x Species matrix block
#include "../2d/quality/SurfaceQuality2D.hpp" // S7: 2D Surface Washoff Summary
#include "../2d/data/MeshData.hpp"
#include "../2d/subsurface/SubsurfaceData.hpp"           // G-O: 2D Aquifer Continuity
#include "../2d/subsurface/SubsurfaceTransportState.hpp" // T7.5: its quality twin
#ifdef OPENSWMM_HAS_2D
#include "../2d/SurfaceRouter2D.hpp" // 2D Outfall Tailwater Summary
#endif

#include <version.h>

#include <array>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace openswmm {

// Matching legacy FlowUnitWords[], InfilModelWords[], RouteModelWords[]
static const char* FlowUnitWords[] = {"CFS", "GPM", "MGD", "CMS", "LPS", "MLD"};
static const char* InfilModelWords[] = {"HORTON", "MODIFIED_HORTON", "GREEN_AMPT",
                                        "MODIFIED_GREEN_AMPT", "CURVE_NUMBER"};
static const char* SurchargeWords[] = {"EXTRAN", "SLOT", "DYNAMIC_SLOT", "TPA"};
static const char* NodeTypeWords[] = {"JUNCTION", "OUTFALL", "DIVIDER", "STORAGE"};
static const char* LinkTypeWords[] = {"CONDUIT", "PUMP", "ORIFICE", "WEIR", "OUTLET"};
static const char* RainTypeWords[] = {"INTENSITY", "VOLUME", "CUMULATIVE"};
// Spelled as legacy XsectTypeWords (keywords.c), which the report prints.
static const char* XsectShapeWords[] = {
    "CIRCULAR",     "FILLED_CIRCULAR", "RECT_CLOSED", "RECT_OPEN",       "TRAPEZOIDAL",
    "TRIANGULAR",   "PARABOLIC",       "POWER",       "MODBASKETHANDLE", "EGG",
    "HORSESHOE",    "GOTHIC",          "CATENARY",    "SEMIELLIPTICAL",  "BASKETHANDLE",
    "SEMICIRCULAR", "RECT_TRIANGULAR", "RECT_ROUND",  "HORIZ_ELLIPSE",   "VERT_ELLIPSE",
    "ARCH",         "IRREGULAR",       "CUSTOM",      "FORCE_MAIN",      "STREET",
    "DUMMY",        "POLYGON"};

// ---------------------------------------------------------------------------
// Date/time helpers using DateTime.hpp
// ---------------------------------------------------------------------------

/** @brief Format a positive SWMM serial day as MM/DD/YYYY.
 * @param date Finite SWMM date (day zero 1899-12-30); nonpositive prints N/A.
 * @param[out] buf Writable destination with at least buflen bytes.
 * @param buflen Positive byte capacity; snprintf truncates with termination.
 * Calendar range/finite conversion preconditions follow datetime::decodeDate(). */
static void dateToStr(double date, char* buf, int buflen) {
    if (date <= 0.0) {
        std::snprintf(buf, buflen, "N/A");
        return;
    }
    int y, m, d;
    datetime::decodeDate(date, y, m, d);
    std::snprintf(buf, buflen, "%02d/%02d/%04d", m, d, y);
}

/** @brief Format the time fraction of a SWMM serial day as HH:MM:SS.
 * @param date Finite serial day understood by datetime::decodeTime().
 * @param[out] buf Writable array of at least buflen bytes.
 * @param buflen Positive byte capacity; snprintf truncates with termination. */
static void timeToStr(double date, char* buf, int buflen) {
    int h, mn, s;
    datetime::decodeTime(date, h, mn, s);
    std::snprintf(buf, buflen, "%02d:%02d:%02d", h, mn, s);
}

/// One species continuity table: rows by label, a column per species. A NaN prints as n/a.
struct SpeciesTable {
    struct Column {
        std::string name, unit;
        std::vector<double> values;
    };
    std::string title;
    std::vector<const char*> labels;
    std::vector<Column> columns;
};

/// Species continuity error, percent, above which the report adds a warning line.
static constexpr double kSpeciesContinuityWarnPct = 5.0;

/** @brief Write a species table in the layout of Quality Routing Continuity, five species a block.
 * @param f Open report stream.
 * @param table Labels of 26 characters and as many values per column; no columns writes nothing.
 * @note A table whose last row is the continuity error is followed by one WARNING line for each
 * species whose error exceeds kSpeciesContinuityWarnPct in magnitude. */
static void writeSpeciesTable(FILE* f, const SpeciesTable& table) {
    const auto& cols = table.columns;
    for (std::size_t c1 = 0; c1 < cols.size(); c1 += 5) {
        const std::size_t c2 = std::min(c1 + 5, cols.size());
        std::fprintf(f, "\n  **************************");
        for (std::size_t c = c1; c < c2; ++c)
            std::fprintf(f, "%14s", cols[c].name.c_str());
        std::fprintf(f, "\n  %-26s", table.title.c_str());
        for (std::size_t c = c1; c < c2; ++c) // a title over 26 characters eats into the first
            std::fprintf(f, "%*s",
                         c == c1 ? 14 - std::max(0, static_cast<int>(table.title.size()) - 26) : 14,
                         cols[c].unit.c_str());
        std::fprintf(f, "\n  **************************");
        for (std::size_t c = c1; c < c2; ++c)
            std::fprintf(f, "    ----------");
        for (std::size_t k = 0; k < table.labels.size(); ++k) {
            std::fprintf(f, "\n  %s", table.labels[k]);
            for (std::size_t c = c1; c < c2; ++c)
                if (std::isnan(cols[c].values[k]))
                    std::fprintf(f, "%14s", "n/a");
                else
                    std::fprintf(f, "%14.3f", cols[c].values[k]);
        }
        std::fprintf(f, "\n  \n  ");
    }
    // A species balance that does not close is easy to miss in a table, so say it in words.
    if (table.labels.empty() || std::strncmp(table.labels.back(), "Continuity Error", 16) != 0)
        return;
    for (const auto& col : cols) {
        const double err = col.values.back();
        if (std::isfinite(err) && std::fabs(err) > kSpeciesContinuityWarnPct)
            std::fprintf(f, "\n  WARNING: %s continuity error of %.1f %% for species %s.\n  ",
                         table.title.c_str(), err, col.name.c_str());
    }
}

/** @brief Continuity error of a species, percent of its supply.
 * @param in Initial mass plus every inflow and the clamp's addition.
 * @param out Final mass plus every loss except reaction.
 * @param reacted Net mass reacted; net production (negative) is supply, not a negative loss, so
 * a species that only reactions make has a denominator.
 * @return 100 (1 - out/in), as Quality Routing Continuity; 0 for a difference under 0.001. */
static double speciesError(double in, double out, double reacted) {
    in += std::max(-reacted, 0.0);
    out += std::max(reacted, 0.0);
    if (std::fabs(in - out) < 0.001)
        return 0.0;
    if (in > 0.0)
        return 100.0 * (1.0 - out / in);
    return out > 0.0 ? 100.0 * (in / out - 1.0) : 0.0;
}

/** @brief Factor from a reaction species' own mass unit to the reported one, and its name.
 * @param rx Reaction system.
 * @param s Valid species index.
 * @param per_mg Report mass unit (lbs or kg) per mg.
 * @param load_word Its name.
 * @return MG and UG species in the report's mass; any other unit unconverted, "conc*L". */
static std::pair<double, std::string> speciesMassUnit(const ReactionData& rx, std::size_t s,
                                                      double per_mg, const char* load_word) {
    std::string u = s < rx.species_units.size() ? rx.species_units[s] : std::string();
    for (auto& ch : u)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (u.rfind("MG", 0) == 0)
        return {per_mg, load_word};
    if (u.rfind("UG", 0) == 0)
        return {per_mg / 1000.0, load_word};
    return {1.0, "conc*L"};
}

#ifdef OPENSWMM_HAS_2D
/** @brief Write the mesh's species continuity and its attached inventories.
 * @param f Open report stream.
 * @param ctx Reaction system and pollutant units.
 * @param router Finalized mesh router; its ledgers are in concentration x m3.
 * @param per_mg Report mass unit per mg.
 * @param load_word Its name.
 * A row whose reaction the mesh does not book (reaction species without an attached one, outside
 * the CPU marcher's RK2 stepping coupled to an aquifer) prints n/a for the reaction and the error. */
static void writeMeshSpeciesTables(FILE* f, const SimulationContext& ctx,
                                   const twoD::SurfaceRouter2D& router, double per_mg,
                                   const char* load_word) {
    constexpr double kLitresPerM3 = 1000.0;
    const auto& tr = router.state().transport;
    const auto& rx = ctx.reactions;
    const auto& init = router.initialSpeciesMass();
    const auto& options = router.options();
    const bool booked =
        !tr.reacted.empty() ||
        (router.subsurface().active() && router.backendName().rfind("cpu", 0) == 0 &&
         options.rk2Stages() && options.momentum == twoD::Momentum2D::FULL_SWE);
    auto at = [](const std::vector<double>& v, std::size_t s) { return s < v.size() ? v[s] : 0.0; };
    SpeciesTable water{
        "2D Surface Species Continuity",
        {"Initial Stored Mass ......", "Rainfall Inflow ..........", "Washoff Inflow ...........",
         "1D -> 2D Inflow ..........", "Boundary Inflow ..........", "Aquifer Return Inflow ....",
         "Bed Porewater Net Inflow .", "Runtime Source Inflow ....", "Runtime Source Outflow ...",
         "2D -> 1D Outflow .........", "Boundary Outflow .........", "Infiltration Loss ........",
         "Mass Reacted .............", "Settled to Bed ...........", "Final Stored Mass ........",
         "Continuity Error (%) ....."},
        {}};
    for (int row = 0; row < tr.n_pollut + tr.n_msx; ++row) { // age and temperature are no mass
        const auto s = static_cast<std::size_t>(row);
        double cf = 1.0;
        std::string unit = "conc*L";
        bool reacts;
        if (row < tr.n_pollut) {
            const auto mu = ctx.pollutants.units[s];
            if (mu != MassUnits::COUNTS_PER_L) {
                cf = mu == MassUnits::UG_PER_L ? per_mg / 1000.0 : per_mg;
                unit = load_word;
            }
            reacts = ctx.pollutants.k_decay[s] != 0.0;
        } else {
            const auto m = static_cast<std::size_t>(tr.reactionSpecies(row - tr.n_pollut));
            std::tie(cf, unit) = speciesMassUnit(rx, m, per_mg, load_word);
            reacts = rx.pipe_form[m] != ReactionExprForm::NONE;
        }
        double fin = 0.0;
        for (int c = 0; c < tr.n_cells; ++c)
            fin += tr.cell_mass[tr.idx(row, c)];
        std::vector<double> v = {at(init, s),
                                 at(tr.gained_rainfall, s),
                                 at(tr.gained_washoff, s),
                                 at(tr.gained_coupling, s),
                                 at(tr.gained_boundary, s),
                                 at(tr.gained_exfiltration, s),
                                 at(tr.gained_bed, s),
                                 at(tr.gained_external, s),
                                 at(tr.lost_external, s),
                                 at(tr.lost_coupling, s),
                                 at(tr.lost_boundary, s),
                                 at(tr.lost_infiltration, s),
                                 router.surfaceReactionLoss(row),
                                 at(tr.settled, s),
                                 fin};
        double in = std::max(v[6], 0.0), out = std::max(-v[6], 0.0) + v[13] + v[14];
        for (std::size_t k : {0, 1, 2, 3, 4, 5, 7})
            in += v[k];
        for (std::size_t k : {8, 9, 10, 11})
            out += v[k];
        double err = speciesError(in, out, v[12]);
        if (reacts && !booked)
            v[12] = err = std::numeric_limits<double>::quiet_NaN();
        for (double& x : v)
            x *= kLitresPerM3 * cf;
        v.push_back(err);
        water.columns.push_back({tr.row_names[s], unit, std::move(v)});
    }
    SpeciesTable attached{"2D Attached Species Storage",
                          {"Initial Attached Mass ....", "Settled from Water .......",
                           "Mass Reacted .............", "Final Attached Mass ......",
                           "Continuity Error (%) ....."},
                          {}};
    for (std::size_t a = 0; a < tr.attached_species.size(); ++a) {
        const auto m = static_cast<std::size_t>(tr.attached_species[a]);
        const auto [cf, unit] = speciesMassUnit(rx, m, per_mg, load_word);
        double settled = 0.0;
        for (std::size_t s = 0; s < tr.particle_bed.size(); ++s)
            if (tr.particle_bed[s] == static_cast<int>(a))
                settled += at(tr.settled, s);
        const double start = at(router.initialAttachedMass(), a),
                     reacted = settled - at(tr.attached_gained, a),
                     fin = tr.attachedTotal(static_cast<int>(a), router.mesh().tri_area);
        std::vector<double> v = {start, settled, reacted, fin};
        for (double& x : v)
            x *= kLitresPerM3 * cf;
        v.push_back(speciesError(start + settled, fin, reacted));
        attached.columns.push_back(
            {tr.attached_names[a], unit == load_word ? unit : rx.species_units[m], std::move(v)});
    }
    std::fprintf(f, "\n  \n  ");
    writeSpeciesTable(f, water);
    writeSpeciesTable(f, attached);
}
#endif

/** @brief Format an integer duration with hours that may exceed twenty-three.
 * @param secs Nonnegative elapsed seconds; negative values are not normalized.
 * @param[out] buf Writable array of at least buflen bytes.
 * @param buflen Positive byte capacity; snprintf can truncate output. */
static void secsToHMS(int secs, char* buf, int buflen) {
    int h = secs / 3600;
    int m = (secs % 3600) / 60;
    int s = secs % 60;
    std::snprintf(buf, buflen, "%02d:%02d:%02d", h, m, s);
}

/// Format a OADate (days since 12/30/1899) as "days hr:min" relative to a start date.
/** @brief Format elapsed serial days as day-count and truncated hours/minutes.
 * @param date Finite report date.
 * @param start_date Finite reference serial day; either nonpositive input produces empty text.
 * @param[out] buf Writable array of at least buflen bytes.
 * @param buflen Positive capacity. Date difference must fit int day conversion;
 * negative elapsed differences are formatted through floor arithmetic, not clamped. */
static void elapsedToStr(double date, double start_date, char* buf, int buflen) {
    if (date <= 0.0 || start_date <= 0.0) {
        std::snprintf(buf, buflen, "");
        return;
    }
    double elapsed = date - start_date;
    int days = static_cast<int>(std::floor(elapsed));
    double frac = elapsed - days;
    int hours = static_cast<int>(frac * 24.0);
    int mins = static_cast<int>((frac * 24.0 - hours) * 60.0);
    std::snprintf(buf, buflen, "%4d  %02d:%02d", days, hours, mins);
}

/// Decompose elapsed date into days/hrs/mins components
// legacy getElapsedTime (swmm5.c) + datetime_decodeTime: time since the
// REPORT start, rounded to the nearest second before it is split, so a
// maximum at 12:59:59.99 reads 13:00 (truncating the fraction read 12:59).
/** @brief Split report-relative elapsed time into day/hour/minute display fields.
 * @param date Finite SWMM serial day; nonpositive date yields zeros.
 * @param report_start Finite reference serial day; a nonpositive difference yields zeros.
 * @param[out] days Whole positive elapsed days, fitting int.
 * @param[out] hrs Hours within the day.
 * @param[out] mins Minute remainder after rounding fractional day to seconds.
 * A rounded 86,400 seconds clamps to 86,399 rather than carrying into the next day. */
static void elapsedToParts(double date, double report_start, int& days, int& hrs, int& mins) {
    days = hrs = mins = 0;
    if (date <= 0.0)
        return;
    const double x = date - report_start;
    if (x <= 0.0)
        return;
    days = static_cast<int>(x);
    int secs = static_cast<int>(std::floor((x - std::floor(x)) * constants::SEC_PER_DAY + 0.5));
    if (secs >= constants::SEC_PER_DAY_INT)
        secs = 86399;
    const int total_mins = secs / 60;
    hrs = total_mins / 60;
    mins = total_mins % 60;
    if (hrs > 23)
        hrs = 0;
}

/** @brief Select a node-type report token.
 * @param nt Enum integer in [0,3], otherwise defaults to Junction.
 * @return Borrowed static uppercase token; never free. */
static const char* nt_str(int nt) {
    return (nt >= 0 && nt <= 3) ? NodeTypeWords[nt] : "JUNCTION";
}
/** @brief Select a link-type report token.
 * @param lt Enum integer in [0,4], otherwise defaults to Conduit.
 * @return Borrowed static uppercase token; never free. */
static const char* lt_str(int lt) {
    return (lt >= 0 && lt <= 4) ? LinkTypeWords[lt] : "CONDUIT";
}

#define WRITE(f, s) std::fprintf(f, "\n  %s", s)

/** @brief Decimals of a reported flow (legacy FlowFmt: 3 for MGD/CMS, 2 otherwise).
 * @param fu Flow-unit enum; MGD/CMS use three decimals, every other integer two.
 * @return 3 or 2. */
static int flowPrec(int fu) {
    return (fu == 2 || fu == 3) ? 3 : 2;
}

/** @brief Write a number in a fixed-width column without ever running into its neighbor
 * (#35, EPA SWMM #109; legacy statsrpt.c writeFixed()).
 * @param f Open report stream.
 * @param width Column width in characters.
 * @param prec Decimals of the fixed form.
 * @param x Value to write.
 * @details "%W.Pf" when it fits the column, which keeps every report that fit before
 * byte-identical; a wider value switches to the exponent form in the same width (W-6 significant
 * digits), so a 7-digit flow prints as 1.06e+06 instead of fusing with the column before it. */
static void writeFixed(FILE* f, int width, int prec, double x) {
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%*.*f", width, prec, x);
    if (n > width)
        std::snprintf(buf, sizeof(buf), "%*.*g", width, std::max(1, width - 6), x);
    std::fprintf(f, "%s", buf);
}

/** @brief Write a flow in the report's 9-character flow column (see writeFixed()).
 * @param f Open report stream.
 * @param fu Flow-unit enum selecting the decimals.
 * @param x Flow in report units. */
static void writeFlow(FILE* f, int fu, double x) {
    writeFixed(f, 9, flowPrec(fu), x);
}

/** @brief Pad the current report row with spaces to a fixed width, so that columns appended
 * after a row of variable length line up (#41; legacy statsrpt.c padRowTo()).
 * @param f Open report stream.
 * @param row_start std::ftell just after the row's newline, so that a text-mode CR+LF never
 * counts toward the row; negative (an unseekable stream) writes one space instead.
 * @param width Width the row is padded to. */
static void padRowTo(FILE* f, long row_start, int width) {
    if (row_start < 0) {
        std::fprintf(f, " ");
        return;
    }
    for (long n = std::ftell(f) - row_start; n < width; ++n)
        std::fputc(' ', f);
}

// Project land-area units → internal ft². Subcatchment area is stored in
// acres (US) or hectares (SI); multiply by this to get ft² (43560 for US,
// 107639 for SI). Matches legacy 1/UCF(LANDAREA).
/** @brief Convert authored land-area values to internal square feet.
 * @param flow_units Project flow-unit enum; values >=3 choose hectares, lower values acres.
 * @return Reciprocal LANDAREA conversion factor, without validating the enum. */
static double landAreaToFt2(int flow_units) {
    const int us = (flow_units >= 3) ? 1 : 0; // CMS/LPS/MLD → SI
    return 1.0 / ucf::Ucf[ucf::LANDAREA][us];
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

DefaultReportPlugin::DefaultReportPlugin(std::string rpt_path)
    : rpt_path_(std::move(rpt_path)), state_(PluginState::LOADED) {}

DefaultReportPlugin::~DefaultReportPlugin() {
    if (file_) {
        std::fprintf(file_, "\n\n  [Report interrupted — simulation did not complete normally]\n");
        std::fflush(file_);
        std::fclose(file_);
        file_ = nullptr;
    }
}

int DefaultReportPlugin::initialize(const std::vector<std::string>& /*init_args*/,
                                    const IPluginComponentInfo* /*info*/) {
    state_ = PluginState::INITIALIZED;
    return 0;
}

int DefaultReportPlugin::validate(const SimulationContext& /*ctx*/) {
    state_ = PluginState::VALIDATED;
    return 0;
}

int DefaultReportPlugin::prepare(const SimulationContext& ctx) {
    // Open the report file early and write preamble (title, input summaries,
    // analysis options) so they are available immediately — even if the
    // simulation crashes before write_summary() is called.
    if (!rpt_path_.empty() && !ctx.options.rpt_disabled) {
        file_ = openswmm::io::fopen_utf8(rpt_path_, checkpoint_fresh_ ? "wx" : "w");
        if (!file_ && checkpoint_fresh_) {
            last_error_ = "Cannot create the exclusive managed-session report.";
            state_ = PluginState::ERROR;
            return -1;
        }
        if (file_) {
            write_preamble(file_, ctx);
            std::fflush(file_);
        }
    }

    state_ = PluginState::PREPARED;
    return 0;
}

int DefaultReportPlugin::update(const SimulationSnapshot& /*snapshot*/) {
    state_ = PluginState::UPDATING;
    return 0;
}

// Legacy input.c reports at most MAXERRS (100) input errors, then
// "Maximum error count exceeded." and stops reading. ctx.errors keeps every
// error for API callers; only the .rpt is capped. `from` is the first index
// not yet written.
// Messages are stored with their own leading blanks; legacy prints every
// error and warning at a two-blank indent.
/** @brief Borrow diagnostic text after leading ASCII spaces.
 * @param m String retained by caller during use.
 * @return Pointer into m's NUL-terminated storage, possibly its terminator. Tabs
 * are not stripped; mutation/destruction invalidates the pointer. */
static const char* unindented(const std::string& m) {
    const auto k = m.find_first_not_of(' ');
    return m.c_str() + (k == std::string::npos ? m.size() : k);
}

/** @brief Append not-yet-written input errors with the legacy one-hundred-error cap.
 * @param f Required writable borrowed stream.
 * @param ctx Borrowed context: its ordered errors, and their input rows. An error raised at an
 * input row is followed, as in legacy report_writeInputErrorMsg, by "at line N of [SECTION]
 * section:" and the row as written (E3.3, benchmarks issue #7).
 * @param from First unwritten index; entries at/above one hundred are suppressed.
 * A maximum-count notice prints when total exceeds one hundred and from<=100.
 * Does not update the caller's count or report fprintf failure. */
static void write_errors(std::FILE* f, const SimulationContext& ctx, std::size_t from) {
    constexpr std::size_t kMaxErrs = 100;
    const auto& errors = ctx.errors;
    for (std::size_t i = from; i < errors.size() && i < kMaxErrs; ++i) {
        std::fprintf(f, "\n  %s", unindented(errors[i]));
        if (i >= ctx.error_locations.size())
            continue;
        const auto& loc = ctx.error_locations[i];
        if (loc.exact && loc.line > 0)
            std::fprintf(f, " at line %d of [%s] section:\n  %s\n", loc.line, loc.section.c_str(),
                         loc.row.c_str());
    }
    if (errors.size() > kMaxErrs && from <= kMaxErrs)
        std::fprintf(f, "\n  \n  Maximum error count exceeded.");
}

int DefaultReportPlugin::finalize(const SimulationContext& ctx) {
    // Flush any errors/warnings that accumulated during the simulation.
    // This ensures they are persisted even if write_summary() never runs.
    if (file_) {
        write_errors(file_, ctx, errors_written_);
        errors_written_ = ctx.errors.size();

        for (std::size_t i = warnings_written_; i < ctx.warnings.size(); ++i)
            std::fprintf(file_, "\n  %s", unindented(ctx.warnings[i]));
        warnings_written_ = ctx.warnings.size();

        std::fflush(file_);
    }

    state_ = PluginState::FINALIZED;
    return 0;
}

// ---------------------------------------------------------------------------
// write_summary — coordinator for progressive report writing
// ---------------------------------------------------------------------------

int DefaultReportPlugin::write_summary(const SimulationContext& ctx) {
    if (rpt_path_.empty())
        return 0;
    if (ctx.options.rpt_disabled)
        return 0;

    FILE* f = file_;

    if (!f) {
        // Fallback: prepare() was not called or file open failed.
        // Write the entire report monolithically.
        f = openswmm::io::fopen_utf8(rpt_path_, checkpoint_fresh_ ? "wx" : "w");
        if (!f)
            return -1;
        write_preamble(f, ctx);

        // Write all errors/warnings
        write_errors(f, ctx, 0);
        for (const auto& warn : ctx.warnings)
            std::fprintf(f, "\n  %s", unindented(warn));
    }

    // Write result sections (continuity, statistics, summaries)
    write_results(f, ctx);

    if (!ctx.snowpacks.report_values.empty()) {
        std::fprintf(
            f,
            "\n\n  Snow Process Water and Energy Balance (SI)\n  -----------------------------------------\n");
        for (const auto& row : ctx.snowpacks.report_values)
            std::fprintf(f, "\n  %-44s % .9g", row.first.c_str(), row.second);
        std::fprintf(
            f,
            "\n  Negative sublimation is condensation; energy includes the active ground layer.\n");
    }

    // Write analysis timing and close
    write_timing(f, ctx);

    std::fclose(f);
    file_ = nullptr;
    return 0;
}

// ---------------------------------------------------------------------------
// write_preamble — title, input summaries, analysis options
// ---------------------------------------------------------------------------

void DefaultReportPlugin::write_preamble(std::FILE* f, const SimulationContext& ctx) {
    char ds[32], ts[16], buf[64];
    const auto& opt = ctx.options;

    int fu = static_cast<int>(opt.flow_units);
    if (fu < 0 || fu > 5)
        fu = 0;

    const ucf::DisplayUnits du_opt = ucf::DisplayUnits::from(opt);

    // =====================================================================
    // Title — matches legacy FMT01
    // =====================================================================
    std::fprintf(f, "\n  OPENSWMM ENGINE - VERSION %s", OPENSWMM_VERSION_FULL);
    std::fprintf(f, "\n  ------------------------------------------------------------");
    std::fprintf(f, "\n"); // legacy FMT10

    // Warnings raised while legacy reads the input (unknown section / option
    // keyword) carry their own leading "\n  " and precede the title; the rest
    // come from validation, after it.
    for (const auto& warn : ctx.warnings)
        if (!warn.empty() && warn[0] == '\n')
            std::fprintf(f, "\n  %s", warn.c_str());

    // [TITLE]: legacy keeps at most MAXTITLE (3) lines, skips comment lines,
    // and stores each raw line with its line feed turned into a blank.
    {
        int n_title = 0;
        for (const auto& line : ctx.title_notes) {
            const auto first = line.find_first_not_of(" \t");
            if (first == std::string::npos || line[first] == ';')
                continue;
            if (n_title++ == 3)
                break;
            std::fprintf(f, "\n  %s ", line.c_str());
        }
    }

    // Errors — matches legacy report_writeErrorMsg() format
    write_errors(f, ctx, 0);
    errors_written_ = ctx.errors.size();

    // Warnings — matches legacy report_writeWarningMsg() format
    for (const auto& warn : ctx.warnings)
        if (warn.empty() || warn[0] != '\n')
            std::fprintf(f, "\n  %s", unindented(warn));
    warnings_written_ = ctx.warnings.size();

    // =====================================================================
    // Element Count — matches legacy inputrpt_writeInput()
    // =====================================================================
    if (opt.rpt_input) {
        WRITE(f, "");
        WRITE(f, "*************");
        WRITE(f, "Element Count");
        WRITE(f, "*************");
        std::fprintf(f, "\n  Number of rain gages ...... %d", ctx.n_gages());
        std::fprintf(f, "\n  Number of subcatchments ... %d", ctx.n_subcatches());
        std::fprintf(f, "\n  Number of nodes ........... %d", ctx.n_nodes());
        std::fprintf(f, "\n  Number of links ........... %d", ctx.n_links());
        std::fprintf(f, "\n  Number of pollutants ...... %d", ctx.n_pollutants());
        std::fprintf(f, "\n  Number of land uses ....... %d",
                     static_cast<int>(ctx.landuse_names.size()));

        WRITE(f, "");
        WRITE(f, "");

        // =====================================================================
        // Pollutant / Landuse Summary — legacy inputrpt.c
        // =====================================================================
        if (ctx.n_pollutants() > 0) {
            static const char* const kQualUnits[] = {"MG/L", "UG/L", "#/L"};
            WRITE(f, "*****************");
            WRITE(f, "Pollutant Summary");
            WRITE(f, "*****************");
            std::fprintf(f, "\n                               Ppt.      GW         Kdecay");
            std::fprintf(
                f, "\n  Name                 Units   Concen.   Concen.    1/days    CoPollutant");
            std::fprintf(
                f, "\n  -----------------------------------------------------------------------");
            const auto& P = ctx.pollutants;
            for (int i = 0; i < ctx.n_pollutants(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                const int u = static_cast<int>(P.units[ui]);
                std::fprintf(f, "\n  %-20s %5s%10.2f%10.2f%10.2f",
                             ctx.pollutant_names.name_of(i).c_str(),
                             (u >= 0 && u <= 2) ? kQualUnits[u] : "MG/L", P.c_rain[ui], P.c_gw[ui],
                             P.k_decay[ui] * constants::SEC_PER_DAY);
                if (P.co_pollut[ui] >= 0)
                    std::fprintf(f, "    %-s  (%.2f)",
                                 ctx.pollutant_names.name_of(P.co_pollut[ui]).c_str(),
                                 P.co_frac[ui]);
            }
            WRITE(f, "");
            WRITE(f, "");
        }
        if (ctx.landuse_names.size() > 0) {
            WRITE(f, "***************");
            WRITE(f, "Landuse Summary");
            WRITE(f, "***************");
            std::fprintf(f, "\n                         Sweeping   Maximum      Last");
            std::fprintf(f, "\n  Name                   Interval   Removal     Swept");
            std::fprintf(f, "\n  ---------------------------------------------------");
            for (int i = 0; i < ctx.landuses.count(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                std::fprintf(f, "\n  %-20s %10.2f%10.2f%10.2f",
                             ctx.landuse_names.name_of(i).c_str(), ctx.landuses.sweep_interval[ui],
                             ctx.landuses.sweep_removal[ui], ctx.landuses.last_swept[ui]);
            }
            WRITE(f, "");
            WRITE(f, "");
        }

        // =====================================================================
        // Raingage Summary — matches legacy inputrpt.c
        // =====================================================================
        if (ctx.n_gages() > 0) {
            WRITE(f, "****************");
            WRITE(f, "Raingage Summary");
            WRITE(f, "****************");
            std::fprintf(
                f, "\n                                                      Data       Recording");
            std::fprintf(
                f, "\n  Name                 Data Source                    Type       Interval ");
            std::fprintf(
                f, "\n  ------------------------------------------------------------------------");

            for (int i = 0; i < ctx.n_gages(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                const auto& name = ctx.gage_names.name_of(i);
                int rt = ctx.gages.rain_type[ui];
                int interval_min = ctx.gages.interval_sec[ui] / 60;
                const char* rt_str = (rt >= 0 && rt <= 2) ? RainTypeWords[rt] : "INTENSITY";

                if (ctx.gages.source[ui] == RainSource::TIMESERIES) {
                    std::fprintf(f, "\n  %-20s %-30s %-10s %3d min.", name.c_str(),
                                 ctx.gages.ts_name[ui].c_str(), rt_str, interval_min);
                } else {
                    std::fprintf(f, "\n  %-20s %-30s %-10s %3d min.", name.c_str(),
                                 ctx.gages.file_path[ui].c_str(), rt_str, interval_min);
                }
            }
            WRITE(f, "");
            WRITE(f, "");
        }

        // =====================================================================
        // Subcatchment Summary — matches legacy inputrpt.c
        // =====================================================================
        if (ctx.n_subcatches() > 0) {
            WRITE(f, "********************");
            WRITE(f, "Subcatchment Summary");
            WRITE(f, "********************");
            std::fprintf(
                f,
                "\n  Name                       Area     Width   %%Imperv    %%Slope Rain Gage            Outlet              ");
            std::fprintf(
                f,
                "\n  -----------------------------------------------------------------------------------------------------------");

            for (int i = 0; i < ctx.n_subcatches(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                const auto& name = ctx.subcatch_names.name_of(i);
                int gage_idx = ctx.subcatches.gage[ui];
                const char* gage_name =
                    (gage_idx >= 0) ? ctx.gage_names.name_of(gage_idx).c_str() : "";
                int out_node = ctx.subcatches.outlet_node[ui];
                const char* outlet_name =
                    (out_node >= 0) ? ctx.node_names.name_of(out_node).c_str() : "";
                // legacy prints the outlet subcatchment when it drains to one
                const int out_sub = ctx.subcatches.outlet_subcatch[ui];
                if (out_node < 0 && out_sub >= 0)
                    outlet_name = ctx.subcatch_names.name_of(out_sub).c_str();

                std::fprintf(f, "\n  %-20s %10.2f%10.2f%10.2f%10.4f %-20s %-20s", name.c_str(),
                             (ctx.subcatches.area[ui] / ucf::UCF(ucf::LANDAREA, opt)) *
                                 ucf::UCF(ucf::LANDAREA, opt),
                             ctx.subcatches.width[ui] * du_opt.length,
                             ctx.subcatches.frac_imperv[ui] * 100.0,
                             ctx.subcatches.slope[ui] * 100.0, gage_name, outlet_name);
            }
            WRITE(f, "");
            WRITE(f, "");
        }

        // =====================================================================
        // LID Control Summary — legacy lid_writeSummary, written when some
        // subcatchment has LID area. Each subcatchment's units are listed in
        // legacy lidList order, which is [LID_USAGE] order REVERSED (prepended).
        // =====================================================================
        {
            const auto& LU = ctx.lid_usage;
            bool any_lid = false;
            for (int k = 0; k < LU.count() && !any_lid; ++k)
                any_lid =
                    LU.area[static_cast<std::size_t>(k)] * LU.number[static_cast<std::size_t>(k)] >
                    0.0;
            if (any_lid) {
                const double ucf_len = du_opt.length;
                const double ucf_len2 = ucf_len * ucf_len;
                const double la_ft2 = landAreaToFt2(fu);
                std::fprintf(f, "\n  *******************");
                std::fprintf(f, "\n  LID Control Summary");
                std::fprintf(f, "\n  *******************");
                std::fprintf(
                    f,
                    "\n                                   No. of        Unit        Unit      %% Area    %% Imperv      %% Perv");
                std::fprintf(
                    f,
                    "\n  Subcatchment     LID Control      Units        Area       Width     Covered     Treated     Treated");
                std::fprintf(
                    f,
                    "\n  ---------------------------------------------------------------------------------------------------");
                for (int j = 0; j < ctx.n_subcatches(); ++j) {
                    const double sub_area =
                        ctx.subcatches.area[static_cast<std::size_t>(j)] * la_ft2;
                    for (int k = LU.count() - 1; k >= 0; --k) {
                        const auto uk = static_cast<std::size_t>(k);
                        if (LU.subcatch_index[uk] != j)
                            continue;
                        const double area = LU.area[uk] / ucf_len2; // lid.c:551
                        const double width = LU.width[uk] / ucf_len;
                        const int lid = LU.lid_index[uk];
                        std::fprintf(f, "\n  %-16s %-16s", ctx.subcatch_names.name_of(j).c_str(),
                                     lid >= 0 ? ctx.lid_names.name_of(lid).c_str() : "");
                        std::fprintf(f, "%6d  %10.2f  %10.2f  %10.2f  %10.2f  %10.2f",
                                     LU.number[uk], area * ucf_len2, width * ucf_len,
                                     area * LU.number[uk] / sub_area * 100.0,
                                     LU.from_imperv[uk] / 100.0 * 100.0,
                                     LU.from_perv[uk] / 100.0 * 100.0);
                    }
                }
                WRITE(f, "");
                WRITE(f, "");
            }
        }

        // =====================================================================
        // Node Summary — matches legacy inputrpt.c
        // =====================================================================
        if (ctx.n_nodes() > 0) {
            WRITE(f, "************");
            WRITE(f, "Node Summary");
            WRITE(f, "************");
            std::fprintf(
                f,
                "\n                                           Invert      Max.    Ponded    External");
            std::fprintf(
                f,
                "\n  Name                 Type                 Elev.     Depth      Area    Inflow  ");
            std::fprintf(
                f,
                "\n  -------------------------------------------------------------------------------");

            // Which nodes carry an inflow, resolved in one pass over the inflow
            // rows instead of a scan of both row sets per node. The old form was
            // O(n_nodes x n_inflow_rows) — around 10^10 comparisons on a model
            // with 100k nodes and 100k inflows, all of it inside the report.
            std::vector<std::uint8_t> has_inflow(static_cast<std::size_t>(ctx.n_nodes()), 0u);
            auto mark = [&](const std::vector<int>& node_idx) {
                for (const int n : node_idx)
                    if (n >= 0 && n < ctx.n_nodes())
                        has_inflow[static_cast<std::size_t>(n)] = 1u;
            };
            mark(ctx.ext_inflows.node_idx);
            mark(ctx.dwf_inflows.node_idx);
            mark(ctx.rdii_assigns.node_idx); // legacy Node.rdiiInflow

            for (int i = 0; i < ctx.n_nodes(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                int nt = static_cast<int>(ctx.nodes.type[ui]);
                std::fprintf(f, "\n  %-20s %-16s%10.2f%10.2f%10.1f",
                             ctx.node_names.name_of(i).c_str(), nt_str(nt),
                             ctx.nodes.invert_elev[ui] * du_opt.length,
                             ctx.nodes.full_depth[ui] * du_opt.length,
                             ctx.nodes.ponded_area[ui] * du_opt.length * du_opt.length);
                if (has_inflow[ui] != 0u)
                    std::fprintf(f, "    Yes");
            }
            WRITE(f, "");
            WRITE(f, "");
        }

        // =====================================================================
        // Link Summary — matches legacy inputrpt.c
        // =====================================================================
        if (ctx.n_links() > 0) {
            WRITE(f, "************");
            WRITE(f, "Link Summary");
            WRITE(f, "************");
            std::fprintf(
                f,
                "\n  Name             From Node        To Node          Type            Length    %%Slope Roughness");
            std::fprintf(
                f,
                "\n  ---------------------------------------------------------------------------------------------");

            for (int i = 0; i < ctx.n_links(); ++i) {
                auto ui = static_cast<std::size_t>(i);
                int lt = static_cast<int>(ctx.links.type[ui]);
                int n1 = ctx.links.node1[ui], n2 = ctx.links.node2[ui];
                // legacy lists the end nodes in their original orientation
                const int dir = ctx.links.direction[ui];
                if (dir < 0)
                    std::swap(n1, n2);
                const char* n1_name = (n1 >= 0) ? ctx.node_names.name_of(n1).c_str() : "";
                const char* n2_name = (n2 >= 0) ? ctx.node_names.name_of(n2).c_str() : "";

                std::fprintf(f, "\n  %-16s %-16s %-16s ", ctx.link_names.name_of(i).c_str(),
                             n1_name, n2_name);

                if (lt == static_cast<int>(LinkType::CONDUIT)) {
                    const int cr = ctx.link_subtypes.conduit_row(i);
                    const auto& CD = ctx.link_subtypes.conduits;
                    // Legacy prints Conduit.roughness, which conduit_validate has
                    // replaced by the transect's channel n for an IRREGULAR
                    // conduit (link.c:1024); the stored value here stays authored.
                    double n_rep = (cr >= 0) ? CD.roughness[static_cast<size_t>(cr)] : 0.01;
                    if (cr >= 0 &&
                        ctx.links.xsect_shape[static_cast<size_t>(i)] == XsectShape::IRREGULAR) {
                        const int ti = openswmm::input::conduit_transect(ctx, i);
                        if (ti >= 0 && static_cast<size_t>(ti) < ctx.transects.n_channel.size() &&
                            ctx.transects.n_channel[static_cast<size_t>(ti)] > 0.0)
                            n_rep = ctx.transects.n_channel[static_cast<size_t>(ti)];
                    }
                    std::fprintf(
                        f, "%-12s%10.1f%10.4f%10.4f", "CONDUIT",
                        ((cr >= 0) ? CD.length[static_cast<size_t>(cr)] : 0.0) * du_opt.length,
                        ((cr >= 0) ? CD.slope[static_cast<size_t>(cr)] : 0.0) * 100.0 * dir, n_rep);
                } else if (lt == static_cast<int>(LinkType::PUMP)) {
                    // legacy "%-5s PUMP  " with PumpTypeWords; curve_type 1-5 is
                    // TYPE1..TYPE5, anything else (6, or no curve) is IDEAL
                    static const char* const kPumpWords[] = {"TYPE1", "TYPE2", "TYPE3", "TYPE4",
                                                             "TYPE5"};
                    const int pr = ctx.link_subtypes.pump_row(i);
                    const int ct = (pr >= 0)
                                       ? ctx.link_subtypes.pumps.curve_type[static_cast<size_t>(pr)]
                                       : -1;
                    std::fprintf(f, "%-5s PUMP  ",
                                 (ct >= 1 && ct <= 5) ? kPumpWords[ct - 1] : "IDEAL");
                } else {
                    std::fprintf(f, "%-12s", lt_str(lt));
                }
            }
            WRITE(f, "");
            WRITE(f, "");
        }

        // =====================================================================
        // Cross Section Summary — matches legacy inputrpt.c
        // =====================================================================
        // legacy writes the heading whenever there are links, conduits or not
        if (ctx.n_links() > 0) {
            {
                WRITE(f, "*********************");
                WRITE(f, "Cross Section Summary");
                WRITE(f, "*********************");
                std::fprintf(
                    f,
                    "\n                                        Full     Full     Hyd.     Max.   No. of     Full");
                std::fprintf(
                    f,
                    "\n  Conduit          Shape               Depth     Area     Rad.    Width  Barrels     Flow");
                std::fprintf(
                    f,
                    "\n  ---------------------------------------------------------------------------------------");

                double Qcf_pre = ucf::Qcf[fu];
                for (int i = 0; i < ctx.n_links(); ++i) {
                    auto ui = static_cast<std::size_t>(i);
                    if (ctx.links.type[ui] != LinkType::CONDUIT)
                        continue;

                    int shape = static_cast<int>(ctx.links.xsect_shape[ui]);
                    const char* shape_str =
                        (shape >= 0 && shape <= 26) ? XsectShapeWords[shape] : "CIRCULAR";
                    // legacy names a CUSTOM / IRREGULAR / STREET section by its
                    // curve, transect or street
                    const auto xs = ctx.links.xsect_shape[ui];
                    if ((xs == XsectShape::CUSTOM || xs == XsectShape::IRREGULAR ||
                         xs == XsectShape::STREET_XSECT) &&
                        !ctx.links.pump_curve_name[ui].empty())
                        shape_str = ctx.links.pump_curve_name[ui].c_str();

                    const int cr = ctx.link_subtypes.conduit_row(i);
                    const auto& CD = ctx.link_subtypes.conduits;
                    std::fprintf(f, "\n  %-16s %-16s %8.2f %8.2f %8.2f %8.2f      %3d %8.2f",
                                 ctx.link_names.name_of(i).c_str(), shape_str,
                                 ctx.links.xsect_y_full[ui] * du_opt.length,
                                 ctx.links.xsect_a_full[ui] * du_opt.length * du_opt.length,
                                 ctx.links.xsect_r_full[ui] * du_opt.length,
                                 ctx.links.xsect_w_max[ui] * du_opt.length,
                                 (cr >= 0) ? CD.barrels[static_cast<size_t>(cr)] : 1,
                                 ((cr >= 0) ? CD.q_full[static_cast<size_t>(cr)] : 0.0) * Qcf_pre);
                }
                WRITE(f, "");
                WRITE(f, "");
            }
        }

        // =====================================================================
        // Shape / Transect / Street Summary — legacy inputrpt.c: the normalized
        // geometry tables, five values a row, entries 1..N-1.
        // =====================================================================
        {
            auto tables = [&](const char* kind, const std::string& name,
                              const transect::TransectData& td) {
                std::fprintf(f, "\n\n  %s %s", kind, name.c_str());
                const double* tbl[3] = {td.area_tbl, td.hrad_tbl, td.width_tbl};
                const char* lbl[3] = {"Area:  ", "Hrad:  ", "Width: "};
                for (int t = 0; t < 3; ++t) {
                    std::fprintf(f, "\n  %s", lbl[t]);
                    for (int m = 1; m < transect::N_TRANSECT_TBL; ++m) {
                        if (m % 5 == 1)
                            std::fprintf(f, "\n          ");
                        std::fprintf(f, "%10.4f ", tbl[t][m]);
                    }
                }
            };

            bool any_shape = false;
            for (const auto& t : ctx.tables.tables)
                if (t.type == TableType::CURVE_SHAPE) {
                    any_shape = true;
                    break;
                }
            if (any_shape) {
                WRITE(f, "*************");
                WRITE(f, "Shape Summary");
                WRITE(f, "*************");
                for (const auto& t : ctx.tables.tables) {
                    if (t.type != TableType::CURVE_SHAPE)
                        continue;
                    transect::TransectData td; // unit height, as shape.c builds it
                    if (!t.x.empty())
                        transect::buildCustomTables(td, 1.0, t.x.data(), t.y.data(),
                                                    static_cast<int>(t.x.size()));
                    tables("Shape", t.id, td);
                }
                WRITE(f, "");
                WRITE(f, "");
            }

            const int nt = ctx.transects.count();
            if (nt > 0) {
                WRITE(f, "****************");
                WRITE(f, "Transect Summary");
                WRITE(f, "****************");
                for (int i = 0; i < nt && i < static_cast<int>(ctx.transect_tables.size()); ++i) {
                    const auto& td = ctx.transect_tables[static_cast<std::size_t>(i)];
                    tables("Transect", td.name, td);
                }
                WRITE(f, "");
                WRITE(f, "");
            }

            if (ctx.streets.count() > 0) {
                WRITE(f, "**************");
                WRITE(f, "Street Summary");
                WRITE(f, "**************");
                const int us = (fu >= 3) ? 1 : 0;
                const double ucf_len = ucf::Ucf[ucf::LENGTH][us];
                for (int s = 0; s < ctx.streets.count(); ++s) {
                    const auto su = static_cast<std::size_t>(s);
                    // as PostParseResolver builds it for a STREET cross section
                    street::StreetParams sp;
                    sp.width = ctx.streets.t_crown[su] / ucf_len;
                    sp.curb_height = ctx.streets.h_curb[su] / ucf_len;
                    sp.slope = ctx.streets.sx[su] / 100.0;
                    sp.roughness = ctx.streets.n_road[su];
                    sp.gutter_depression = ctx.streets.gutter_depres[su] / ucf_len;
                    sp.gutter_width = ctx.streets.gutter_width[su] / ucf_len;
                    sp.sides = ctx.streets.sides[su];
                    sp.back_width = ctx.streets.back_width[su] / ucf_len;
                    sp.back_slope = ctx.streets.back_slope[su] / 100.0;
                    sp.back_roughness = ctx.streets.back_n[su];
                    transect::TransectData td;
                    street::buildTransect(sp, td);
                    tables("Street", ctx.streets.names[su], td);
                }
                WRITE(f, "");
                WRITE(f, "");
            }
        }

    } // end rpt_input

    // =====================================================================
    // Analysis Options — matches legacy report_writeOptions()
    // =====================================================================
    WRITE(f, "");
    WRITE(f, "****************");
    WRITE(f, "Analysis Options");
    WRITE(f, "****************");

    std::fprintf(f, "\n  Flow Units ............... %s", FlowUnitWords[fu]);

    // Process Models — legacy report_writeOptions() prints NO when the ignore
    // flag is set OR the object class is empty (report.c:270-298).
    std::fprintf(f, "\n  Process Models:");
    // The object classes are legacy's Nobjects[GAGE/UNITHYD/SNOWMELT/AQUIFER]:
    // a declared object counts whether or not anything uses it.
    std::fprintf(f, "\n    Rainfall/Runoff ........ %s",
                 (ctx.n_gages() > 0 && !opt.ignore_rainfall) ? "YES" : "NO");
    std::fprintf(f, "\n    RDII ................... %s",
                 (ctx.unit_hyds.count() > 0 && !opt.ignore_rdii) ? "YES" : "NO");
    std::fprintf(f, "\n    Snowmelt ............... %s",
                 (ctx.snowpack_names.size() > 0 && !opt.ignore_snow_melt) ? "YES" : "NO");
    std::fprintf(f, "\n    Groundwater ............ %s",
                 (ctx.aquifer_names.size() > 0 && !opt.ignore_groundwater) ? "YES" : "NO");
    std::fprintf(f, "\n    Flow Routing ........... %s",
                 (ctx.n_links() > 0 && !opt.ignore_routing) ? "YES" : "NO");
    if (ctx.n_links() > 0) {
        std::fprintf(f, "\n    Ponding Allowed ........ %s", opt.allow_ponding ? "YES" : "NO");
    }
    std::fprintf(f, "\n    Water Quality .......... %s",
                 (ctx.n_pollutants() > 0 && !opt.ignore_quality) ? "YES" : "NO");

    // E2 — the Domain x Species transport matrix (TransportPolicy), printed
    // only when the project uses a species class legacy does not have (water
    // age, heat, MSX), so a legacy-equivalent report is unchanged.
    if (ctx.options.water_age || ctx.options.heat_transport ||
        (ctx.reactions.configured && ctx.reactions.compiled)) {
        const auto matrix = openswmm::transport::resolve(ctx);
        std::fprintf(f, "\n%s", openswmm::transport::formatReportBlock(matrix).c_str());
    }

    if (ctx.n_subcatches() > 0) {
        int im = static_cast<int>(opt.infiltration);
        if (im < 0 || im > 4)
            im = 0;
        std::fprintf(f, "\n  Infiltration Method ...... %s", InfilModelWords[im]);
        // v6-only ponded-depth integrator, shown only when changed from the default.
        if (opt.runoff_ode_solver == RunoffOdeSolver::EXACT)
            std::fprintf(f, "\n  Runoff ODE Solver ........ EXACT");
    }

    if (ctx.n_links() > 0) {
        int rm = static_cast<int>(opt.routing_model);
        const char* rm_name = (rm == 3)   ? "FV"
                              : (rm == 2) ? "DYNWAVE"
                              : (rm == 1) ? "KINWAVE"
                                          : "STEADY";
        std::fprintf(f, "\n  Flow Routing Method ...... %s", rm_name);

        // TPA pressure closure (issue #156 Phase 4): FV, non-default only.
        if (rm == 3 && opt.fv.pressure_closure == 1) {
            std::fprintf(f, "\n  Pressure Closure ......... TPA");
        }

        // Shown only when a compiled section is in play: under EXACT, or when a
        // POLYGON section compiled under LEGACY. A plain LEGACY run keeps the
        // report header every existing model had, like the other v6-only
        // options below.
        if (opt.xsect_geometry == XsectGeometryMode::EXACT || !ctx.cheb_sections.empty()) {
            const char* xg_name =
                (opt.xsect_geometry == XsectGeometryMode::EXACT) ? "EXACT" : "LEGACY";
            std::fprintf(f, "\n  Cross-Section Geometry ... %s", xg_name);
        }

        // promptperf.md Phase C diagnostic: a compiled ChebSection is shared
        // (memoized) across every link with an identical geometric identity
        // — POLYGON links on the same (curve, scale, open flag), and, under
        // XSECT_GEOMETRY EXACT, built-in shapes on the same (shape, y_full,
        // w_max) — see PostParseResolver.cpp. Recomputed here from the
        // resolved link/section state rather than cached at build time, so
        // it can never drift from what the run actually used.
        if (!ctx.cheb_sections.empty()) {
            int n_compiled = 0;
            for (std::size_t li = 0; li < ctx.links.xsect_cheb_idx.size(); ++li)
                if (ctx.links.xsect_cheb_idx[li] >= 0)
                    ++n_compiled;
            // Slots released by run-time section changes hold no section in use.
            const int n_unique =
                static_cast<int>(ctx.cheb_sections.size() - ctx.cheb_free_slots.size());
            std::fprintf(f, "\n  Compiled Cross-Sections .. %d link%s -> %d unique section%s",
                         n_compiled, (n_compiled == 1 ? "" : "s"), n_unique,
                         (n_unique == 1 ? "" : "s"));
        }

        // Unsteady friction (issue #156): applies to DW and FV alike.
        if ((rm == 2 || rm == 3) && opt.unsteady_friction != 0) {
            std::fprintf(f, "\n  Unsteady Friction ........ VITKOVSKY (k3 = %g)", opt.uf_k3);
        }
    }

    // Legacy prints the surcharge method for DYNWAVE even with no links.
    if (static_cast<int>(opt.routing_model) == 2) { // DYNWAVE
        int sm = opt.surcharge_method;
        const char* sm_name = (sm >= 0 && sm <= 3) ? SurchargeWords[sm] : "EXTRAN";
        std::fprintf(f, "\n  Surcharge Method ......... %s", sm_name);
        // v6-only options, shown only when changed from the default.
        if (opt.node_continuity == NodeContinuity::SEMI_IMPLICIT)
            std::fprintf(f, "\n  Node Continuity .......... SEMI_IMPLICIT");
        if (opt.anderson_accel)
            std::fprintf(f, "\n  Anderson Acceleration .... YES");
    }

    dateToStr(opt.start_date, ds, sizeof(ds));
    timeToStr(opt.start_date, ts, sizeof(ts));
    std::fprintf(f, "\n  Starting Date ............ %s %s", ds, ts);

    dateToStr(opt.end_date, ds, sizeof(ds));
    timeToStr(opt.end_date, ts, sizeof(ts));
    std::fprintf(f, "\n  Ending Date .............. %s %s", ds, ts);

    std::fprintf(f, "\n  Antecedent Dry Days ...... %.1f", opt.dry_days);

    // Legacy formats these through datetime_encodeTime, which wraps at 24 h.
    secsToHMS(static_cast<int>(opt.report_step) % constants::SEC_PER_DAY_INT, buf, sizeof(buf));
    std::fprintf(f, "\n  Report Time Step ......... %s", buf);

    if (ctx.n_subcatches() > 0) {
        secsToHMS(static_cast<int>(opt.wet_step) % constants::SEC_PER_DAY_INT, buf, sizeof(buf));
        std::fprintf(f, "\n  Wet Time Step ............ %s", buf);
        secsToHMS(static_cast<int>(opt.dry_step) % constants::SEC_PER_DAY_INT, buf, sizeof(buf));
        std::fprintf(f, "\n  Dry Time Step ............ %s", buf);
    }

    if (ctx.n_links() > 0) {
        std::fprintf(f, "\n  Routing Time Step ........ %.2f sec", opt.routing_step);

        if (static_cast<int>(opt.routing_model) == 2) { // DYNWAVE
            std::fprintf(f, "\n  Variable Time Step ....... %s",
                         opt.variable_step > 0.0 ? "YES" : "NO");
            // 0 = default; legacy dynwave_validate substitutes 8 before printing.
            std::fprintf(f, "\n  Maximum Trials ........... %d",
                         opt.max_trials > 0 ? opt.max_trials : 8);
            std::fprintf(f, "\n  Number of Threads ........ %d", opt.num_threads);
            std::fprintf(f, "\n  Head Tolerance ........... %f %s",
                         // authored in user units; the default is 0.005 ft
                         opt.head_tol == 0.0 ? 0.005 * du_opt.length : opt.head_tol,
                         du_opt.unit_system == 1 ? "m" : "ft");
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // Scaling affects results even when [REPORT] INPUT is NO. Keep ordinary
    // unscaled reports unchanged, but make configured scaling visible.
    const bool scaled_rain =
        std::any_of(ctx.gages.scale_factor.begin(), ctx.gages.scale_factor.end(),
                    [](double factor) { return factor != 1.0; });
    if (scaled_rain) {
        WRITE(f, "************************");
        WRITE(f, "Rainfall Scaling Factors");
        WRITE(f, "************************");
        WRITE(f, "Configured factors multiply rain gage input.");
        std::fprintf(f, "\n  Rain Gage             Scale Factor");
        std::fprintf(f, "\n  ----------------------------------");
        for (int i = 0; i < ctx.n_gages(); ++i)
            std::fprintf(f, "\n  %-20s %.17g", ctx.gage_names.name_of(i).c_str(),
                         ctx.gages.scale_factor[static_cast<std::size_t>(i)]);
        WRITE(f, "");
        WRITE(f, "");
    }
}

// ---------------------------------------------------------------------------
// write_results — simulation result sections (continuity, stats, summaries)
// ---------------------------------------------------------------------------

void DefaultReportPlugin::write_results(std::FILE* f, const SimulationContext& ctx) {
    const auto& opt = ctx.options;

    int fu = static_cast<int>(opt.flow_units);
    if (fu < 0 || fu > 5)
        fu = 0;

    // Single source of truth for internal→display factors + unit words. The
    // local aliases below preserve the names used throughout this function and
    // mirror legacy statsrpt.c / report.c UCF()-based output exactly.
    const ucf::DisplayUnits du = ucf::DisplayUnits::from(opt);
    const bool si_report = (du.unit_system == 1);
    const double Qcf = du.flow;            // cfs → display flow
    const double land_vcf = du.landvol;    // ft³ → acre-ft | hectare-m
    const double mvol_vcf = du.mvol;       // ft³ → 10^6 gal | 10^6 ltr
    const double depth_vcf = du.raindepth; // ft  → in | mm
    const double len_ucf = du.length;      // ft  → ft | m  (depth/HGL/velocity)
    const double svol_ucf = du.volume;     // ft³ → ft³ | m³ (storage volume)
    const char* len_word = du.length_word; // Feet | Meters
    const double Vcf = mvol_vcf;           // legacy statsrpt.c Vcf: 7.48 | 28.317 per 1e6 ft³
    const char* vol_word = du.mvol_word;   // 10^6 gal | 10^6 ltr
    // legacy report.c continuity factors: UCF(LENGTH) * UCF(LANDAREA) for
    // acre-feet / hectare-m, and MGDperCFS (MLDperCFS) / SECperDAY for the
    // 10^6 gal (ltr) column.
    const int cont_us = si_report ? 1 : 0;
    const double cont_vcf1 = ucf::Ucf[ucf::LENGTH][cont_us] * ucf::Ucf[ucf::LANDAREA][cont_us];
    const double cont_vcf2 = (si_report ? ucf::Qcf[5] : ucf::Qcf[2]) / constants::SEC_PER_DAY;
    const double cont_mass = ucf::Ucf[ucf::MASS][cont_us]; // mg -> lb | kg
    const char* load_word = si_report ? "kg" : "lbs";
    // A count pollutant's loads print as LOG10 under "LogN" (legacy statsrpt.c).
    const auto isCount = [&ctx](int p) {
        return p >= 0 && static_cast<std::size_t>(p) < ctx.pollutants.units.size() &&
               ctx.pollutants.units[static_cast<std::size_t>(p)] == MassUnits::COUNTS_PER_L;
    };
    const char* depth_word = du.depth_word; // in | mm (rainfall/runoff depth)

    bool has_rdii = !ctx.rdii_assigns.node_idx.empty();
    bool has_gw = false;
    for (int j = 0; j < ctx.n_subcatches(); ++j) {
        if (ctx.subcatches.gw_aquifer[static_cast<std::size_t>(j)] >= 0) {
            has_gw = true;
            break;
        }
    }

    // =====================================================================
    // RDII Continuity — matches legacy report_writeRdiiError()
    // =====================================================================
    // legacy writes it from rdii_closeRdii, which never runs under
    // IGNORE_RAINFALL (swmm5.c:735 skips rain_open) or IGNORE_RDII
    // USE RDII bypasses the generator and has no generation statistics.
    if (has_rdii && opt.rpt_continuity && !opt.ignore_rainfall && !opt.ignore_rdii &&
        ctx.files.rdii_mode != FileMode::USE) {
        const auto& mb = ctx.mass_balance;
        double sewer_rain = mb.rdii_rainfall;
        double rdii_prod = mb.rdii_produced;
        double ratio = (sewer_rain > 0.0) ? rdii_prod / sewer_rain : 0.0;
        double ucf1 = cont_vcf1;
        double ucf2 = cont_vcf2;

        std::fprintf(f, "\n  **********************           Volume        Volume");
        std::fprintf(f, si_report ? "\n  Rainfall Dependent I/I        hectare-m      10^6 ltr"
                                  : "\n  Rainfall Dependent I/I        acre-feet      10^6 gal");
        std::fprintf(f, "\n  **********************        ---------     ---------");
        std::fprintf(f, "\n  Sewershed Rainfall ......%14.3f%14.3f", sewer_rain * ucf1,
                     sewer_rain * ucf2);
        std::fprintf(f, "\n  RDII Produced ...........%14.3f%14.3f", rdii_prod * ucf1,
                     rdii_prod * ucf2);
        std::fprintf(f, "\n  RDII Ratio ..............%14.3f", ratio);

        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Runoff Quantity Continuity — matches legacy report_writeRunoffError()
    // =====================================================================
    // legacy massbal_report: only with subcatchments of some area; printed
    // under CONTINUITY or when the error exceeds MAX_RUNOFF_BALANCE_ERR (10).
    {
        const auto& mb = ctx.mass_balance;
        double total_area_ft2 = 0.0;
        for (int i = 0; i < ctx.n_subcatches(); ++i)
            total_area_ft2 += ctx.subcatches.area[static_cast<std::size_t>(i)] * landAreaToFt2(fu);
        const double runoff_err_pct = mb.runoff_error() * 100.0;
        if (ctx.n_subcatches() > 0 && total_area_ft2 > 0.0 &&
            (opt.rpt_continuity || runoff_err_pct > 10.0)) {
            std::fprintf(f, "\n  **************************        Volume         Depth");
            std::fprintf(f, si_report
                                ? "\n  Runoff Quantity Continuity     hectare-m            mm"
                                : "\n  Runoff Quantity Continuity     acre-feet        inches");
            std::fprintf(f, "\n  **************************     ---------       -------");

            auto row = [&](const char* label, double vol_ft3) {
                double af = vol_ft3 * cont_vcf1;
                double depth_in = vol_ft3 / total_area_ft2 * depth_vcf;
                std::fprintf(f, "\n  %s%14.3f%14.3f", label, af, depth_in);
            };
            const bool has_snow = ctx.snowpack_names.size() > 0;

            if (mb.runoff_init_store > 0.0)
                row("Initial LID Storage ......", mb.runoff_init_store);
            if (has_snow)
                row("Initial Snow Cover .......", mb.runoff_init_snow);
            row("Total Precipitation ......", mb.runoff_rainfall);
            if (mb.runoff_runon > 0.0)
                row("Outfall Runon ............", mb.runoff_runon);
            row("Evaporation Loss .........", mb.runoff_evap);
            row("Infiltration Loss ........", mb.runoff_infil);
            row("Surface Runoff ...........", mb.runoff_runoff);
            if (mb.runoff_lid_drain > 0.0)
                row("LID Drainage .............", mb.runoff_lid_drain);
            if (has_snow) {
                row("Snow Removed .............", mb.runoff_snowremov);
                row("Final Snow Cover .........", mb.runoff_final_snow);
            }
            row("Final Storage ............", mb.runoff_final_store);

            std::fprintf(f, "\n  Continuity Error (%%) .....%14.3f", runoff_err_pct);
            WRITE(f, "");
            WRITE(f, "");
        }
    }

    // =====================================================================
    // Runoff Quality Continuity — matches legacy report_writeLoadingError():
    // up to five pollutants per block, side by side. Totals are user mass;
    // COUNT pollutants print LOG10 (legacy LOG10 macro: non-positive values
    // pass through). Error: |in - out| < 0.001 -> 0 (TINY), else relative
    // to the larger side's convention (massbal_getLoadingError).
    // =====================================================================
    // Multispecies Phase 2: reaction species that build up, wash off or rain
    // in follow the pollutants as extra columns, from their own ledgers.
    const auto& ms_rq = ctx.reactions.surface;
    const int nm_rq = (ms_rq.active() && !opt.ignore_quality) ? ms_rq.n_species : 0;
    if (ctx.n_subcatches() > 0 && (ctx.n_pollutants() > 0 || nm_rq > 0) && !opt.ignore_quality) {
        const int np = ctx.n_pollutants();
        const int ncol = np + nm_rq;
        const auto& mb = ctx.mass_balance;
        auto at = [](const std::vector<double>& v, int p) {
            return (static_cast<std::size_t>(p) < v.size()) ? v[static_cast<std::size_t>(p)] : 0.0;
        };
        auto logn = [](double x) { return x > 0.0 ? std::log10(x) : x; };
        std::vector<std::array<double, 9>> vals(static_cast<std::size_t>(ncol));
        std::vector<std::string> col_name(static_cast<std::size_t>(ncol));
        std::vector<bool> col_counts(static_cast<std::size_t>(ncol), false),
            col_mass(static_cast<std::size_t>(ncol), false);
        double max_err = 0.0;
        for (int p = 0; p < np; ++p) {
            const double in_ = at(mb.qual_init_buildup, p) + at(mb.qual_surface_buildup, p) +
                               at(mb.qual_wet_deposition, p);
            const double out_ = at(mb.qual_sweeping, p) + at(mb.qual_infil_loss, p) +
                                at(mb.qual_bmp_removal, p) + at(mb.qual_runoff_load, p) +
                                at(mb.qual_final_buildup, p);
            double err = 0.0;
            if (std::fabs(in_ - out_) < 0.001)
                err = 0.0;
            else if (in_ > 0.0)
                err = 100.0 * (1.0 - out_ / in_);
            else if (out_ > 0.0)
                err = 100.0 * (in_ / out_ - 1.0);
            max_err = std::max(max_err, err);
            auto& v = vals[static_cast<std::size_t>(p)];
            v = {at(mb.qual_init_buildup, p),
                 at(mb.qual_surface_buildup, p),
                 at(mb.qual_wet_deposition, p),
                 at(mb.qual_sweeping, p),
                 at(mb.qual_infil_loss, p),
                 at(mb.qual_bmp_removal, p),
                 at(mb.qual_runoff_load, p),
                 at(mb.qual_final_buildup, p),
                 err};
            const bool counts =
                static_cast<std::size_t>(p) < ctx.pollutants.units.size() &&
                ctx.pollutants.units[static_cast<std::size_t>(p)] == MassUnits::COUNTS_PER_L;
            if (counts)
                for (int k = 0; k < 8; ++k)
                    v[static_cast<std::size_t>(k)] = logn(v[static_cast<std::size_t>(k)]);
            col_name[static_cast<std::size_t>(p)] = ctx.pollutant_names.name_of(p);
            col_counts[static_cast<std::size_t>(p)] = counts;
        }
        for (int m = 0; m < nm_rq; ++m) {
            const auto um = static_cast<std::size_t>(m);
            const double final_bu = msxsurf::remainingBuildup(ctx, m);
            const double in_ = at(ms_rq.led_init_buildup, m) + at(ms_rq.led_buildup, m) +
                               at(ms_rq.led_wet_deposition, m) + at(ms_rq.led_reaction_clamped, m);
            const double out_ = at(ms_rq.led_sweeping, m) + at(ms_rq.led_infil_loss, m) +
                                at(ms_rq.led_bmp_removal, m) + at(ms_rq.led_runoff_load, m) +
                                final_bu + at(ms_rq.led_reacted, m);
            double err = 0.0;
            if (std::fabs(in_ - out_) < 0.001)
                err = 0.0;
            else if (in_ > 0.0)
                err = 100.0 * (1.0 - out_ / in_);
            else if (out_ > 0.0)
                err = 100.0 * (in_ / out_ - 1.0);
            max_err = std::max(max_err, err);
            vals[static_cast<std::size_t>(np) + um] = {at(ms_rq.led_init_buildup, m),
                                                       at(ms_rq.led_buildup, m),
                                                       at(ms_rq.led_wet_deposition, m),
                                                       at(ms_rq.led_sweeping, m),
                                                       at(ms_rq.led_infil_loss, m),
                                                       at(ms_rq.led_bmp_removal, m),
                                                       at(ms_rq.led_runoff_load, m),
                                                       final_bu,
                                                       err};
            col_name[static_cast<std::size_t>(np) + um] = ctx.reactions.species_name[um];
            col_mass[static_cast<std::size_t>(np) + um] =
                ms_rq.mcf[um] == 1.0; // no mass conversion (D-A27)
        }
        if (opt.rpt_continuity || max_err > 10.0) {
            static const char* labels[9] = {
                "Initial Buildup ..........", "Surface Buildup ..........",
                "Wet Deposition ...........", "Sweeping Removal .........",
                "Infiltration Loss ........", "BMP Removal ..............",
                "Surface Runoff ...........", "Remaining Buildup ........",
                "Continuity Error (%) ....."};
            for (int p1 = 0; p1 < ncol; p1 += 5) {
                const int p2 = std::min(p1 + 5, ncol);
                std::fprintf(f, "\n  **************************");
                for (int p = p1; p < p2; ++p)
                    std::fprintf(f, "%14s", col_name[static_cast<std::size_t>(p)].c_str());
                std::fprintf(f, "\n  Runoff Quality Continuity ");
                for (int p = p1; p < p2; ++p) {
                    const auto up = static_cast<std::size_t>(p);
                    std::fprintf(f, "%14s",
                                 col_counts[up] ? "LogN" : (col_mass[up] ? "mass" : load_word));
                }
                std::fprintf(f, "\n  **************************");
                for (int p = p1; p < p2; ++p)
                    std::fprintf(f, "    ----------");
                for (int k = 0; k < 9; ++k) {
                    if (k == 8 && (ctx.reactions.has_subcatch_reactions() ||
                                   !ctx.reactions.buildup_laws.empty() ||
                                   !ctx.reactions.lid_controls.empty())) {
                        for (int row = 0; row < 2; ++row) {
                            std::fprintf(f, "\n  %s",
                                         row == 0 ? (ctx.reactions.buildup_laws.empty() &&
                                                             ctx.reactions.lid_controls.empty()
                                                         ? "Wet Pool Mass Reacted ...."
                                                         : "Surface Mass Reacted .....")
                                                  : "Clamped to Zero (added) ..");
                            for (int p = p1; p < p2; ++p)
                                std::fprintf(f, "%14.3f",
                                             p < np ? 0.0
                                                    : at(row == 0 ? ms_rq.led_reacted
                                                                  : ms_rq.led_reaction_clamped,
                                                         p - np));
                        }
                    }
                    std::fprintf(f, "\n  %s", labels[k]);
                    for (int p = p1; p < p2; ++p)
                        std::fprintf(
                            f, "%14.3f",
                            vals[static_cast<std::size_t>(p)][static_cast<std::size_t>(k)]);
                }
                WRITE(f, "");
                WRITE(f, "");
            }
        }
    }

    if (opt.rpt_continuity && !ctx.reactions.booster_mass.empty()) {
        std::fprintf(f, "\n  Reaction Booster Injection (declared species mass units)\n");
        for (int species = 0; species < ctx.reactions.n_species(); ++species)
            std::fprintf(f, "  %-24s %.10g %s\n", ctx.reactions.species_name[species].c_str(),
                         ctx.reactions.booster_mass[species] * ucf::FT3_TO_L,
                         ctx.reactions.species_units[species].c_str());
        std::fprintf(f, "\n");
    }

    // =====================================================================
    // Groundwater Continuity — matches legacy report_writeGwaterError()
    // =====================================================================
    if (has_gw && opt.rpt_continuity && !opt.ignore_groundwater) {
        const auto& mb = ctx.mass_balance;

        // Compute total GW area (ft²) for depth conversion
        double gw_area_ft2 = 0.0;
        for (int i = 0; i < ctx.n_subcatches(); ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ctx.subcatches.gw_aquifer[ui] >= 0)
                gw_area_ft2 += ctx.subcatches.area[ui] * landAreaToFt2(fu);
        }
        if (gw_area_ft2 <= 0.0)
            gw_area_ft2 = 1.0;

        // Volume conversion: ft³ → acre-ft (multiply by UCF(LANDAREA) for US)
        // Legacy: totals->x * UCF(LENGTH) * UCF(LANDAREA) — for US = x * 1.0 * 2.2957e-5
        double ucf_vol = cont_vcf1; // ft³ → acre-ft (US) | hectare-m (SI)
        // Depth conversion: ft³ / gwArea → ft → inches (US) | mm (SI)
        double ucf_dep = depth_vcf;

        std::fprintf(f, "\n  **************************        Volume         Depth");
        std::fprintf(f, si_report ? "\n  Groundwater Continuity         hectare-m            mm"
                                  : "\n  Groundwater Continuity         acre-feet        inches");
        std::fprintf(f, "\n  **************************     ---------       -------");

        auto gwRow = [&](const char* label, double vol_ft3) {
            std::fprintf(f, "\n  %s%14.3f%14.3f", label, vol_ft3 * ucf_vol,
                         vol_ft3 / gw_area_ft2 * ucf_dep);
        };

        gwRow("Initial Storage ..........", mb.gw_init_storage);
        gwRow("Infiltration .............", mb.gw_infil);
        // U3 (track I-b): the 2D surface's share of that infiltration, named
        // so a user can see the cross-domain transfer. Printed only when a
        // deck actually routes it (INFIL_DESTINATION SUBCATCH_AQUIFER); it
        // is INSIDE the Infiltration row above, not a second inflow.
        if (mb.gw_infil_2d_recharge != 0.0)
            gwRow("  of which from 2D .......", mb.gw_infil_2d_recharge);
        gwRow("Upper Zone ET ............", mb.gw_upper_evap);
        gwRow("Lower Zone ET ............", mb.gw_lower_evap);
        gwRow("Deep Percolation .........", mb.gw_lower_perc);
        gwRow("Groundwater Flow .........", mb.gw_lateral_flow);
        gwRow("Final Storage ............", mb.gw_final_storage);

        // Continuity error
        double totalIn = mb.gw_infil + mb.gw_init_storage;
        double totalOut = mb.gw_upper_evap + mb.gw_lower_evap + mb.gw_lower_perc +
                          mb.gw_lateral_flow + mb.gw_final_storage;
        // No absolute cut-off: EPA SWMM 5.2.4 printed an imbalance under 1 ft3 as zero
        // whatever the totals (#284).
        double pctError = 0.0;
        if (totalIn > 0.0)
            pctError = 100.0 * (1.0 - totalOut / totalIn);
        else if (totalOut > 0.0)
            pctError = 100.0 * (totalIn / totalOut - 1.0);

        std::fprintf(f, "\n  Continuity Error (%%) .....%14.3f", pctError);

        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Flow Routing Continuity — matches legacy report_writeFlowError()
    // (report.c:288: suppressed when routing is ignored).
    // =====================================================================
    // legacy massbal_report: nodes present and routing on; printed under
    // CONTINUITY or when the error exceeds MAX_FLOW_BALANCE_ERR (10).
    if (ctx.n_nodes() > 0 && !opt.ignore_routing &&
        (opt.rpt_continuity || ctx.mass_balance.routing_error() * 100.0 > 10.0)) {
        const auto& mb = ctx.mass_balance;
        std::fprintf(f, "\n  **************************        Volume        Volume");
        std::fprintf(f, si_report ? "\n  Flow Routing Continuity        hectare-m      10^6 ltr"
                                  : "\n  Flow Routing Continuity        acre-feet      10^6 gal");
        std::fprintf(f, "\n  **************************     ---------     ---------");

        double ucf1 = cont_vcf1;
        double ucf2 = cont_vcf2;

        auto row = [&](const char* label, double vol_ft3) {
            std::fprintf(f, "\n  %s%14.3f%14.3f", label, vol_ft3 * ucf1, vol_ft3 * ucf2);
        };

        // The printed terms are legacy's half-step totals (routing_report).
        const auto& rr = mb.routing_report;
        row("Dry Weather Inflow .......", rr[0]);
        row("Wet Weather Inflow .......", rr[1]);
        row("Groundwater Inflow .......", rr[2]);
        // G-X4: a gaining reach — the two-zone aquifer feeding a conduit that
        // runs below the water table. Printed only when non-zero, so every
        // deck without the signed conduit exchange keeps its report
        // line-for-line.
        if (rr[3] != 0.0)
            row("Conduit GW Inflow ........", rr[3]);
        row("RDII Inflow ..............", rr[4]);
        row("External Inflow ..........", rr[5]);
        row("External Outflow .........", rr[8]);
        row("Flooding Loss ............", rr[6]);
        // C2: the 1D→2D coupling spill, split out of Flooding Loss. Printed
        // only when non-zero so an uncoupled model's report is unchanged
        // line-for-line. (COUPLING_IN_FLOODING YES puts it back in the row
        // above and leaves this one at zero, hence hidden.)
        if (rr[7] != 0.0)
            row("2D Coupling Outflow ......", rr[7]);
        row("Evaporation Loss .........", rr[9]);
        row("Exfiltration Loss ........", rr[10]);
        row("Initial Stored Volume ....", mb.routing_init_storage);
        row("Final Stored Volume ......", mb.routing_final_storage);

        // FV only (slot_volume stays 0.0 under DW): the share of Final
        // Stored Volume standing in the Preissmann slot. Informational —
        // already inside Final Stored Volume, never added again.
        {
            double slot_ft3 = 0.0;
            for (double sv : ctx.links.slot_volume)
                slot_ft3 += sv;
            if (slot_ft3 > 0.0)
                row("Final Slot Storage .......", slot_ft3);
        }

        // legacy massbal_getFlowError (MassBalance::routing_report_error).
        std::fprintf(f, "\n  Continuity Error (%%) .....%14.3f", 100.0 * mb.routing_report_error());
    }

    // =====================================================================
    // 2D Surface Routing Continuity — system mass balance for the optional
    // 2D overland-flow domain. Volumes are SI (m³), a separate balance from
    // the 1D routing block above (coupling terms are signed oppositely).
    // =====================================================================
    if (opt.rpt_continuity && ctx.mass_balance_2d.active) {
        const auto& mb2 = ctx.mass_balance_2d;

        WRITE(f, "");
        WRITE(f, "");
        std::fprintf(f, "\n  **************************        Volume        Volume");
        std::fprintf(f, "\n  2D Surface Routing Continuity  cubic meters      10^6 ltr");
        std::fprintf(f, "\n  **************************     ---------     ---------");

        auto row2 = [&](const char* label, double vol_m3) {
            std::fprintf(f, "\n  %s%14.3f%14.3f", label, vol_m3, vol_m3 * 1.0e-3);
        };

        row2("Initial Stored Volume ....", mb2.init_storage);
        row2("Rainfall Inflow ..........", mb2.rainfall_in);
        row2("1D -> 2D Spill Inflow ....", mb2.coupling_1d_to_2d_in);
        row2("Outfall Inflow ...........", mb2.outfall_in);
        row2("Boundary Inflow ..........", mb2.boundary_in);
        if (mb2.external_in != 0.0)
            row2("Runtime Source Inflow ....", mb2.external_in);
        if (mb2.external_out != 0.0)
            row2("Runtime Source Outflow ...", mb2.external_out);
        row2("2D -> 1D Drain Outflow ...", mb2.coupling_2d_to_1d_out);
        row2("Outfall Withdrawal .......", mb2.outfall_out);
        row2("Boundary Outflow .........", mb2.boundary_out);
        row2("Evaporation Loss .........", mb2.evap_out);
        row2("Infiltration Loss ........", mb2.infil_out);
        // G1-c item 1: the SUBCATCH_AQUIFER share — delivered to the legacy
        // aquifer (the same number the Groundwater Continuity block prints as
        // "of which from 2D", in ft³) and the tail still in flight at the end.
        if (mb2.infil_to_aquifer > 0.0 || mb2.infil_aquifer_pending > 0.0) {
            row2("  to Aquifer (delivered) .", mb2.infil_to_aquifer);
            row2("  to Aquifer (in flight) .", mb2.infil_aquifer_pending);
        }
        row2("Final Stored Volume ......", mb2.final_storage);

        std::fprintf(f, "\n  Continuity Error (%%) .....%14.3f", mb2.error() * 100.0);

#ifdef OPENSWMM_HAS_2D
        // The mesh's species continuity, printed for a model whose reaction
        // species ride the mesh: the ledger swmm_2d_get_species_ledger reads
        // (m³ × concentration), then the attached inventories.
        if (const auto* router = ctx.twod_io.surface_router;
            router && (router->state().transport.n_msx > 0 ||
                       !router->state().transport.attached_species.empty()))
            writeMeshSpeciesTables(f, ctx, *router, cont_mass, load_word);

        // G-O: the two-zone [2D_AQUIFER] ledger, the same terms the .h5
        // /groundwater_2d group and groundwater_ledger series carry. Recharge
        // and capillary rise are internal (unsaturated <-> saturated zone of
        // the same cell) and are listed for information, not in the balance.
        if (ctx.twod_io.aquifer_state && ctx.twod_io.aquifer_state->active) {
            const auto& g = *ctx.twod_io.aquifer_state;
            WRITE(f, "");
            WRITE(f, "");
            std::fprintf(f, "\n  **************************        Volume        Volume");
            std::fprintf(f, "\n  2D Aquifer Continuity          cubic meters      10^6 ltr");
            std::fprintf(f, "\n  **************************     ---------     ---------");
            row2("Initial Stored Volume ....", g.led_init_storage);
            row2("Infiltration Inflow ......", g.led_infil_in);
            row2("Conduit Seepage Inflow ...", g.led_link); // G-X3
            if (g.led_source_in != 0.0)
                row2("Named Source Injection ...", g.led_source_in);
            if (g.led_source_out != 0.0)
                row2("Named Source Extraction ..", g.led_source_out);
            row2("Lateral Net Inflow .......", g.led_lateral);
            if (g.led_boundary_in != 0 || g.led_boundary_out != 0) {
                row2("  (Edge gross inflow) ....", g.led_boundary_in);
                row2("  (Edge gross outflow) ...", g.led_boundary_out);
            }
            row2("Deep Percolation .........", g.led_deep);
            row2("Node Exchange Outflow ....", g.led_node);
            row2("Subsurface ET ............", g.led_et);
            row2("Saturation Excess Return .", g.led_dunne);
            row2("Final Stored Volume ......", g.liveStorage());
            row2("  (Recharge, internal) ...", g.led_recharge);
            row2("  (Capillary Rise, int.) .", g.led_caprise);
            const double denom = g.led_init_storage + g.led_infil_in + g.led_link +
                                 g.led_source_in + // G-X3
                                 std::max(0.0, g.led_lateral);
            std::fprintf(f, "\n  Continuity Error (%%) .....%14.3f",
                         (denom > 0.0) ? g.continuityResidual() / denom * 100.0 : 0.0);
        }

        // T7.5: the aquifer's SPECIES continuity, one block per transported
        // row — the quality twin of the water block above, and the only
        // place a modeller sees where a plume went. Printed only when the
        // kernel actually carried a tuple, so a water-only aquifer deck's
        // report is unchanged line-for-line.
        if (ctx.twod_io.aquifer_transport != nullptr && ctx.twod_io.aquifer_transport->active()) {
            const auto& t = *ctx.twod_io.aquifer_transport;
            for (int sp = 0; sp < t.n_species; ++sp) {
                const auto u = static_cast<std::size_t>(sp);
                const std::string& nm =
                    (u < t.row_names.size()) ? t.row_names[u] : std::string("?");
                WRITE(f, "");
                WRITE(f, "");
                std::fprintf(f, "\n  **************************%14s", nm.c_str());
                std::fprintf(f, "\n  2D Aquifer Quality Continuity%11s", "mass");
                std::fprintf(f, "\n  **************************    ----------");
                auto qrow = [&](const char* label, double v) {
                    std::fprintf(f, "\n  %s%14.4f", label, v);
                };
                qrow("Initial Stored Mass ......", t.init_mass[u]);
                qrow("Infiltration Inflow ......", t.gained_infil[u]);
                if (t.gained_node[u] != 0.0)
                    qrow("Node Exchange Inflow .....", t.gained_node[u]);
                if (t.gained_link[u] != 0.0)
                    qrow("Conduit Seepage Inflow ...", t.gained_link[u]);
                if (t.gained_source[u] != 0.0)
                    qrow("Named Source Injection ...", t.gained_source[u]);
                if (t.lost_source[u] != 0.0)
                    qrow("Named Source Extraction ..", t.lost_source[u]);
                qrow("Lateral Net Inflow .......", t.net_lateral[u]);
                if (t.boundary_in[u] != 0 || t.boundary_out[u] != 0 || t.boundary_flux_in[u] != 0 ||
                    t.boundary_flux_out[u] != 0) {
                    qrow("  (Edge advective in) ....", t.boundary_in[u]);
                    qrow("  (Edge advective out) ...", t.boundary_out[u]);
                    qrow("  (Edge imposed in) ......", t.boundary_flux_in[u]);
                    qrow("  (Edge imposed out) .....", t.boundary_flux_out[u]);
                }
                if (!t.generated_age.empty() && t.generated_age[u] != 0)
                    qrow("Age Generated ............", t.generated_age[u]);
                qrow("Deep Percolation .........", t.lost_deep[u]);
                qrow("Node Exchange Outflow ....", t.lost_node[u]);
                if (t.lost_link[u] != 0.0)
                    qrow("Conduit Seepage Outflow ..", t.lost_link[u]);
                qrow("Saturation Excess Return .", t.lost_dunne[u]);
                qrow("Evapotranspiration .......", t.lost_et[u]);
                if (t.lost_reaction[u] != 0.0)
                    qrow("Reacted / Decayed ........", t.lost_reaction[u]);
                qrow("Final Stored Mass ........", t.ledgeredStorage(sp));
                // The denominator is the scale the residual is judged
                // against: what the aquifer started with plus every route
                // mass can arrive by.
                //
                // T7.4 (2026-09-21): the sum lives on the state, beside the
                // residual it scales, so a new channel cannot be added to one
                // and forgotten in the other — which is exactly what happened
                // when T7.4 added the node and link seams and this block's
                // own copy kept dividing by three terms.
                //
                // T7.4b (2026-09-21): when the scale is zero there is no
                // percentage to print. This used to print 0.000, which claims
                // a perfect balance where the truth is that the question is
                // unanswerable — and with the denominator now naming every
                // route, a zero scale beside a NON-zero residual is precisely
                // the signature of a route nobody has booked yet. Printing
                // 0 % there would hide the next instance of the bug this
                // denominator was fixed for, so it prints `n/a` instead.
                const double denom = t.continuityDenominator(sp);
                if (denom > 0.0)
                    std::fprintf(f, "\n  Continuity Error (%%) .....%14.3f",
                                 t.residual(sp) / denom * 100.0);
                else
                    std::fprintf(f, "\n  Continuity Error (%%) .....%14s", "n/a");
            }
        }

#endif

        // 2D Solver Statistics — cumulative marcher throughput. Printed only
        // when populated (>=0).
        if (mb2.solver_nsteps >= 0) {
            WRITE(f, "");
            WRITE(f, "");
            std::fprintf(f, "\n  *************************");
            std::fprintf(f, "\n  2D Solver Statistics");
            std::fprintf(f, "\n  *************************");
            auto srow = [&](const char* label, long v) {
                std::fprintf(f, "\n  %s%14ld", label, v);
            };
            srow("Internal Steps ...........", mb2.solver_nsteps);
            srow("Face-Kernel Evals ........", mb2.solver_nrhs);
            std::fprintf(f, "\n  Avg Internal Step (s) ....%14.4f", mb2.solver_avg_h);
            std::fprintf(f, "\n  Last Internal Step (s) ...%14.4f", mb2.solver_last_h);

            // Marcher-only telemetry (EXPLICIT integrator): active-fraction
            // spread over rebuild samples + LTS tier-occupancy shares.
            if (mb2.solver_active_mean >= 0.0) {
                std::fprintf(f, "\n  Active Cells min/mean/max %8.1f /%5.1f /%5.1f  (%%)",
                             100.0 * mb2.solver_active_min, 100.0 * mb2.solver_active_mean,
                             100.0 * mb2.solver_active_max);
            }
            if (mb2.solver_n_tiers > 0) {
                long total = 0;
                for (int k = 0; k < mb2.solver_n_tiers; ++k)
                    total += mb2.solver_tier_cells[k];
                if (total > 0) {
                    for (int k = 0; k < mb2.solver_n_tiers; ++k)
                        std::fprintf(f, "\n  LTS Tier %d Occupancy (%%) .%14.1f", k,
                                     100.0 * static_cast<double>(mb2.solver_tier_cells[k]) /
                                         static_cast<double>(total));
                }
            }
            // AMR DYNAMIC: how the run mesh moved (populated only for a dynamic run).
            if (mb2.amr_adapts >= 0) {
                srow("AMR Adapts ...............", mb2.amr_adapts);
                srow("AMR Families Joined ......", mb2.amr_families_joined);
                srow("AMR Leaves Split .........", mb2.amr_families_split);
                srow("AMR Marks Refused ........", mb2.amr_refused);
                std::fprintf(f, "\n  AMR Run Cells min/max ....%7d /%6d", mb2.amr_cells_min,
                             mb2.amr_cells_max);
            }
        }

#ifdef OPENSWMM_HAS_2D
        if (const auto* router = ctx.twod_io.surface_router) {
            const auto& gw = router->subsurface();
            if (const auto* clock = gw.clockState()) {
                std::set<int> rungs;
                for (int i : clock->cells)
                    rungs.insert(gw.clockRung(i));
                std::fprintf(f, "\n\n  2D Aquifer Clock (INDEPENDENT)\n  Occupied rungs:");
                for (int k : rungs)
                    std::fprintf(f, " %d", k);
                std::fprintf(
                    f,
                    "\n  Closure           Firings     Subcycled    Mean step (s)    Max step (s)");
                const char* names[] = {"CLOSED_FORM", "ENSLAVED", "SIGMA"};
                for (int k = 0; k < 3; ++k)
                    std::fprintf(f, "\n  %-12s %12llu %12llu %16.6g %15.6g", names[k],
                                 static_cast<unsigned long long>(clock->firings[k]),
                                 static_cast<unsigned long long>(clock->subcycles[k]),
                                 clock->firings[k] ? clock->elapsed[k] / clock->firings[k] : 0.,
                                 clock->maximum[k]);
                std::fprintf(f,
                             "\n  Stability / rung period (<1, <2, <4, <8, <16, >=16, unbounded):");
                for (auto count : clock->stability_to_period)
                    std::fprintf(f, " %llu", static_cast<unsigned long long>(count));
                const auto total = clock->firings[0] + clock->firings[1] + clock->firings[2];
                const auto early =
                    clock->budget_firings[0] + clock->budget_firings[1] + clock->budget_firings[2];
                std::fprintf(f, "\n  Budget-triggered firings (%%)  %.6g\n",
                             total ? 100. * early / total : 0.);
                for (int k = 0; k < 3; ++k) {
                    std::fprintf(f, "  %s max budget exceedance in/out (m3): %.9g %.9g; bins:",
                                 names[k], clock->excess_in[k], clock->excess_out[k]);
                    std::fprintf(f, " max return depth (m): %.9g;", clock->max_return_depth[k]);
                    for (auto count : clock->budget_exceedance[k])
                        std::fprintf(f, " %llu", static_cast<unsigned long long>(count));
                    std::fprintf(f, "\n");
                }
            }
        }
#endif
        // 1D <-> 2D Exchange Reconciliation — the coupled-loop ledger books
        // spill as Flooding Loss and drain as external inflow, so the plain
        // flow-routing continuity above double-counts exchanged water as both
        // a loss and a new inflow. Recompute it here with the exchange treated
        // as an internal transfer between the two domains (report-only; the
        // underlying ledgers are untouched).
        if (mb2.coupling_1d_to_2d_in > 0.0 || mb2.coupling_2d_to_1d_out > 0.0) {
            const auto& mb1 = ctx.mass_balance;
            // 2D ledger volumes are SI m³; the 1D balance is internal ft³
            // regardless of flow units (legacy parity; land_vcf/mvol_vcf
            // convert ft³ → report units), so convert the exchange to ft³.
            const double m3_to_1d = 1.0 / ucf::FT3_TO_M3_EXACT;
            const double spill_1d = mb2.coupling_1d_to_2d_in * m3_to_1d;
            const double drain_1d = mb2.coupling_2d_to_1d_out * m3_to_1d;

            WRITE(f, "");
            WRITE(f, "");
            std::fprintf(f, "\n  **************************        Volume        Volume");
            std::fprintf(f, si_report
                                ? "\n  1D <-> 2D Exchange Reconcil.   hectare-m      10^6 ltr"
                                : "\n  1D <-> 2D Exchange Reconcil.   acre-feet      10^6 gal");
            std::fprintf(f, "\n  **************************     ---------     ---------");
            auto rowx = [&](const char* label, double vol_1d) {
                std::fprintf(f, "\n  %s%14.3f%14.3f", label, vol_1d * land_vcf, vol_1d * mvol_vcf);
            };
            rowx("1D -> 2D Spill ...........", spill_1d);
            rowx("2D -> 1D Drain ...........", drain_1d);
            rowx("Net 1D -> 2D .............", spill_1d - drain_1d);

            // A combined-system continuity calculation must include both
            // domains' inventories. Removing exchange terms from the 1D
            // ledger alone does not produce a combined-system error.
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Quality Routing Continuity — matches legacy report_writeQualError():
    // five pollutants per block. Raw totals are concentration x ft3; the
    // error is taken on them (massbal_getQualError) before conversion:
    // x LperFT3 x UCF(MASS) (/1000 for ug), or LOG10(LperFT3 x) for counts.
    // =====================================================================
    if (ctx.n_nodes() > 0 && !opt.ignore_routing && ctx.n_pollutants() > 0 && !opt.ignore_quality) {
        const int np = ctx.n_pollutants();
        const auto& mb = ctx.mass_balance;
        auto at = [](const std::vector<double>& v, int p) {
            return (static_cast<std::size_t>(p) < v.size()) ? v[static_cast<std::size_t>(p)] : 0.0;
        };
        std::vector<std::array<double, 12>> vals(static_cast<std::size_t>(np));
        double max_err = 0.0;
        for (int p = 0; p < np; ++p) {
            // The time-integrated terms as legacy integrates them (qual_routing_report),
            // then the initial and final stored mass.
            std::array<double, 11> raw{};
            const auto up = static_cast<std::size_t>(p);
            for (std::size_t k = 0; k < SimulationContext::MassBalance::kQualReportTerms; ++k)
                raw[k] = mb.qualReportTerm(up, k);
            raw[9] = at(mb.qual_routing_init, p);
            raw[10] = at(mb.qual_routing_final, p);
            const double in_ = raw[0] + raw[1] + raw[2] + raw[3] + raw[4] + raw[9];
            const double out_ = raw[6] + raw[5] + raw[8] + raw[7] + raw[10];
            double err = 0.0;
            if (std::fabs(in_ - out_) < 0.001)
                err = 0.0;
            else if (in_ > 0.0)
                err = 100.0 * (1.0 - out_ / in_);
            else if (out_ > 0.0)
                err = 100.0 * (in_ / out_ - 1.0);
            if (std::fabs(err) > std::fabs(max_err))
                max_err = err;
            const MassUnits mu = (static_cast<std::size_t>(p) < ctx.pollutants.units.size())
                                     ? ctx.pollutants.units[static_cast<std::size_t>(p)]
                                     : MassUnits::MG_PER_L;
            auto& v = vals[static_cast<std::size_t>(p)];
            for (int k = 0; k < 11; ++k) {
                const double x = raw[static_cast<std::size_t>(k)];
                double y;
                if (mu == MassUnits::COUNTS_PER_L) {
                    const double z = ucf::FT3_TO_L * x;
                    y = z > 0.0 ? std::log10(z) : z;
                } else {
                    double cf = ucf::FT3_TO_L * cont_mass;
                    if (mu == MassUnits::UG_PER_L)
                        cf /= 1000.0;
                    y = x * cf;
                }
                v[static_cast<std::size_t>(k)] = y;
            }
            v[11] = err;
        }
        if (opt.rpt_continuity || max_err > 10.0) {
            static const char* labels[12] = {
                "Dry Weather Inflow .......", "Wet Weather Inflow .......",
                "Groundwater Inflow .......", "RDII Inflow ..............",
                "External Inflow ..........", "External Outflow .........",
                "Flooding Loss ............", "Exfiltration Loss ........",
                "Mass Reacted .............", "Initial Stored Mass ......",
                "Final Stored Mass ........", "Continuity Error (%) ....."};
            for (int p1 = 0; p1 < np; p1 += 5) {
                const int p2 = std::min(p1 + 5, np);
                std::fprintf(f, "\n  **************************");
                for (int p = p1; p < p2; ++p)
                    std::fprintf(f, "%14s", ctx.pollutant_names.name_of(p).c_str());
                std::fprintf(f, "\n  Quality Routing Continuity");
                for (int p = p1; p < p2; ++p) {
                    const bool counts = static_cast<std::size_t>(p) < ctx.pollutants.units.size() &&
                                        ctx.pollutants.units[static_cast<std::size_t>(p)] ==
                                            MassUnits::COUNTS_PER_L;
                    std::fprintf(f, "%14s", counts ? "LogN" : load_word);
                }
                std::fprintf(f, "\n  **************************");
                for (int p = p1; p < p2; ++p)
                    std::fprintf(f, "    ----------");
                for (int k = 0; k < 12; ++k) {
                    std::fprintf(f, "\n  %s", labels[k]);
                    for (int p = p1; p < p2; ++p)
                        std::fprintf(
                            f, "%14.3f",
                            vals[static_cast<std::size_t>(p)][static_cast<std::size_t>(k)]);
                }
                WRITE(f, "");
                WRITE(f, "");
            }
        }
    }

    // =====================================================================
    // Review B14 (2026-10-15): Reaction Species Routing Continuity — the
    // [REACTION_SPECIES] twin of the block above, under every QUALITY_SOLVER.
    // Same raw basis (concentration × ft³). The clamp row is mass ADDED where
    // a reaction step drove a concentration negative (review A2). Mass Reacted
    // is signed: a negative value is net production, which speciesError()
    // counts on the supply side. Attached (WALL) species follow in their own
    // table, density × reference wall area.
    // =====================================================================
    if (ctx.n_nodes() > 0 && !opt.ignore_routing && !opt.ignore_quality &&
        ctx.reactions.msx_ledger.armed && ctx.reactions.n_species() > 0) {
        const auto& rx = ctx.reactions;
        const auto& led = rx.msx_ledger;
        const auto uns = static_cast<std::size_t>(rx.n_species());
        auto at = [](const std::vector<double>& v, std::size_t s) {
            return s < v.size() ? v[s] : 0.0;
        };
        SpeciesTable water{"Reaction Species Routing",
                           {"Inflow at Nodes ..........", "Transport Sources ........",
                            "External Outflow .........", "Flooding Loss ............",
                            "Exfiltration Loss ........", "Mass Reacted .............",
                            "Clamped to Zero (added) ..", "Initial Stored Mass ......",
                            "Final Stored Mass ........", "Continuity Error (%) ....."},
                           {}};
        SpeciesTable attached{"Attached Species Storage",
                              {"Initial Attached Mass ....", "Mass Reacted .............",
                               "Clamped to Zero (added) ..", "Final Attached Mass ......",
                               "Continuity Error (%) ....."},
                              {}};
        for (std::size_t s = 0; s < uns; ++s) {
            const auto [cf, unit] = speciesMassUnit(rx, s, cont_mass, load_word);
            if (rx.species_is_wall[s]) {
                const double init = at(led.wall_init, s), reacted = at(led.wall_reacted, s),
                             clamped = at(led.wall_clamped, s),
                             fin = transport::reactionAttachedMass(ctx, static_cast<int>(s));
                attached.columns.push_back({rx.species_name[s],
                                            unit == load_word ? unit : rx.species_units[s],
                                            {init * cf, reacted * cf, clamped * cf, fin * cf,
                                             speciesError(init + clamped, fin, reacted)}});
                continue;
            }
            double fin = at(led.final_dry, s);
            for (int j = 0; j < ctx.n_nodes(); ++j)
                // Node water includes a SEMI_IMPLICIT junction's held surcharge water.
                fin += at(rx.msx_node_conc, static_cast<std::size_t>(j) * uns + s) *
                           (ctx.nodes.volume[static_cast<std::size_t>(j)] +
                            ctx.nodes.held_volume[static_cast<std::size_t>(j)]) +
                       msxlid::heldMass(ctx, j, int(s));
            for (int j = 0; j < ctx.n_links(); ++j)
                fin += at(rx.msx_link_conc, static_cast<std::size_t>(j) * uns + s) *
                       ctx.links.volume[static_cast<std::size_t>(j)];
            std::vector<double> v = {at(led.inflow, s),   at(led.source, s),  at(led.outflow, s),
                                     at(led.flooding, s), at(led.seepage, s), at(led.reacted, s),
                                     at(led.clamped, s),  at(led.init, s),    fin};
            const double err =
                speciesError(v[0] + v[1] + v[6] + v[7], v[2] + v[3] + v[4] + v[8], v[5]);
            for (double& x : v)
                x *= ucf::FT3_TO_L * cf;
            v.push_back(err);
            water.columns.push_back({rx.species_name[s], unit, std::move(v)});
        }
        writeSpeciesTable(f, water);
        writeSpeciesTable(f, attached);

        // [REACTION_BED]: the flat bed each conduit's section is cut off at when the run ends.
        if (std::any_of(rx.bed_height.begin(), rx.bed_height.end(),
                        [](double h) { return h > 0.0; })) {
            const bool si = ucf::UCF(ucf::LENGTH, opt) != 1.0;
            std::fprintf(f,
                         "\n  ********************\n  Conduit Bed Summary\n  ********************\n"
                         "\n  ------------------------------------------------------------"
                         "\n                         Bed Depth   Bed Width    Share of"
                         "\n  Conduit                   %6s      %6s  Full Depth"
                         "\n  ------------------------------------------------------------\n",
                         si ? "m" : "ft", si ? "m" : "ft");
            for (std::size_t j = 0; j < rx.bed_height.size(); ++j) {
                if (!(rx.bed_height[j] > 0.0))
                    continue;
                const double clean = rx.bed_height[j] + ctx.links.xsect_y_full[j];
                std::fprintf(
                    f, "  %-20s %11.3f %11.3f %10.1f%%\n", ctx.link_names.names()[j].c_str(),
                    rx.bed_height[j] * ucf::UCF(ucf::LENGTH, opt),
                    rx.bed_width[j] * ucf::UCF(ucf::LENGTH, opt), 100.0 * rx.bed_height[j] / clean);
            }
        }
    }

    // =====================================================================
    // Highest Continuity Errors — matches legacy report_writeMaxStats()
    // =====================================================================
    // legacy stats_findMaxStats + report_writeMaxStats: dynamic wave with
    // links, under FLOWSTATS. Nodes with links and more than 0.1 ft3 of
    // inflow; error = 1 - outflow/inflow (outflow includes final storage);
    // the five largest by magnitude above 1 % (the slots start at -1.0),
    // earlier nodes winning ties. Nothing qualifies -> no section.
    const bool dw_like =
        opt.routing_model == RoutingModel::DYNWAVE || opt.routing_model == RoutingModel::FV;
    if (opt.rpt_flowstats && dw_like && ctx.n_links() > 0) {
        struct NodeError {
            int idx;
            double error;
        };
        std::vector<NodeError> errors;
        for (int j = 0; j < ctx.n_nodes(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.nodes.degree[uj] <= 0)
                continue;
            const double in_vol = ctx.nodes.stat_total_inflow_vol[uj];
            if (in_vol <= 0.1)
                continue;
            const double out_vol = ctx.nodes.stat_total_outflow_vol[uj] + ctx.nodes.volume[uj];
            const double x = 100.0 * (1.0 - out_vol / in_vol);
            if (std::fabs(x) > 1.0)
                errors.push_back({j, x});
        }
        std::stable_sort(errors.begin(), errors.end(), [](const NodeError& a, const NodeError& b) {
            return std::fabs(a.error) > std::fabs(b.error);
        });
        if (!errors.empty()) {
            WRITE(f, "*************************");
            WRITE(f, "Highest Continuity Errors");
            WRITE(f, "*************************");
            // [REPORT] STATS_COUNT caps the list (0 = ALL, the default, #41); each
            // line also gives the error as a volume in the Node Inflow Summary's
            // volume units, as legacy report_writeMaxStats does.
            const int count = opt.rpt_stats_count > 0
                                  ? std::min(opt.rpt_stats_count, static_cast<int>(errors.size()))
                                  : static_cast<int>(errors.size());
            for (int i = 0; i < count; ++i) {
                const auto ui = static_cast<std::size_t>(errors[i].idx);
                const double err_vol =
                    (ctx.nodes.stat_total_inflow_vol[ui] - ctx.nodes.stat_total_outflow_vol[ui] -
                     ctx.nodes.volume[ui]) *
                    Vcf;
                std::fprintf(f, "\n  Node %s (%.2f%%, %.3g %s)",
                             ctx.node_names.name_of(errors[i].idx).c_str(), errors[i].error,
                             err_vol, vol_word);
            }
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Flow statistics sections — gated by rpt_flowstats
    // =====================================================================
    if (opt.rpt_flowstats) {

        // =====================================================================
        // Time-Step Critical Elements — matches legacy report_writeMaxStats()
        // =====================================================================
        // legacy report_writeMaxStats: dynamic wave with links, variable step.
        if (opt.routing_model == RoutingModel::DYNWAVE && ctx.n_links() > 0 &&
            opt.variable_step != 0.0) {
            WRITE(f, "***************************");
            WRITE(f, "Time-Step Critical Elements");
            WRITE(f, "***************************");
            {
                int k = 0;
                for (const auto& ms : ctx.courant_crit_list) { // ranked, capped (#41)
                    ++k;
                    if (ms.obj_type == 0)
                        std::fprintf(f, "\n  Node %s (%.2f%%)",
                                     ctx.node_names.name_of(ms.index).c_str(), ms.value);
                    else if (ms.obj_type == 2)
                        std::fprintf(f, "\n  Node %s (%.2f%%, pressure)",
                                     ctx.node_names.name_of(ms.index).c_str(), ms.value);
                    else
                        std::fprintf(f, "\n  Link %s (%.2f%%)",
                                     ctx.link_names.name_of(ms.index).c_str(), ms.value);
                }
                if (k == 0)
                    std::fprintf(f, "\n  None");
            }
        }

        WRITE(f, "");
        WRITE(f, "");

        // =====================================================================
        // Highest Flow Instability Indexes
        // =====================================================================
        // legacy report_writeMaxFlowTurns; a top entry at index 0 reads as
        // "stable" there (index <= 0) and is reproduced.
        if (ctx.n_links() > 0) {
            WRITE(f, "********************************");
            WRITE(f, "Highest Flow Instability Indexes");
            WRITE(f, "********************************");
            const auto& turns = ctx.flow_turns_list; // ranked, capped (#41)
            if (turns.empty() || turns[0].index <= 0) {
                std::fprintf(f, "\n  All links are stable.");
            } else {
                for (const auto& ms : turns)
                    std::fprintf(f, "\n  Link %s (%.0f)", ctx.link_names.name_of(ms.index).c_str(),
                                 ms.value);
            }
        }

        WRITE(f, "");
        WRITE(f, "");

        // =====================================================================
        // Most Frequent Nonconverging Nodes
        // =====================================================================
        // legacy report_writeNonconvergedStats: dynamic wave only; index <= 0
        // reads as converged there, reproduced.
        // stats_report writes the accuracy tables only with links (stats.c:339)
        if (ctx.n_nodes() > 0 && ctx.n_links() > 0 && opt.routing_model == RoutingModel::DYNWAVE) {
            WRITE(f, "*********************************");
            WRITE(f, "Most Frequent Nonconverging Nodes");
            WRITE(f, "*********************************");
            {
                const auto& nonconv = ctx.non_converged_list; // ranked, capped (#41)
                if (nonconv.empty() || nonconv[0].index <= 0 || nonconv[0].value < 0.00005) {
                    WRITE(f, "Convergence obtained at all time steps.");
                } else {
                    for (const auto& ms : nonconv) {
                        if (ms.value <= 0.0)
                            continue;
                        std::fprintf(f, "\n  Node %s (%.2f%%)",
                                     ctx.node_names.name_of(ms.index).c_str(), 100.0 * ms.value);
                    }
                }
            }
        }

        WRITE(f, "");
        WRITE(f, "");

        // =====================================================================
        // Routing Time Step Summary — matches legacy report.c
        // =====================================================================
        // legacy report_writeTimeStepStats: nothing without links or steps.
        if (ctx.n_links() > 0 && ctx.routing_stats.n_steps > 0) {
            WRITE(f, "*************************");
            WRITE(f, "Routing Time Step Summary");
            WRITE(f, "*************************");
            {
                const auto& rs = ctx.routing_stats;
                const double t_total = rs.steady_time + rs.sum_step;
                const double steady_pct =
                    std::min(t_total > 0.0 ? 100.0 * rs.steady_time / t_total : 0.0, 100.0);
                if (rs.n_steps > 0) {
                    std::fprintf(f, "\n  Minimum Time Step           :  %7.2f sec",
                                 rs.min_step < 1.0e30 ? rs.min_step : 0.0);
                    std::fprintf(f, "\n  Average Time Step           :  %7.2f sec", rs.avg_step());
                    std::fprintf(f, "\n  Maximum Time Step           :  %7.2f sec", rs.max_step);
                    std::fprintf(f, "\n  %% of Time in Steady State   :  %7.2f", steady_pct);
                    // FV has no Picard loop, so what the counter holds is the number
                    // of explicit SUBSTEPS the step was filled with. Printing that
                    // under the iteration label reads as catastrophic non-convergence
                    // when the value runs to the hundreds — it is the opposite, a
                    // scheme that never iterates. Both lines are relabelled rather
                    // than dropped: the substep count is the useful number here.
                    const bool is_fv = (opt.routing_model == RoutingModel::FV);
                    if (is_fv) {
                        std::fprintf(f, "\n  Average Substeps per Step   :  %7.2f",
                                     rs.computed_avg_iterations());
                        std::fprintf(f, "\n  %% of Steps Not Converging   :      n/a");
                    } else {
                        std::fprintf(f, "\n  Average Iterations per Step :  %7.2f",
                                     rs.computed_avg_iterations());
                        std::fprintf(f, "\n  %% of Steps Not Converging   :  %7.2f",
                                     rs.pct_non_converged());
                    }

                    // Time step frequency table
                    // Build histogram if not already built
                    // (bins built at end of simulation in engine)
                    // legacy report_RouteStepFreq: variable-step dynamic wave only,
                    // as shares of the binned steps.
                    long binned = 0;
                    for (int i = 0; i < rs.N_TIME_BINS; ++i)
                        binned += rs.step_counts[i];
                    if (opt.routing_model == RoutingModel::DYNWAVE && opt.variable_step > 0.0 &&
                        binned > 0) {
                        std::fprintf(f, "\n  Time Step Frequencies       :");
                        for (int i = 0; i < rs.N_TIME_BINS; ++i) {
                            double pct = 100.0 * static_cast<double>(rs.step_counts[i]) /
                                         static_cast<double>(binned);
                            std::fprintf(f, "\n     %6.3f - %6.3f sec      :  %7.2f %%",
                                         rs.step_intervals[i], rs.step_intervals[i + 1], pct);
                        }
                    }
                }
            }
        } // links and counted steps

        // =====================================================================
        // FV Solver Statistics — cumulative explicit-integrator throughput, the
        // 1D counterpart of the "2D Solver Statistics" block above. The Routing
        // Time Step Summary reports the ROUTING step; this reports the substeps
        // the FV solver filled it with, which is the number that actually sets
        // the run time.
        //
        // Already inside the rpt_flowstats guard opened well above (the braces
        // that close just before this comment are the anonymous scope holding the
        // Routing Time Step Summary's `rs`, not the conditional) — so the FV block
        // follows FLOWSTATS, whereas the 2D block above follows CONTINUITY. The
        // two solver blocks answer to different report flags; that is inherited,
        // not chosen here.
        //
        // Skipped on the -1 sentinel, which means "not an FV run".
        // =====================================================================
        if (ctx.routing_stats.fv_nsteps >= 0) {
            const auto& rs = ctx.routing_stats;
            WRITE(f, "");
            WRITE(f, "");
            WRITE(f, "*********************");
            WRITE(f, "FV Solver Statistics");
            WRITE(f, "*********************");
            auto srow = [&](const char* label, long v) {
                std::fprintf(f, "\n  %s%14ld", label, v);
            };
            if (!rs.fv_backend.empty())
                std::fprintf(f, "\n  Backend ..................  %s", rs.fv_backend.c_str());
            srow("Explicit Substeps ........", rs.fv_nsteps);
            srow("Face Flux Evaluations ....", rs.fv_nflux);
            std::fprintf(f, "\n  Avg Substep (s) ..........%14.6f", rs.fv_avg_h);
            std::fprintf(f, "\n  Min Substep (s) ..........%14.6f", rs.fv_min_h);
            std::fprintf(f, "\n  Last Substep (s) .........%14.6f", rs.fv_last_h);
            // Whether local time stepping ever ran a macro cycle. The tier
            // occupancy rows below are filled by the tier ASSIGNMENT, which runs
            // whether or not a cycle fits the routing step, so on their own they
            // cannot distinguish "tiering did not help" from "tiering never
            // engaged" — these two rows can.
            srow("LTS Macro Cycles Fired ...", rs.fv_macro_cycles);
            srow("LTS Macro Cycles Rejected ", rs.fv_macro_rejected);

            // Compaction telemetry: the share of faces on the active list at each
            // rebuild. A mean near 1.0 means compaction is finding nothing to skip.
            if (rs.fv_active_mean >= 0.0) {
                std::fprintf(f, "\n  Active Faces min/mean/max %8.1f /%5.1f /%5.1f  (%%)",
                             100.0 * rs.fv_active_min, 100.0 * rs.fv_active_mean,
                             100.0 * rs.fv_active_max);
            }

            // dt-argmin attribution (slot program R0): which regime owned the
            // binding CFL element, as a share of census/re-tier events. The
            // number that says whether the step is set by the slot.
            {
                const long tot = rs.fv_dt_argmin_pressurized + rs.fv_dt_argmin_band +
                                 rs.fv_dt_argmin_free + rs.fv_dt_argmin_node;
                if (tot > 0) {
                    auto pct = [&](long v) {
                        return 100.0 * static_cast<double>(v) / static_cast<double>(tot);
                    };
                    std::fprintf(f, "\n  dt Argmin Pressurized (%%) %14.1f",
                                 pct(rs.fv_dt_argmin_pressurized));
                    std::fprintf(f, "\n  dt Argmin Taper Band (%%) .%14.1f",
                                 pct(rs.fv_dt_argmin_band));
                    std::fprintf(f, "\n  dt Argmin Free (%%) .......%14.1f",
                                 pct(rs.fv_dt_argmin_free));
                    std::fprintf(f, "\n  dt Argmin Node Bound (%%) .%14.1f",
                                 pct(rs.fv_dt_argmin_node));
                }
            }

            // LTS tier occupancy. A run that quietly collapsed to one tier reads
            // as n_tiers == 1 here rather than as a silently ordinary run — which
            // is the difference between "tiering did not help" and "tiering never
            // engaged", and they call for opposite responses.
            if (rs.fv_n_tiers > 0) {
                long total = 0;
                for (int k = 0; k < rs.fv_n_tiers && k < 8; ++k)
                    total += rs.fv_tier_cells[k];
                if (total > 0) {
                    for (int k = 0; k < rs.fv_n_tiers && k < 8; ++k)
                        std::fprintf(f, "\n  LTS Tier %d Occupancy (%%) .%14.1f", k,
                                     100.0 * static_cast<double>(rs.fv_tier_cells[k]) /
                                         static_cast<double>(total));
                }
            }
        }

        // =====================================================================
        // Slot Storage Summary (FV slot program R0) — how much of the run's
        // conduit storage stood in the Preissmann slot. The run share is the
        // ratio of time integrals; links are listed when their peak share
        // crossed the 1 % budget. Silent when the slot never held water.
        // =====================================================================
        {
            double sum_slot_dt = 0.0, sum_vol_dt = 0.0;
            for (std::size_t j = 0; j < ctx.links.stat_slot_vol_dt.size(); ++j) {
                sum_slot_dt += ctx.links.stat_slot_vol_dt[j];
                sum_vol_dt += ctx.links.stat_vol_dt[j];
            }
            if (sum_slot_dt > 0.0) {
                WRITE(f, "");
                WRITE(f, "");
                WRITE(f, "*********************");
                WRITE(f, "Slot Storage Summary");
                WRITE(f, "*********************");
                std::fprintf(f, "\n  Run Slot Share (%%) .......%14.2f",
                             100.0 * sum_slot_dt / std::max(sum_vol_dt, 1e-30));
                std::fprintf(f, "\n  Peak Slot Share (%%) ......%14.2f",
                             100.0 * ctx.routing_stats.slot_peak_share);
                std::fprintf(f, "\n  Hours Share Above 1%% .....%14.2f",
                             ctx.routing_stats.slot_time_above_s / 3600.0);

                // Per-link rows for offenders (peak share >= 1%).
                bool header = false;
                for (int j = 0; j < ctx.n_links(); ++j) {
                    const auto uj = static_cast<std::size_t>(j);
                    if (ctx.links.stat_peak_slot_share[uj] < 0.01)
                        continue;
                    if (!header) {
                        std::fprintf(
                            f, "\n\n  Link                    Peak Share    Run Share"
                               "   Hrs >1%%"
                               "\n  ----------------------------------------------------------");
                        header = true;
                    }
                    const double run_share =
                        (ctx.links.stat_vol_dt[uj] > 0.0)
                            ? ctx.links.stat_slot_vol_dt[uj] / ctx.links.stat_vol_dt[uj]
                            : 0.0;
                    std::fprintf(f, "\n  %-20s %9.2f%%   %9.2f%% %9.2f",
                                 ctx.link_names.name_of(j).c_str(),
                                 100.0 * ctx.links.stat_peak_slot_share[uj], 100.0 * run_share,
                                 ctx.links.stat_time_slot_above[uj] / 3600.0);
                }
            }
        }

        WRITE(f, "");
        WRITE(f, "");

        // =====================================================================
        // Virtual Junction Summary — refactored-engine feature (momentum-
        // residual diagnostic from DWSolver; see the virtual-junction plan §8).
        // =====================================================================
        if (!ctx.vj_diag.node_idx.empty()) {
            WRITE(f, "***********************");
            WRITE(f, "Virtual Junction Summary");
            WRITE(f, "***********************");
            std::fprintf(
                f,
                "\n                        Upstream         Downstream         Momentum Residual (cfs·ft/s)");
            std::fprintf(
                f,
                "\n  Name                 Conduit          Conduit               Maximum          Mean");
            std::fprintf(
                f,
                "\n  ------------------------------------------------------------------------------------");
            bool any_fed = false;
            for (std::size_t r = 0; r < ctx.vj_diag.node_idx.size(); ++r) {
                const int ni = ctx.vj_diag.node_idx[r];
                const int ju = ctx.vj_diag.up_link[r];
                const int jd = ctx.vj_diag.dn_link[r];
                const long long n = ctx.vj_diag.resid_n[r];
                const double mean =
                    (n > 0) ? ctx.vj_diag.resid_sum[r] / static_cast<double>(n) : 0.0;
                // A virtual junction fed by a lateral inflow (plans/
                // VJ_LATERAL_INFLOW_PLAN_2026-09-04.md) legitimately shows a
                // nonzero residual — the added mass carries no momentum — so
                // the row says so. Unfed rows keep the original format.
                const auto uni = static_cast<std::size_t>(ni);
                const double max_lat = (ni >= 0 && uni < ctx.nodes.stat_max_lat_inflow.size())
                                           ? ctx.nodes.stat_max_lat_inflow[uni]
                                           : 0.0;
                // Signed statistic (an inlet junction's capture sink is negative).
                if (std::fabs(max_lat) > 0.0) {
                    std::fprintf(f, "\n  %-20s %-16s %-16s %13.6f %13.6f   lateral %.3f %s",
                                 ctx.node_names.name_of(ni).c_str(),
                                 (ju >= 0) ? ctx.link_names.name_of(ju).c_str() : "*",
                                 (jd >= 0) ? ctx.link_names.name_of(jd).c_str() : "*",
                                 ctx.vj_diag.resid_max[r], mean, max_lat * Qcf, FlowUnitWords[fu]);
                    any_fed = true;
                } else {
                    std::fprintf(f, "\n  %-20s %-16s %-16s %13.6f %13.6f",
                                 ctx.node_names.name_of(ni).c_str(),
                                 (ju >= 0) ? ctx.link_names.name_of(ju).c_str() : "*",
                                 (jd >= 0) ? ctx.link_names.name_of(jd).c_str() : "*",
                                 ctx.vj_diag.resid_max[r], mean);
                }
            }
            if (any_fed)
                std::fprintf(f, "\n  (lateral: maximum lateral inflow at the node; "
                                "its residual includes the added zero-momentum mass)");
            WRITE(f, "");
            WRITE(f, "");
        }

    } // end rpt_flowstats

    // =====================================================================
    // Conduit Time Step Summary — [REPORT] LINK_STEPS (OpenSWMM extension,
    // off by default). Per conduit: min / time-weighted average / max local
    // step, the share of time spent in each log2 step range below the routing
    // step, and (DW) the share of steps with both end nodes converged.
    // =====================================================================
    if (opt.rpt_link_steps && ctx.n_links() > 0) {
        const int mode = ctx.routing_stats.lstep_mode;
        WRITE(f, "");
        WRITE(f, "");
        WRITE(f, "*************************");
        WRITE(f, "Conduit Time Step Summary");
        WRITE(f, "*************************");
        if (mode == 0) {
            WRITE(f, "Not available for this routing method.");
        } else {
            constexpr int NB = LinkData::N_LSTEP_BINS;
            const double rs = opt.routing_step;
            if (mode == 1) {
                WRITE(f, "Dynamic wave: the CFL time step each conduit allows (Courant factor");
                WRITE(f, "applied, capped at the routing step); all conduits advance at the");
                WRITE(f, "global routing step. Dry conduits set no limit and are not sampled.");
            } else {
                WRITE(f, "Finite volume: the local time step each conduit took (its finest");
                WRITE(f, "cell under local time stepping, else the global substep).");
            }
            // Bin labels: (rs/2,rs], (rs/4,rs/2], ..., (0, rs/2^(NB-1)].
            char lbl[NB][24];
            for (int b = 0; b < NB; ++b) {
                const double hi = rs / static_cast<double>(1 << b);
                if (b < NB - 1)
                    std::snprintf(lbl[b], sizeof lbl[b], "%.3g-%.3g", 0.5 * hi, hi);
                else
                    std::snprintf(lbl[b], sizeof lbl[b], "<=%.3g", hi);
            }
            // Columns: name 20 | 3 x " %8" | " " | NB x " %12" | "  %9".
            const std::string rule = "\n  " + std::string(20 + 27 + 1 + 13 * NB + 11, '-');
            std::string band = " % of Time with Step in Range (sec) ";
            const std::size_t bw = static_cast<std::size_t>(13 * NB - 1);
            const std::size_t pad = (bw > band.size()) ? bw - band.size() : 0;
            band = std::string(pad / 2, '-') + band + std::string(pad - pad / 2, '-');
            std::fprintf(f, "\n");
            std::fprintf(f, "%s", rule.c_str());
            std::fprintf(f, "\n  %-20s %8s %8s %8s  %s  %9s", "", "Minimum", "Average", "Maximum",
                         band.c_str(), "Percent");
            std::fprintf(f, "\n  %-20s %8s %8s %8s ", "Conduit", "Step", "Step", "Step");
            for (int b = 0; b < NB; ++b)
                std::fprintf(f, " %12s", lbl[b]);
            std::fprintf(f, "  %9s", "Converged");
            std::fprintf(f, "%s", rule.c_str());

            const auto& L = ctx.links;
            for (int j = 0; j < ctx.n_links(); ++j) {
                const auto uj = static_cast<std::size_t>(j);
                if (L.type[uj] != LinkType::CONDUIT || !L.rpt_flag[uj])
                    continue;
                std::fprintf(f, "\n  %-20s", ctx.link_names.name_of(j).c_str());
                const double tt = L.stat_lstep_time[uj];
                if (tt > 0.0) {
                    std::fprintf(f, " %8.4f %8.4f %8.4f ", L.stat_lstep_min[uj],
                                 L.stat_lstep_dt_time[uj] / tt, L.stat_lstep_max[uj]);
                    for (int b = 0; b < NB; ++b)
                        std::fprintf(
                            f, " %12.2f",
                            100.0 * L.stat_lstep_bin_time[uj * NB + static_cast<std::size_t>(b)] /
                                tt);
                } else {
                    std::fprintf(f, " %8s %8s %8s ", "-", "-", "-");
                    for (int b = 0; b < NB; ++b)
                        std::fprintf(f, " %12s", "-");
                }
                if (mode == 1 && L.stat_conv_total[uj] > 0)
                    std::fprintf(f, "  %9.2f",
                                 100.0 * static_cast<double>(L.stat_conv_steps[uj]) /
                                     static_cast<double>(L.stat_conv_total[uj]));
                else
                    std::fprintf(f, "  %9s", "-");
            }
            std::fprintf(f, "%s", rule.c_str());
        }
        WRITE(f, "");
    }

    // =====================================================================
    // Rainfall File Summary — matches legacy report_writeRainStats().
    // Printed once per simulation when any gage reads an external rain file.
    // =====================================================================
    {
        bool any_rain_file = false;
        for (int g = 0; g < ctx.n_gages(); ++g) {
            if (ctx.gages.source[static_cast<std::size_t>(g)] == RainSource::FILE_RAIN) {
                any_rain_file = true;
                break;
            }
        }
        if (any_rain_file) {
            WRITE(f, "");
            WRITE(f, "*********************");
            WRITE(f, "Rainfall File Summary");
            WRITE(f, "*********************");
            std::fprintf(
                f,
                "\n  Station    First        Last         Recording   Periods    Periods    Periods");
            std::fprintf(
                f,
                "\n  ID         Date         Date         Frequency  w/Precip    Missing    Malfunc.");
            std::fprintf(
                f,
                "\n  -------------------------------------------------------------------------------");

            for (int g = 0; g < ctx.n_gages(); ++g) {
                const auto ug = static_cast<std::size_t>(g);
                if (ctx.gages.source[ug] != RainSource::FILE_RAIN)
                    continue;

                char d1[16] = "***********", d2[16] = "***********";
                if (ctx.gages.file_first_date[ug] > 0.0) {
                    int y, m, d;
                    datetime::decodeDate(ctx.gages.file_first_date[ug], y, m, d);
                    std::snprintf(d1, sizeof(d1), "%02d/%02d/%04d", m, d, y);
                }
                if (ctx.gages.file_last_date[ug] > 0.0) {
                    int y, m, d;
                    datetime::decodeDate(ctx.gages.file_last_date[ug], y, m, d);
                    std::snprintf(d2, sizeof(d2), "%02d/%02d/%04d", m, d, y);
                }
                const std::string& sta = ctx.gages.station_id[ug].empty()
                                             ? ctx.gage_names.name_of(g)
                                             : ctx.gages.station_id[ug];
                std::fprintf(f, "\n  %-10s %10s   %-10s   %5d min    %6ld     %6ld     %6ld",
                             sta.c_str(), d1, d2, ctx.gages.interval_sec[ug] / 60,
                             ctx.gages.file_periods_precip[ug], 0L, 0L);
                WRITE(f, "");
            }
            WRITE(f, "");
        }
    }

    // =====================================================================
    // Control Actions Taken — Gap #67, matches legacy report_writeRuleAction()
    // Logged by ControlEngine::applyPendingActions() when rpt_controls == true.
    // =====================================================================
    if (opt.rpt_controls) {
        WRITE(f, "*********************");
        WRITE(f, "Control Actions Taken");
        WRITE(f, "*********************");

        // legacy writes only the heading when no action was taken
        if (!ctx.control_log.empty()) {
            // Match legacy report_writeControlAction() exactly:
            //   "  %11s: %8s Link %s setting changed to %6.2f by Control %s"
            // with absolute calendar date/time (not elapsed days).
            for (const auto& entry : ctx.control_log) {
                int yr, mo, dy, hr, mn, sc;
                datetime::decodeDate(entry.date, yr, mo, dy);
                datetime::decodeTime(entry.date, hr, mn, sc);
                char datebuf[16], timebuf[16];
                std::snprintf(datebuf, sizeof(datebuf), "%02d/%02d/%04d", mo, dy, yr);
                std::snprintf(timebuf, sizeof(timebuf), "%02d:%02d:%02d", hr, mn, sc);
                const char* rule_name =
                    (entry.rule_idx >= 0 &&
                     entry.rule_idx < static_cast<int>(ctx.control_rule_names.size()))
                        ? ctx.control_rule_names[static_cast<std::size_t>(entry.rule_idx)].c_str()
                        : "Rule?";
                std::fprintf(f, "\n  %11s: %8s Link %s setting changed to %6.2f by Control %s",
                             datebuf, timebuf, ctx.link_names.name_of(entry.link_idx).c_str(),
                             entry.new_setting, rule_name);
            }
            if (ctx.control_log_dropped > 0)
                std::fprintf(f,
                             "\n  (%zu further control actions not listed: the log is "
                             "capped at %zu entries)",
                             ctx.control_log_dropped, SimulationContext::kMaxControlLog);
        }

        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Subcatchment Runoff Summary — matches legacy writeSubcatchRunoff()
    // =====================================================================
    // legacy statsrpt_writeReport writes the runoff tables (this one, LID
    // performance, groundwater, washoff) only when rainfall, snowmelt or
    // groundwater is analyzed (statsrpt.c:103-113).
    const bool runoff_rpt = report_tables::runoffReported(ctx);
    if (runoff_rpt) {
        WRITE(f, "***************************");
        WRITE(f, "Subcatchment Runoff Summary");
        WRITE(f, "***************************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------------------------------------------------------"
            "\n                            Total      Total      Total      Total     Imperv       Perv      Total       Total     Peak  Runoff"
            "\n                           Precip      Runon       Evap      Infil     Runoff     Runoff     Runoff      Runoff   Runoff   Coeff"
            "\n  Subcatchment                 %2s         %2s         %2s         %2s         %2s         %2s         %2s    %8s      %3s"
            "\n  ------------------------------------------------------------------------------------------------------------------------------",
            depth_word, depth_word, depth_word, depth_word, depth_word, depth_word, depth_word,
            vol_word, FlowUnitWords[fu]);

        for (int j = 0; j < ctx.n_subcatches(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            double a = ctx.subcatches.area[uj];
            if (a <= 0.0)
                continue;
            double area_ft2 = a / ucf::UCF(ucf::LANDAREA, opt);

            // Depth columns: ft³/ft² = ft → in (US) | mm (SI) via depth_vcf.
            double precip_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_precip_vol[uj] * depth_vcf / area_ft2 : 0.0;
            double evap_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_evap_vol[uj] * depth_vcf / area_ft2 : 0.0;
            double infil_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_infil_vol[uj] * depth_vcf / area_ft2 : 0.0;
            double imperv_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_imperv_vol[uj] * depth_vcf / area_ft2 : 0.0;
            double perv_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_perv_vol[uj] * depth_vcf / area_ft2 : 0.0;
            double runoff_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_runoff_vol[uj] * depth_vcf / area_ft2 : 0.0;
            double runoff_vol = ctx.subcatches.stat_runoff_vol[uj] * Vcf;
            double peak = ctx.subcatches.stat_max_runoff[uj] * Qcf;
            double r = ctx.subcatches.stat_precip_vol[uj] + ctx.subcatches.stat_runon_vol[uj];
            double coeff = (r > 0.0) ? ctx.subcatches.stat_runoff_vol[uj] / r : 0.0;

            std::fprintf(f, "\n  %-20s", ctx.subcatch_names.name_of(j).c_str());
            std::fprintf(f, " %10.2f", precip_in);
            std::fprintf(f, " %10.2f", ctx.subcatches.stat_runon_vol[uj] * depth_vcf / area_ft2);
            std::fprintf(f, " %10.2f", evap_in);
            std::fprintf(f, " %10.2f", infil_in);
            std::fprintf(f, " %10.2f", imperv_in);
            std::fprintf(f, " %10.2f", perv_in);
            std::fprintf(f, " %10.2f", runoff_in);
            writeFixed(f, 12, 2, runoff_vol);
            std::fprintf(f, " %8.2f", peak);
            std::fprintf(f, "%8.3f", coeff);
        }
        WRITE(f, "");
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Subcatchment Washoff Summary — Gap #64, matches legacy writeSubcatchLoads()
    // total_load is in USER MASS (lbs/kg) since the 2026-08-23 units fix:
    // the washoff loop applies mcf at the booking seam, exactly as legacy
    // does at surfqual.c:357 — so this summary prints the value RAW, and it
    // agrees with the Runoff Quality Continuity ledger row by construction.
    // The /453592 that used to sit here was half of the defect: with the
    // booking in mg/L·ft³ the summary printed 1/28.3 of the true pounds
    // while the ledger row printed 16057× them (known-mass audit,
    // QUALITY_LEDGER_UNITS_AUDIT §7).
    // =====================================================================
    // Multispecies Phase 2: reaction species follow the pollutants as extra
    // columns (they used to have a separate "MSX Washoff Summary").
    const auto& ms_wo = ctx.reactions.surface;
    const int nm_wo = (ms_wo.active() && ctx.n_subcatches() > 0) ? ms_wo.n_species : 0;
    if (runoff_rpt && (ctx.n_pollutants() > 0 || nm_wo > 0) && !opt.ignore_quality) {
        int ns = ctx.n_subcatches();
        int np_p = ctx.n_pollutants();
        int np = np_p + nm_wo; // columns
        auto colName = [&](int p) {
            return p < np_p ? ctx.pollutant_names.name_of(p)
                            : ctx.reactions.species_name[static_cast<std::size_t>(p - np_p)];
        };

        WRITE(f, "****************************");
        WRITE(f, "Subcatchment Washoff Summary");
        WRITE(f, "****************************");
        std::fprintf(f, "\n");

        // Separator and header
        std::fprintf(f, " \n  ----------------------------------");
        for (int p = 1; p < np; ++p)
            std::fprintf(f, "--------------");
        std::fprintf(f, " \n                                ");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "%14s", colName(p).c_str());
        std::fprintf(f, " \n  Subcatchment                  ");
        for (int p = 0; p < np; ++p) {
            if (p >= np_p) {
                const double mcf = ms_wo.mcf[static_cast<std::size_t>(p - np_p)];
                std::fprintf(f, "%14s", (mcf == 1.0) ? "mass" : (si_report ? "kg" : "lbs"));
                continue;
            }
            auto up = static_cast<std::size_t>(p);
            MassUnits mu =
                (up < ctx.pollutants.units.size()) ? ctx.pollutants.units[up] : MassUnits::MG_PER_L;
            std::fprintf(f, "%14s", (mu == MassUnits::COUNTS_PER_L) ? "LogN" : load_word);
        }
        std::fprintf(f, " \n  ----------------------------------");
        for (int p = 1; p < np; ++p)
            std::fprintf(f, "--------------");

        std::vector<double> sys_loads(static_cast<std::size_t>(np), 0.0);

        for (int j = 0; j < ns; ++j) {
            auto uj = static_cast<std::size_t>(j);
            std::fprintf(f, "\n  %-30s", ctx.subcatch_names.name_of(j).c_str());
            for (int p = 0; p < np; ++p) {
                auto up = static_cast<std::size_t>(p);
                double load_lbs = 0.0;
                if (p < np_p) {
                    auto idx = uj * static_cast<std::size_t>(np_p) + up;
                    load_lbs = (idx < ctx.subcatches.total_load.size())
                                   ? ctx.subcatches.total_load[idx]
                                   : 0.0;
                } else {
                    const auto k = ms_wo.sidx(j, p - np_p);
                    load_lbs =
                        k < ms_wo.led_subcatch_load.size() ? ms_wo.led_subcatch_load[k] : 0.0;
                }
                sys_loads[up] += load_lbs;
                writeFixed(f, 14, 3,
                           isCount(p) && load_lbs > 0.0 ? std::log10(load_lbs) : load_lbs);
            }
        }

        // System total row
        std::fprintf(f, " \n  ----------------------------------");
        for (int p = 1; p < np; ++p)
            std::fprintf(f, "--------------");
        std::fprintf(f, "\n  System                        ");
        for (int p = 0; p < np; ++p) {
            const double x = sys_loads[static_cast<std::size_t>(p)];
            writeFixed(f, 14, 3, isCount(p) && x > 0.0 ? std::log10(x) : x);
        }

        WRITE(f, "");
        WRITE(f, "");
    }

#ifdef OPENSWMM_HAS_2D
    // S7: 2D Surface Washoff Summary — the cells' land-use surfaces, per
    // surface species (pollutants, then MSX). The same ledger rows as the
    // subcatchment blocks above, in the same user mass, plus the store left
    // on the mesh; "washed" is what entered the cell rows (it reaches the
    // network through the coupling tuple, so it is not a node load here).
    {
        const auto* sq = ctx.twod_io.surface_quality;
        if (sq && sq->active() && !opt.ignore_quality) {
            const int nsp = sq->nSpecies();
            WRITE(f, "**************************");
            WRITE(f, "2D Surface Washoff Summary");
            WRITE(f, "**************************");
            std::fprintf(f, "\n");
            std::fprintf(f, "  Cells: %d  Land uses: %d  (buildup per %s)\n", sq->nCells(),
                         sq->nLandUses(), si_report ? "hectare" : "acre");
            std::fprintf(f, "  %-16s %14s %14s %14s %14s %14s %14s\n", "Species", "Init Buildup",
                         "Net Buildup", "Washed Off", "Swept", "BMP Removed", "On Mesh");
            for (int sidx = 0; sidx < nsp; ++sidx) {
                const auto us = static_cast<std::size_t>(sidx);
                double store = 0.0;
                if (ctx.twod_io.mesh) {
                    const auto& mesh = *ctx.twod_io.mesh;
                    const double to_la = si_report ? 1.0e-4 : 1.0 / 4046.8564224; // m² → ha | acre
                    for (int c = 0; c < sq->nCells(); ++c)
                        store += sq->buildupPerArea(c, sidx) *
                                 mesh.tri_area[static_cast<std::size_t>(c)] * to_la;
                }
                std::fprintf(f, "  %-16s %14.3f %14.3f %14.3f %14.3f %14.3f %14.3f\n",
                             sq->speciesName(sidx).c_str(), sq->ledInitBuildup()[us],
                             sq->ledBuildup()[us], sq->ledWashoff()[us], sq->ledSweeping()[us],
                             sq->ledBmp()[us], store);
            }
            std::fprintf(
                f, "  (%s; a reactions species declared in UG or as a count keeps its own unit)\n",
                si_report ? "kg" : "lbs");
            WRITE(f, "");
            WRITE(f, "");
        }
    }

    // 2D Outfall Tailwater Summary (plan 1D2D fine-scale §6 O5/O8): for each
    // outfall coupled to the 2D surface, how long the surface set its stage
    // (engaged) and drowned its outlet crown (submerged), the highest stage
    // it imposed, and the water that flowed back into the network through it.
    if (const auto* router = ctx.twod_io.surface_router) {
        const auto& ex = router->outfallExchange();
        bool header = false;
        for (int j = 0; j < ctx.n_nodes(); ++j) {
            double engaged = 0, submerged = 0, max_stage = 0;
            if (!ex.tailwater(j, engaged, submerged, max_stage))
                continue;
            if (!header) {
                WRITE(f, "****************************");
                WRITE(f, "2D Outfall Tailwater Summary");
                WRITE(f, "****************************");
                std::fprintf(f, "\n");
                std::fprintf(
                    f,
                    "\n  ------------------------------------------------------------------------");
                std::fprintf(
                    f, "\n                          Hours        Hours          Max       Reverse");
                std::fprintf(
                    f,
                    "\n                       Tailwater    Submerged    Tailwater        Volume");
                std::fprintf(f, "\n  Outfall Node            Engaged      (crown)    %9s    %10s",
                             len_word, vol_word);
                std::fprintf(
                    f,
                    "\n  ------------------------------------------------------------------------");
                header = true;
            }
            const auto uj = static_cast<std::size_t>(j);
            const double reverse_ft3 =
                uj < ctx.outfall_exports.reverse_m3.size()
                    ? ctx.outfall_exports.reverse_m3[uj] / ucf::FT3_TO_M3_EXACT
                    : 0.0;
            std::fprintf(f, "\n  %-20s %10.2f   %10.2f", ctx.node_names.name_of(j).c_str(),
                         engaged / 3600.0, submerged / 3600.0);
            if (max_stage > -1.0e29)
                std::fprintf(f, "   %10.3f", max_stage * len_ucf);
            else
                std::fprintf(f, "   %10s", "-");
            std::fprintf(f, "    %10.3f", reverse_ft3 * Vcf);
        }
        if (header) {
            WRITE(f, "");
            WRITE(f, "");
        }
    }

    // Coupled Node Blowout Summary: each 2D-coupled node with a sealed lid
    // (SurDepth > 0): how often the lid blew out, when it first did, how long
    // it stayed blown out and its state at the end of the run.
    if (!ctx.coupled_lid_nodes.empty()) {
        static const char* const kLidStates[] = {"-", "SEALED", "BLOWN OUT"};
        WRITE(f, "****************************");
        WRITE(f, "Coupled Node Blowout Summary");
        WRITE(f, "****************************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------");
        std::fprintf(f, "\n  %-20s %10s %10s %14s %10s   %s", "", "Surcharge", "", "First Blowout",
                     "Hours", "State");
        std::fprintf(f, "\n  %-20s %10s %10s %14s %10s   %s", "Node", "Depth", "Blowouts",
                     "days hr:min", "Blown", "at End");
        std::fprintf(f, "\n  %-20s %10s", "", len_word);
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------");
        for (const int n : ctx.coupled_lid_nodes) {
            const auto i = static_cast<std::size_t>(n);
            std::fprintf(f, "\n  %-20s %10.2f %10d", ctx.node_names.name_of(n).c_str(),
                         ctx.nodes.sur_depth[i] * len_ucf, ctx.coupled_blowout_count[i]);
            if (ctx.coupled_first_blowout[i] > 0.0) {
                int days, hrs, mins;
                elapsedToParts(ctx.coupled_first_blowout[i], ctx.options.report_start, days, hrs,
                               mins);
                std::fprintf(f, "    %4d  %02d:%02d", days, hrs, mins);
            } else {
                std::fprintf(f, " %14s", "-");
            }
            std::fprintf(f, " %10.2f   %s", ctx.coupled_time_blown[i] / 3600.0,
                         kLidStates[ctx.lidStateCode(n)]);
        }
        WRITE(f, "");
        WRITE(f, "");
    }

    // Coupled Node Spill Cap Summary (#357): each 2D-coupled node whose 1D -> 2D spill the
    // per-routing-step pond budget cut (hydraulics reference eq. 9-30b): what the exchange law
    // asked for, what the budget withheld, the routing steps it bound and the first of them.
    if (std::any_of(ctx.coupled_spill_withheld.begin(), ctx.coupled_spill_withheld.end(),
                    [](double w) { return w > 0.0; })) {
        WRITE(f, "******************************");
        WRITE(f, "Coupled Node Spill Cap Summary");
        WRITE(f, "******************************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------");
        std::fprintf(f, "\n  %-20s %10s %10s %10s %10s   %s", "", "Volume", "Volume", "Share",
                     "Steps", "First Capped");
        std::fprintf(f, "\n  %-20s %10s %10s %10s %10s   %s", "Node", "Asked", "Withheld",
                     "Withheld", "Capped", "days hr:min");
        std::fprintf(f, "\n  %-20s %10s %10s %10s", "", "m3", "m3", "%");
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------");
        for (std::size_t i = 0; i < ctx.coupled_spill_withheld.size(); ++i) {
            const double withheld = ctx.coupled_spill_withheld[i];
            if (!(withheld > 0.0))
                continue;
            int days, hrs, mins;
            elapsedToParts(ctx.coupled_spill_first_capped[i], ctx.options.report_start, days, hrs,
                           mins);
            std::fprintf(f, "\n  %-20s %10.3f %10.3f %10.1f %10d   %4d  %02d:%02d",
                         ctx.node_names.name_of(static_cast<int>(i)).c_str(),
                         ctx.coupled_spill_asked[i], withheld,
                         100.0 * withheld / ctx.coupled_spill_asked[i],
                         ctx.coupled_spill_capped_steps[i], days, hrs, mins);
        }
        WRITE(f, "");
        WRITE(f, "");
    }

#endif

    // =====================================================================
    // Groundwater Summary — matches legacy writeGroundwater()
    // =====================================================================
    if (runoff_rpt && has_gw && !opt.ignore_groundwater) {
        WRITE(f, "*******************");
        WRITE(f, "Groundwater Summary");
        WRITE(f, "*******************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  -----------------------------------------------------------------------------------------------------"
            "\n                                            Total    Total  Maximum  Average  Average    Final    Final"
            "\n                          Total    Total    Lower  Lateral  Lateral    Upper    Water    Upper    Water"
            "\n                          Infil     Evap  Seepage  Outflow  Outflow   Moist.    Table   Moist.    Table");
        std::fprintf(
            f,
            si_report
                ? "\n  Subcatchment               mm       mm       mm       mm      %3s                 m                 m"
                : "\n  Subcatchment               in       in       in       in      %3s                ft                ft",
            FlowUnitWords[fu]);
        std::fprintf(
            f,
            "\n  -----------------------------------------------------------------------------------------------------");

        for (int j = 0; j < ctx.n_subcatches(); ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.subcatches.gw_aquifer[uj] < 0)
                continue;
            double area_ft2 = ctx.subcatches.area[uj] * landAreaToFt2(fu);
            // Depth columns: ft → in | mm (legacy UCF(RAINDEPTH)); water table: ft → ft | m (UCF(LENGTH)).
            double infil_in = (area_ft2 > 0.0)
                                  ? ctx.subcatches.stat_gw_infil_vol[uj] / area_ft2 * depth_vcf
                                  : 0.0;
            double evap_in = (area_ft2 > 0.0) ? (ctx.subcatches.stat_gw_upper_evap_vol[uj] +
                                                 ctx.subcatches.stat_gw_lower_evap_vol[uj]) /
                                                    area_ft2 * depth_vcf
                                              : 0.0;
            double seep_in = (area_ft2 > 0.0)
                                 ? ctx.subcatches.stat_gw_deep_perc_vol[uj] / area_ft2 * depth_vcf
                                 : 0.0;
            double lat_in =
                (area_ft2 > 0.0) ? ctx.subcatches.stat_gw_flow_vol[uj] / area_ft2 * depth_vcf : 0.0;
            double max_flow = ctx.subcatches.stat_gw_max_flow[uj] * Qcf;
            double seconds = ctx.subcatches.stat_gw_time[uj];
            double avg_theta =
                (seconds > 0.0) ? ctx.subcatches.stat_gw_sum_theta[uj] / seconds : 0.0;
            double avg_depth =
                (seconds > 0.0) ? ctx.subcatches.stat_gw_sum_depth[uj] * len_ucf / seconds : 0.0;
            double fin_theta = ctx.subcatches.stat_gw_final_theta[uj];
            double fin_depth = ctx.subcatches.stat_gw_final_depth[uj] * len_ucf;
            std::fprintf(f, "\n  %-20s %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f",
                         ctx.subcatch_names.name_of(j).c_str(), infil_in, evap_in, seep_in, lat_in,
                         max_flow, avg_theta, avg_depth, fin_theta, fin_depth);
        }
        WRITE(f, "");
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // LID Performance Summary — Gap #66, matches legacy writeLidPerformance()
    // wb_* fields are in ft depth; convert to inches (× 12).
    // Data is copied from LIDGroupSoA to ctx.lid_usage.wb_* in SWMMEngine::report().
    // =====================================================================
    const ReportTable lid_perf = report_tables::lidPerformance(ctx, ctx.lid_usage);
    if (lid_perf.reported) {
        WRITE(f, "********************");
        WRITE(f, "LID Performance Summary");
        WRITE(f, "********************");
        std::fprintf(f, "\n");

        if (lid_perf.rows.empty()) {
            WRITE(f, "");
            WRITE(f, "No LID performance data.");
        } else {
            std::fprintf(f, "\n  -----------------------------------------------------------------"
                            "\n                          Total    Evap   Infil  Surface   Drain"
                            "\n                         Inflow    Loss    Loss    Runoff    Flow");
            std::fprintf(
                f, si_report
                       ? "\n  Control Group    Subcatch      mm      mm      mm       mm      mm"
                       : "\n  Control Group    Subcatch      in      in      in       in      in");
            std::fprintf(f,
                         "\n  -----------------------------------------------------------------");

            for (const ReportRow& r : lid_perf.rows) {
                std::fprintf(f, "\n  %-16s %-12s", r.label.c_str(),
                             ctx.subcatch_names.name_of(r.object_index).c_str());
                std::fprintf(f, " %7.2f %7.2f %7.2f %8.2f %7.2f", r.values[0], r.values[1],
                             r.values[2], r.values[3], r.values[4]);
            }
        }

        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Node Depth Summary — matches legacy writeNodeDepths()
    // =====================================================================
    // legacy statsrpt_writeReport writes the flow-routing tables only when
    // there are links and routing is not ignored (statsrpt.c:117).
    const bool route_rpt = report_tables::routingReported(ctx);
    const ReportTable node_depth = report_tables::nodeDepth(ctx);
    if (node_depth.reported) {
        WRITE(f, "******************");
        WRITE(f, "Node Depth Summary");
        WRITE(f, "******************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  ---------------------------------------------------------------------------------"
            "\n                                 Average  Maximum  Maximum  Time of Max    Reported"
            "\n                                   Depth    Depth      HGL   Occurrence   Max Depth");
        std::fprintf(
            f,
            si_report
                ? "\n  Node                 Type       Meters   Meters   Meters  days hr:min      Meters"
                : "\n  Node                 Type         Feet     Feet     Feet  days hr:min        Feet");
        std::fprintf(
            f,
            "\n  ---------------------------------------------------------------------------------");

        for (const ReportRow& r : node_depth.rows) {
            int days, hrs, mins;
            elapsedToParts(r.date, ctx.options.report_start, days, hrs, mins);

            std::fprintf(f, "\n  %-20s", ctx.node_names.name_of(r.object_index).c_str());
            std::fprintf(f, " %-9s", r.label.c_str());
            std::fprintf(f, " %7.2f  %7.2f  %7.2f  %4d  %02d:%02d  %10.2f", r.values[0],
                         r.values[1], r.values[2], days, hrs, mins, r.values[4]);
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Node Inflow Summary — matches legacy writeNodeFlows()
    // =====================================================================
    const ReportTable node_inflow = report_tables::nodeInflow(ctx);
    if (node_inflow.reported) {
        WRITE(f, "*******************");
        WRITE(f, "Node Inflow Summary");
        WRITE(f, "*******************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  -----------------------------------------------------------------------------------------"
            "------------------------------------"
            "\n                                  Maximum  Maximum                  Lateral       Total        Flow"
            "            Flow   Time-Step"
            "\n                                  Lateral    Total  Time of Max      Inflow      Inflow     Balance"
            "         Balance    Critical"
            "\n                                   Inflow   Inflow   Occurrence      Volume      Volume       Error"
            "    Error Volume        Time"
            "\n  Node                 Type           %3s      %3s  days hr:min    %8s    %8s     Percent"
            "        %8s     Percent"
            "\n  -----------------------------------------------------------------------------------------"
            "------------------------------------",
            FlowUnitWords[fu], FlowUnitWords[fu], vol_word, vol_word, vol_word);

        for (const ReportRow& r : node_inflow.rows) {
            int days, hrs, mins;
            elapsedToParts(r.date, ctx.options.report_start, days, hrs, mins);

            std::fprintf(f, "\n");
            const long row_start = std::ftell(f);
            std::fprintf(f, "  %-20s", ctx.node_names.name_of(r.object_index).c_str());
            std::fprintf(f, " %-9s", r.label.c_str());
            writeFlow(f, fu, r.values[0]);
            writeFlow(f, fu, r.values[1]);
            std::fprintf(f, "  %4d  %02d:%02d", days, hrs, mins);
            std::fprintf(f, "%12.3g", r.values[3]);
            std::fprintf(f, "%12.3g", r.values[4]);
            // Flow balance error: a percent, or below 1 ft3 of outflow the
            // volume difference.
            if (r.shows(5)) {
                writeFixed(f, 12, 3, r.values[5]);
            } else {
                writeFixed(f, 12, 3, r.values[6]);
                std::fprintf(f, " %s", si_report ? "ltr" : "gal");
            }
            // The flow balance error as a volume and the share of time steps the
            // node was Courant critical, for every node (#41).
            padRowTo(f, row_start, 103);
            std::fprintf(f, "%12.3g", r.values[7]);
            writeFixed(f, 12, 2, r.values[8]);
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Node Surcharge Summary — matches legacy writeNodeSurcharge()
    // =====================================================================
    const ReportTable node_surcharge = report_tables::nodeSurcharge(ctx);
    if (node_surcharge.reported) { // DYNWAVE only
        WRITE(f, "**********************");
        WRITE(f, "Node Surcharge Summary");
        WRITE(f, "**********************");

        int n_written = 0;
        for (const ReportRow& r : node_surcharge.rows) {
            if (n_written == 0) {
                WRITE(f, "");
                WRITE(f,
                      "Surcharging occurs when water rises above the top of the highest conduit.");
                std::fprintf(
                    f, "\n  ---------------------------------------------------------------------"
                       "\n                                               Max. Height   Min. Depth"
                       "\n                                   Hours       Above Crown    Below Rim");
                std::fprintf(
                    f,
                    si_report
                        ? "\n  Node                 Type      Surcharged         Meters       Meters"
                        : "\n  Node                 Type      Surcharged           Feet         Feet");
                std::fprintf(
                    f, "\n  ---------------------------------------------------------------------");
                n_written = 1;
            }
            std::fprintf(f, "\n  %-20s", ctx.node_names.name_of(r.object_index).c_str());
            std::fprintf(f, " %-9s", r.label.c_str());
            std::fprintf(f, "  %9.2f      %9.3f    %9.3f", r.values[0], r.values[1], r.values[2]);
        }
        if (n_written == 0) {
            WRITE(f, "");
            WRITE(f, "No nodes were surcharged.");
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Node Flooding Summary — matches legacy writeNodeFlooding()
    // =====================================================================
    const ReportTable node_flooding = report_tables::nodeFlooding(ctx);
    if (node_flooding.reported) {
        WRITE(f, "*********************");
        WRITE(f, "Node Flooding Summary");
        WRITE(f, "*********************");

        if (node_flooding.rows.empty()) {
            WRITE(f, "");
            WRITE(f, "No nodes were flooded.");
        } else {
            std::fprintf(f, "\n");
            std::fprintf(
                f,
                "\n  Flooding refers to all water that overflows a node, whether it ponds or not.");
            std::fprintf(
                f,
                "\n  --------------------------------------------------------------------------"
                "\n                                                             Total   Maximum"
                "\n                                 Maximum   Time of Max       Flood    Ponded"
                "\n                        Hours       Rate    Occurrence      Volume     Depth"
                "\n  Node                 Flooded       %3s   days hr:min    %8s    %6s"
                "\n  --------------------------------------------------------------------------",
                FlowUnitWords[fu], vol_word, len_word);

            for (const ReportRow& r : node_flooding.rows) {
                int days, hrs, mins;
                elapsedToParts(r.date, ctx.options.report_start, days, hrs, mins);

                std::fprintf(f, "\n  %-20s", ctx.node_names.name_of(r.object_index).c_str());
                std::fprintf(f, " %7.2f ", r.values[0]);
                writeFlow(f, fu, r.values[1]);
                std::fprintf(f, "   %4d  %02d:%02d", days, hrs, mins);
                writeFixed(f, 12, 3, r.values[3]);
                std::fprintf(f, " %9.3f", r.values[4]);
            }
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Final per-cell profile is dynamic in size and retains authored layer numbers.
    for (int r = 0; r < ctx.node_subtypes.storages.count(); ++r) {
        const auto& state = ctx.node_subtypes.storages.lid_state[r];
        if (state.cells.empty())
            continue;
        const int n = ctx.node_subtypes.storages.node_idx[r];
        std::fprintf(
            f,
            "\n\n  LID Storage Moisture Profile: %s\n  Layer      Bottom         Top     Moisture\n",
            ctx.node_names.name_of(n).c_str());
        for (const auto& c : state.cells) {
            const double wet =
                std::clamp((ctx.nodes.depth[n] - c.bottom) / (c.top - c.bottom), 0.0, 1.0);
            std::fprintf(f, "  %5d %11.4f %11.4f %12.6f\n", c.layer, c.bottom * len_ucf,
                         c.top * len_ucf, c.theta + (c.porosity - c.theta) * wet);
        }
    }

    // Storage Volume Summary — matches legacy writeStorageVolumes()
    // =====================================================================
    const ReportTable storage_volume = report_tables::storageVolume(ctx);
    if (storage_volume.reported) {
        WRITE(f, "**********************");
        WRITE(f, "Storage Volume Summary");
        WRITE(f, "**********************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------------------------"
            "\n                         Average    Avg   Evap  Exfil     Maximum    Max    Time of Max    Maximum"
            "\n                          Volume   Pcnt   Pcnt   Pcnt      Volume   Pcnt     Occurrence    Outflow");
        std::fprintf(
            f,
            si_report
                // legacy writes the ANSI superscript byte (statsrpt.c:535-537)
                ? "\n  Storage Unit           1000 m\xB3   Full   Loss   Loss     1000 m\xB3   Full    days hr:min        %3s"
                : "\n  Storage Unit          1000 ft\xB3   Full   Loss   Loss    1000 ft\xB3   Full    days hr:min        %3s",
            FlowUnitWords[fu]);
        std::fprintf(
            f,
            "\n  ------------------------------------------------------------------------------------------------");

        for (const ReportRow& r : storage_volume.rows) {
            int days, hrs, mins;
            elapsedToParts(r.date, ctx.options.report_start, days, hrs, mins);

            std::fprintf(f, "\n  %-20s", ctx.node_names.name_of(r.object_index).c_str());
            std::fprintf(f, "%10.3f  %5.1f  %5.1f  %5.1f  %10.3f  %5.1f", r.values[0], r.values[1],
                         r.values[2], r.values[3], r.values[4], r.values[5]);
            std::fprintf(f, "    %4d  %02d:%02d  ", days, hrs, mins);
            writeFlow(f, fu, r.values[7]);
        }
        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Outfall Loading Summary — matches legacy writeOutfallLoads()
    // =====================================================================
    // legacy writeOutfallLoads: only when there are outfalls
    const ReportTable outfall_loading = report_tables::outfallLoading(ctx);
    if (outfall_loading.reported) {
        int np = ctx.n_pollutants();

        WRITE(f, "***********************");
        WRITE(f, "Outfall Loading Summary");
        WRITE(f, "***********************");
        std::fprintf(f, "\n");

        // Top separator
        std::fprintf(f, " \n  -----------------------------------------------------------");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "--------------");

        // Header row 1
        std::fprintf(f, " \n                         Flow       Avg       Max       Total");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "         Total");

        // Header row 2
        std::fprintf(f, " \n                         Freq      Flow      Flow      Volume");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "%14s", ctx.pollutant_names.name_of(p).c_str());

        // Header row 3
        std::fprintf(f, " \n  Outfall Node           Pcnt       %3s       %3s    %8s",
                     FlowUnitWords[fu], FlowUnitWords[fu], vol_word);
        // legacy LoadUnitsWords: lbs | kg, LogN for a count pollutant
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "%14s",
                         ctx.pollutants.units[static_cast<std::size_t>(p)] ==
                                 MassUnits::COUNTS_PER_L
                             ? "LogN"
                             : (si_report ? "kg" : "lbs"));

        // Bottom separator
        std::fprintf(f, " \n  -----------------------------------------------------------");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "--------------");

        for (const ReportRow& r : outfall_loading.rows) {
            if (r.object_index < 0) {
                // System totals
                std::fprintf(f, " \n  -----------------------------------------------------------");
                for (int p = 0; p < np; ++p)
                    std::fprintf(f, "--------------");

                std::fprintf(f, "\n  System              ");
                std::fprintf(f, "%7.2f ", r.values[0]);
                writeFlow(f, fu, r.values[1]);
                std::fprintf(f, " ");
                writeFlow(f, fu, r.values[2]);
                writeFixed(f, 12, 3, r.values[3]);
                for (int p = 0; p < np; ++p)
                    writeFixed(f, 14, 3, r.values[static_cast<std::size_t>(4 + p)]);
                continue;
            }

            std::fprintf(f, "\n  %-20s", ctx.node_names.name_of(r.object_index).c_str());
            std::fprintf(f, "%7.2f", r.values[0]);
            std::fprintf(f, " ");
            writeFlow(f, fu, r.values[1]);
            std::fprintf(f, " ");
            writeFlow(f, fu, r.values[2]);
            writeFixed(f, 12, 3, r.values[3]);
            for (int p = 0; p < np; ++p)
                writeFixed(f, 14, 3, r.values[static_cast<std::size_t>(4 + p)]);
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Link Flow Summary — matches legacy writeLinkFlows()
    // =====================================================================
    const ReportTable link_flow = report_tables::linkFlow(ctx);
    if (link_flow.reported) {
        WRITE(f, "********************");
        WRITE(f, "Link Flow Summary");
        WRITE(f, "********************");
        std::fprintf(f, "\n");
        std::fprintf(
            f,
            "\n  -----------------------------------------------------------------------------"
            "------------------------"
            "\n                                 Maximum  Time of Max   Maximum    Max/    Max/"
            "   Time-Step        Flow"
            "\n                                  |Flow|   Occurrence   |Veloc|    Full    Full"
            "    Critical Instability"
            "\n  Link                 Type          %3s  days hr:min    %6s    Flow   Depth"
            "     Percent       Index"
            "\n  -----------------------------------------------------------------------------"
            "------------------------",
            FlowUnitWords[fu], si_report ? "m/sec" : "ft/sec");

        for (const ReportRow& r : link_flow.rows) {
            int days, hrs, mins;
            elapsedToParts(r.date, ctx.options.report_start, days, hrs, mins);

            // Row layout of legacy writeLinkFlows (statsrpt.c): DUMMY for a
            // link without a cross section, CHANNEL for an IRREGULAR one.
            std::fprintf(f, "\n");
            const long row_start = std::ftell(f);
            std::fprintf(f, "  %-20s", ctx.link_names.name_of(r.object_index).c_str());
            std::fprintf(f, " %-7s ", r.label.c_str());
            writeFlow(f, fu, r.values[0]);
            std::fprintf(f, "  %4d  %02d:%02d", days, hrs, mins);

            // Pumps with a curve print max flow over its largest flow; other
            // pumps and dummy links stop after the time.
            if (r.truncated) {
                if (r.shows(3)) {
                    std::fprintf(f, "          ");
                    std::fprintf(f, "  %6.2f", r.values[3]);
                }
            } else {
                if (r.shows(2)) { // conduits
                    if (r.values[2] > 50.0)
                        std::fprintf(f, "    >50.00");
                    else
                        std::fprintf(f, "   %7.2f", r.values[2]);
                    std::fprintf(f, "  %6.2f", r.values[3]);
                } else {
                    std::fprintf(f, "                  ");
                }

                // Max/full depth; a bottom orifice has no full depth.
                if (r.shows(4))
                    std::fprintf(f, "  %6.2f", r.values[4]);
                else
                    std::fprintf(f, "        ");
            }

            // The share of time steps the link was Courant critical and its flow
            // instability index, for every link (#41).
            padRowTo(f, row_start, 79);
            writeFixed(f, 12, 2, r.values[5]);
            writeFixed(f, 12, 0, r.values[6]);
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Flow Classification Summary — matches legacy writeFlowClass()
    // =====================================================================
    // Dynamic wave only in legacy (FV, a v6 router, keeps the table);
    // fractions of the routed time after the report start.
    const ReportTable flow_class = report_tables::flowClassification(ctx);
    if (flow_class.reported) {
        WRITE(f, "***************************");
        WRITE(f, "Flow Classification Summary");
        WRITE(f, "***************************");
        std::fprintf(
            f,
            "\n\n  -------------------------------------------------------------------------------------"
            "\n                      Adjusted    ---------- Fraction of Time in Flow Class ---------- "
            "\n                       /Actual         Up    Down  Sub   Sup   Up    Down  Norm  Inlet "
            "\n  Conduit               Length    Dry  Dry   Dry   Crit  Crit  Crit  Crit  Ltd   Ctrl  "
            "\n  -------------------------------------------------------------------------------------");

        for (const ReportRow& r : flow_class.rows) {
            std::fprintf(f, "\n  %-20s", ctx.link_names.name_of(r.object_index).c_str());
            std::fprintf(f, "  %6.2f ", r.values[0]);
            // the flow-class fractions, then normal-flow limited and inlet control
            for (std::size_t c = 1; c < r.values.size(); ++c)
                std::fprintf(f, "  %4.2f", r.values[c]);
        }
    }
    WRITE(f, "");

    // =====================================================================
    // Conduit Surcharge Summary — matches legacy writeLinkSurcharge()
    // =====================================================================
    const ReportTable conduit_surcharge = report_tables::conduitSurcharge(ctx);
    if (conduit_surcharge.reported) {
        WRITE(f, "*************************");
        WRITE(f, "Conduit Surcharge Summary");
        WRITE(f, "*************************");
        int n_written = 0;
        for (const ReportRow& r : conduit_surcharge.rows) {
            if (n_written == 0) {
                WRITE(f, "");
                std::fprintf(
                    f,
                    "\n  ----------------------------------------------------------------------------"
                    "\n                                                           Hours        Hours "
                    "\n                         --------- Hours Full --------   Above Full   Capacity"
                    "\n  Conduit                Both Ends  Upstream  Dnstream   Normal Flow   Limited"
                    "\n  ----------------------------------------------------------------------------");
                n_written = 1;
            }
            std::fprintf(f, "\n  %-20s", ctx.link_names.name_of(r.object_index).c_str());
            std::fprintf(f, "    %8.2f  %8.2f  %8.2f  %8.2f     %8.2f", r.values[0], r.values[1],
                         r.values[2], r.values[3], r.values[4]);
        }
        if (n_written == 0) {
            WRITE(f, "");
            WRITE(f, "No conduits were surcharged.");
        }
    }

    WRITE(f, "");
    WRITE(f, "");

    // =====================================================================
    // Pumping Summary — matches legacy writePumpFlows()
    // =====================================================================
    const ReportTable pumping = report_tables::pumping(ctx);
    if (pumping.reported) {
        WRITE(f, "***************");
        WRITE(f, "Pumping Summary");
        WRITE(f, "***************");
        std::fprintf(
            f,
            "\n\n  ---------------------------------------------------------------------------------------------------------"
            "\n                                                  Min       Avg       Max     Total     Power    %% Time Off"
            "\n                        Percent   Number of      Flow      Flow      Flow    Volume     Usage    Pump Curve"
            "\n  Pump                 Utilized   Start-Ups       %3s       %3s       %3s  %8s     Kw-hr    Low   High"
            "\n  ---------------------------------------------------------------------------------------------------------",
            FlowUnitWords[fu], FlowUnitWords[fu], FlowUnitWords[fu], vol_word);

        for (const ReportRow& r : pumping.rows) {
            std::fprintf(f, "\n  %-20s %8.2f  %10d ",
                         ctx.link_names.name_of(r.object_index).c_str(), r.values[0],
                         static_cast<int>(r.values[1]));
            writeFixed(f, 9, 2, r.values[2]);
            std::fprintf(f, " ");
            writeFixed(f, 9, 2, r.values[3]);
            std::fprintf(f, " ");
            writeFixed(f, 9, 2, r.values[4]);
            std::fprintf(f, " ");
            writeFixed(f, 9, 3, r.values[5]);
            std::fprintf(f, " ");
            writeFixed(f, 9, 2, r.values[6]);
            std::fprintf(f, " %6.1f %6.1f", r.values[7], r.values[8]);
        }
        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Street tables — Street Flow Summary (Gap #9) and the Street Inlet Flow
    // Summary (Gap #68). Both are gated the same way the inlet table already
    // was: link reporting on, and something street-related in the model.
    //
    // Street index of a STREET conduit with a built section table: the street
    // it names in links.pump_curve_name, which swmm_street_rename keeps current,
    // as the inlet resolver reads it. The table keeps the street's name from
    // when it was built (#355).
    // =====================================================================
    auto street_of_link = [&ctx](int j) -> int {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.xsect_shape[uj] != XsectShape::STREET_XSECT)
            return -1;
        const int tt = ctx.links.xsect_curve[uj];
        if (tt < 0 || tt >= static_cast<int>(ctx.transect_tables.size()))
            return -1;
        const std::string& sname = ctx.links.pump_curve_name[uj];
        for (int s = 0; s < ctx.streets.count(); ++s) {
            const std::string& a = ctx.streets.names[static_cast<std::size_t>(s)];
            if (a.size() != sname.size())
                continue;
            bool same = true;
            for (std::size_t c = 0; c < a.size(); ++c)
                if (std::tolower(static_cast<unsigned char>(a[c])) !=
                    std::tolower(static_cast<unsigned char>(sname[c]))) {
                    same = false;
                    break;
                }
            if (same)
                return s;
        }
        return -1;
    };

    // ---------------------------------------------------------------------
    // Street Flow Summary — legacy writeStreetStats (inlet.c:1055-1094):
    // peak flow, SWMM's spread (flow width at max depth / sides, clipped to
    // the street's curb-to-crown width) and max depth per STREET conduit.
    // ---------------------------------------------------------------------
    if (route_rpt && ctx.streets.count() > 0) {
        bool header = false;
        const double inv_len = 1.0 / len_ucf; // display → ft (street store is user units)
        for (int j = 0; j < ctx.n_links(); ++j) {
            const int si = street_of_link(j);
            if (si < 0)
                continue;
            const auto uj = static_cast<std::size_t>(j);
            const auto su = static_cast<std::size_t>(si);

            if (!header) {
                WRITE(f, "*******************");
                WRITE(f, "Street Flow Summary");
                WRITE(f, "*******************");
                std::fprintf(f,
                             "\n\n  -------------------------------------------------------"
                             "\n                          Peak   Maximum   Maximum"
                             "\n                          Flow    Spread     Depth"
                             "\n  Street Conduit           %-3s     %-5s     %-5s"
                             "\n  -------------------------------------------------------",
                             FlowUnitWords[fu], si_report ? "m" : "ft", si_report ? "m" : "ft");
                header = true;
            }

            const double max_flow = ctx.links.stat_max_flow[uj];
            const double max_depth = ctx.links.stat_max_filling[uj] * ctx.links.xsect_y_full[uj];

            // SWMM's spread (flow width) at max depth — not HEC-22's, which is
            // based on max flow and cannot see backwater (inlet.c:1077-1089).
            const XSectParams xs = link::buildXSectParams(ctx.links, uj, &ctx.transect_tables);
            const int sides = std::max(ctx.streets.sides[su], 1);
            double max_spread = xsect::getWofY(xs, max_depth) / sides;
            max_spread = std::min(max_spread, ctx.streets.t_crown[su] * inv_len);

            std::fprintf(f, "\n  %-16s %9.3f %9.3f %9.3f", ctx.link_names.name_of(j).c_str(),
                         max_flow * Qcf, max_spread * len_ucf, max_depth * len_ucf);
        }
        if (header) {
            WRITE(f, "");
            WRITE(f, "");
        }
    }

    // ---------------------------------------------------------------------
    // Street Inlet Flow Summary — Gap #68 volumes plus the legacy per-inlet
    // performance columns (inlet.c:1096-1124). Inlet junctions are listed
    // under their node name with a "(node)" marker.
    // Volumes in ft³; convert to 1000 gal: × 7.48052 / 1000
    // ---------------------------------------------------------------------
    if (route_rpt && ctx.inlet_usages.count() > 0) {
        int ni = ctx.inlet_usages.count();
        // Only write if stats arrays are populated
        bool has_stats = (static_cast<int>(ctx.inlet_usages.stat_capture_vol.size()) >= ni);
        const bool has_diag = (ctx.inlet_diag.count() >= ni);

        WRITE(f, "**************************");
        WRITE(f, "Street Inlet Flow Summary");
        WRITE(f, "**************************");

        if (!has_stats) {
            WRITE(f, "");
            WRITE(f, "No inlet statistics available.");
        } else {
            static constexpr double FT3_TO_KGAL = ucf::FT3_TO_GAL / 1000.0;
            std::fprintf(
                f,
                "\n\n  ------------------------------------------------------------------------------------------------------------------------------------------"
                "\n                                                              Peak      Peak       Avg.    Bypass      Back      Peak      Peak      Vol.      Vol."
                "\n                                                              Flow   Capture    Capture      Flow      Flow   Capture    Bypass  Captured  Bypassed"
                "\n  Inlet Location        Inlet Design       Placement  Count     %-3s      Pcnt       Pcnt      Pcnt      Pcnt   / Inlet      %-3s  1000 Gal  1000 Gal"
                "\n  ------------------------------------------------------------------------------------------------------------------------------------------",
                FlowUnitWords[fu], FlowUnitWords[fu]);

            for (int i = 0; i < ni; ++i) {
                auto ui = static_cast<std::size_t>(i);
                int li = ctx.inlet_usages.link_index[i];
                int nh = ctx.inlet_usages.node_host[ui];
                int di = ctx.inlet_usages.design_index[i];

                std::string host_name = "?";
                if (nh >= 0)
                    host_name = ctx.node_names.name_of(nh) + " (node)";
                else if (li >= 0)
                    host_name = ctx.link_names.name_of(li);

                const char* inlet_name =
                    (di >= 0 && di < ctx.inlets.count()) ? ctx.inlets.names[di].c_str() : "?";

                double cap_vol = ctx.inlet_usages.stat_capture_vol[ui];
                double byp_vol = ctx.inlet_usages.stat_bypass_vol[ui];
                // "Peak Flow" is the peak APPROACH flow the inlet saw, like
                // legacy's street maxFlow column (inlet.c:1092); the peak
                // captured flow is the stat_peak_flow fallback only when the
                // solver never ran (no diagnostics block).
                double peak = (has_diag ? ctx.inlet_diag.peak_flow[ui]
                                        : ctx.inlet_usages.stat_peak_flow[ui]) *
                              Qcf;
                double cap_kgal = cap_vol * FT3_TO_KGAL;
                double byp_kgal = byp_vol * FT3_TO_KGAL;

                // Legacy performance block. fp/cp are the legacy period counts
                // divided by 100 so the sums below read out as percentages
                // (inlet.c:1106-1122).
                const char* placement = "ON-GRADE";
                int n_inlets = 1;
                double pfc = 0.0, afc = 0.0, bpf = 0.0, bff = 0.0;
                double peak_cap_per_inlet = 0.0, peak_bypass = 0.0;
                if (has_diag) {
                    const auto& dg = ctx.inlet_diag;
                    placement = (dg.is_sag[ui] != 0) ? "ON-SAG  " : "ON-GRADE";
                    n_inlets = std::max(dg.num_inlets[ui], 1);
                    const double fp = dg.flow_periods[ui] / 100.0;
                    if (fp > 0.0) {
                        const double cp = dg.capture_periods[ui] / 100.0;
                        pfc = dg.peak_flow_capture[ui];
                        if (cp > 0.0) {
                            afc = dg.avg_flow_capture[ui] / cp;
                            bpf = dg.bypass_freq[ui] / cp;
                        }
                        bff = dg.backflow_periods[ui] / fp;

                        // Peak capture per inlet / peak bypass are scaled off
                        // the approach conduit's peak flow (the host link, or
                        // the inlet junction's approach conduit).
                        const int hl = (li >= 0) ? li : dg.up_link[ui];
                        if (hl >= 0 && hl < ctx.n_links()) {
                            const auto uh = static_cast<std::size_t>(hl);
                            const double max_flow = ctx.links.stat_max_flow[uh];
                            const int si = street_of_link(hl);
                            const int sides =
                                (si >= 0)
                                    ? std::max(ctx.streets.sides[static_cast<std::size_t>(si)], 1)
                                    : 1;
                            peak_cap_per_inlet = (max_flow / sides) * Qcf * 0.01 * pfc / n_inlets;
                            peak_bypass = max_flow * Qcf * 0.01 * (100.0 - pfc);
                        }
                    }
                }

                std::fprintf(
                    f,
                    "\n  %-20s  %-16s   %-9s  %5d  %8.3f  %8.2f  %9.2f  %8.2f  %8.2f  %8.3f  %8.3f  %8.3f  %8.3f",
                    host_name.c_str(), inlet_name, placement, n_inlets, peak, pfc, afc, bpf, bff,
                    peak_cap_per_inlet, peak_bypass, cap_kgal, byp_kgal);
            }
        }
        WRITE(f, "");
        WRITE(f, "");
    }

    // =====================================================================
    // Link Pollutant Load Summary — Gap #64, matches legacy writeLinkLoads()
    // stat_total_load is in ft³ × concentration; legacy prints totalLoad ×
    // LperFT3 × Pollut.mcf: lbs (US) or kg (SI), and LOG10 of the count for a
    // count pollutant.
    // =====================================================================
    if (route_rpt && ctx.n_pollutants() > 0 && !opt.ignore_quality) {
        int nl = ctx.n_links();
        int np = ctx.n_pollutants();
        // Per-pollutant unit and conversion
        std::vector<double> mass_cf(static_cast<std::size_t>(np));
        std::vector<const char*> unit_str(static_cast<std::size_t>(np));
        for (int p = 0; p < np; ++p) {
            auto up = static_cast<std::size_t>(p);
            MassUnits mu =
                (up < ctx.pollutants.units.size()) ? ctx.pollutants.units[up] : MassUnits::MG_PER_L;
            unit_str[up] = (mu == MassUnits::COUNTS_PER_L) ? "LogN" : load_word;
            mass_cf[up] = ucf::FT3_TO_L * ((mu == MassUnits::MG_PER_L)   ? cont_mass
                                           : (mu == MassUnits::UG_PER_L) ? cont_mass / 1000.0
                                                                         : 1.0);
        }

        WRITE(f, "***************************");
        WRITE(f, "Link Pollutant Load Summary");
        WRITE(f, "***************************");
        std::fprintf(f, "\n");

        // Separator and header
        std::fprintf(f, " \n  ----------------------------------");
        for (int p = 1; p < np; ++p)
            std::fprintf(f, "--------------");
        std::fprintf(f, " \n                                ");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "%14s", ctx.pollutant_names.name_of(p).c_str());
        std::fprintf(f, " \n  Link                          ");
        for (int p = 0; p < np; ++p)
            std::fprintf(f, "%14s", unit_str[static_cast<std::size_t>(p)]);
        std::fprintf(f, " \n  ----------------------------------");
        for (int p = 1; p < np; ++p)
            std::fprintf(f, "--------------");

        for (int j = 0; j < nl; ++j) {
            auto uj = static_cast<std::size_t>(j);
            std::fprintf(f, "\n  %-30s", ctx.link_names.name_of(j).c_str());
            for (int p = 0; p < np; ++p) {
                auto up = static_cast<std::size_t>(p);
                auto idx = uj * static_cast<std::size_t>(np) + up;
                double x =
                    ((idx < ctx.links.stat_total_load.size()) ? ctx.links.stat_total_load[idx]
                                                              : 0.0) *
                    mass_cf[up];
                if (isCount(p) && x != 0.0)
                    x = std::log10(std::fabs(x)); // the net load can be negative
                writeFixed(f, 14, 3, x);
            }
        }

        WRITE(f, "");
        WRITE(f, "");
    }
}

// ---------------------------------------------------------------------------
// write_timing — analysis timing section
// ---------------------------------------------------------------------------

void DefaultReportPlugin::write_timing(std::FILE* f, const SimulationContext& ctx) {
    // =====================================================================
    // Analysis Timing — matches legacy report_writeSysTime()
    //
    // The start of the window is ctx.wall_start, stamped by
    // SWMMEngine::open() before input parsing, mirroring legacy where
    // report_writeLogo() takes SysTime ahead of project_readInput(). Elapsed
    // time therefore covers parse + validation + initialization + routing,
    // not just routing.
    // =====================================================================
    {
        char begin_str[64] = "";
        char end_str[64] = "";

        std::time_t wall_end;
        std::time(&wall_end);

        // A zero wall_start means open() never ran (e.g. the plugin was
        // driven directly). Fall back to the end time so the section reports
        // "< 1 sec" rather than seconds-since-the-epoch.
        std::time_t wall_start = (ctx.wall_start != 0) ? ctx.wall_start : wall_end;

        // The text ctime() gives ("Sun Nov 29 14:05:09 2026"), built from a
        // reentrant localtime so engines on other threads do not share
        // ctime's static buffer. Names are fixed, as in ctime, not localized.
        const auto stamp = [](std::time_t t, char* out, std::size_t n) {
            static const char* const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
            static const char* const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            std::tm tm{};
#ifdef _WIN32
            if (localtime_s(&tm, &t) != 0)
                return;
#else
            if (!localtime_r(&t, &tm))
                return;
#endif
            std::snprintf(out, n, "%s %s %2d %02d:%02d:%02d %d", days[tm.tm_wday],
                          months[tm.tm_mon], tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                          tm.tm_year + 1900);
        };
        stamp(wall_start, begin_str, sizeof(begin_str));
        stamp(wall_end, end_str, sizeof(end_str));

        std::fprintf(f, "\n\n  Analysis begun on:  %s", begin_str);
        std::fprintf(f, "\n  Analysis ended on:  %s", end_str);
        std::fprintf(f, "\n  Total elapsed time: ");

        double elapsed_secs = std::difftime(wall_end, wall_start);
        if (elapsed_secs < 1.0) {
            std::fprintf(f, "< 1 sec");
        } else {
            // Legacy rolls whole days into a "d." prefix ahead of hh:mm:ss.
            long es = static_cast<long>(elapsed_secs);
            long days = es / constants::SEC_PER_DAY_INT;
            long rem = es % constants::SEC_PER_DAY_INT;
            if (days > 0)
                std::fprintf(f, "%ld.", days);
            std::fprintf(f, "%02ld:%02ld:%02ld", rem / 3600L, (rem % 3600L) / 60L, rem % 60L);
        }
        std::fprintf(f, "\n");
    }
}

} /* namespace openswmm */
