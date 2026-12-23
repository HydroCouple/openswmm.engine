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
 * @file      PostParseResolver.cpp
 * @brief     Post-parse cross-reference resolution.
 * @see PostParseResolver.hpp
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "PostParseResolver.hpp"
#include "../hydrology/LidNode.hpp"
#include "core/FileIO.hpp" // issue #7: UTF-8 paths on Windows

#include <array>
#include "MultiColumnSeriesFile.hpp"
#include "../core/Constants.hpp"
#include "../core/ErrorCodes.hpp"
#include "../core/PathResolver.hpp"
#include "../core/PerfTimers.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/ThreadInfo.hpp"
#include "../core/DateTime.hpp"
#include "../core/UnitConversion.hpp"
#include "../hydraulics/xsect_tables.hpp"
#include "../hydraulics/XSectBatch.hpp"
#include "../hydraulics/LegacyShapeBoundary.hpp"
#include "../hydraulics/Link.hpp"
#include "../hydraulics/Node.hpp"
#include "../hydraulics/Street.hpp"
#include "../hydraulics/ForceMain.hpp"
#include "../edit/VirtualJunctionOps.hpp"
#include "../transport/MsxInitialQuality.hpp" // U2: [INITIAL_QUALITY] MSX rows
#include "Tokenizer.hpp"                      // U2: [INITIAL_QUALITY] FILE rows
#include "InputParseUtils.hpp"
#include <fstream>
#include <system_error>

#ifdef OPENSWMM_HAS_2D
// SolverOptions2D is only forward-declared in SimulationContext.hpp; the full
// definition is needed to resolve its mesh_file / output_file slots.
#include "../2d/data/SolverOptions2D.hpp"
#include "../2d/data/MeshData.hpp"
#endif
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace {
/// Geom1 of a POLYGON row as a scale in feet: 0/unset means "no scale given",
/// taken as 1.0 rather than collapsing the section to zero size.
double polygon_scale_ft(double geom1, double ucf_len) {
    return (geom1 > 0.0 ? geom1 : 1.0) / ucf_len;
}
} // namespace

namespace openswmm::input {

namespace {

// legacy link.c getOffsetHeight (link.c:493-506): converts an ELEVATION offset
// to a height above the node invert. A MISSING offset — what a '*' token
// stores — means "sit on the node invert"; a small negative drop is silently
// clamped, and only a drop deeper than MIN_DELTA_Z earns WARNING 03.
/**
 * @brief Convert a legacy absolute link offset elevation into nonnegative height.
 *
 * Does not reject nonfinite values; NaN falls through to warning/zero. Warning allocation can
 * throw; no link storage is directly changed.
 *
 * @param[in] offset Authored/resolved offset elevation in the same length unit as invert_elev;
 *     <=MISSING means absent.
 * @param[in] invert_elev Node invert elevation in matching native length units.
 * @param[in,out] ctx Borrowed context receiving WARN_NEGATIVE_OFFSET when difference<-MIN_DELTA_Z.
 * @param[in] link_name Borrowed link ID copied into an emitted warning.
 * @return offset-invert_elev when nonnegative, otherwise0 including missing and small negative
 *     tolerance.
 */
double legacyOffsetHeight(double offset, double invert_elev, SimulationContext& ctx,
                          const std::string& link_name) {
    if (offset <= constants::MISSING)
        return 0.0;
    offset -= invert_elev;
    if (offset >= 0.0)
        return offset;
    if (offset >= -constants::MIN_DELTA_Z)
        return 0.0;
    ctx.warnings.push_back(format_warning(WARN_NEGATIVE_OFFSET, link_name));
    return 0.0;
}

} // namespace

using openswmm::format_error;
using openswmm::format_warning;

namespace {

/// Why link @p uj's POLYGON row names no usable XPOLYGON curve, as the detail of an
/// ERR_XSECT message; empty when it does, with @p ci the curve's table index.
std::string polygon_curve_problem(const openswmm::SimulationContext& ctx, std::size_t uj, int& ci) {
    const auto& cname = ctx.links.pump_curve_name[uj];
    ci = -1;
    if (cname.empty())
        return "(POLYGON names no XPOLYGON curve)";
    ci = ctx.find_curve(cname);
    if (ci < 0 || ci >= static_cast<int>(ctx.tables.tables.size()))
        return "(XPOLYGON curve " + cname + " is not defined)";
    const auto& tbl = ctx.tables.tables[static_cast<std::size_t>(ci)];
    if (tbl.type != openswmm::TableType::CURVE_XPOLYGON)
        return "(curve " + cname + " is not an XPOLYGON curve)";
    if (tbl.x.size() < 3)
        return "(XPOLYGON curve " + cname + " has fewer than 3 vertices)";
    return {};
}

/// "(Link C0: SELF_INTERSECTING, chords 0 and 2 cross)" and the like: a boundary or
/// compile code with the element it names, as the detail of an ERR_CURVE_SEQUENCE message.
std::string boundary_problem(const openswmm::SimulationContext& ctx, int j, int code, int element,
                             int partner) {
    const char* name = openswmm::xsboundary::boundaryErrorName(code);
    std::string s = "(Link " + ctx.link_names.name_of(j) + ": " +
                    (name ? std::string(name) : "code " + std::to_string(code));
    if (code == static_cast<int>(openswmm::xsboundary::BoundaryError::SELF_INTERSECTING) &&
        element >= 0)
        s += ", chords " + std::to_string(element) + " and " + std::to_string(partner) + " cross";
    else if (element >= 0)
        s += " at vertex " + std::to_string(element);
    else if (code == 5) // the compiler's PIECES_EXHAUSTED
        s += ", more than " + std::to_string(openswmm::chebsec::kMaxPieces) + " pieces needed";
    return s + ")";
}

/// A distinct cross section, built and compiled before the loop that assigns it to links.
struct PendingSection {
    std::vector<openswmm::xsboundary::BElem> elems;
    bool is_open = false;
    int boundary_rc = 0;        ///< nonzero: no boundary, so nothing was compiled
    int bad = -1, partner = -1; ///< the vertices a POLYGON boundary's code names
    int rc = 0;                 ///< compile()'s code
    openswmm::chebsec::ChebSection cs;
    std::exception_ptr thrown; ///< what compile() threw, rethrown on the calling thread
};

/// Compiles every pending section that has a boundary. Each result depends only on its own
/// boundary, and compile() keeps nothing between calls, so the results do not depend on the
/// number of threads; the callers still assign sections and report problems in link order.
/// The team is threadinfo::sectionCompileThreads(): half of the cores at the default THREADS
/// 1, a larger THREADS as given, never more than the sections. A section compile() refuses
/// keeps only its code: its working stores are released, since a refused section is never
/// used. What compile() throws (std::bad_alloc) is rethrown here, the first in section order,
/// as the serial loop it replaces would have let it out.
void compile_pending(const std::vector<PendingSection*>& pending, int option_threads) {
    const int n = static_cast<int>(pending.size());
    const int threads = openswmm::threadinfo::sectionCompileThreads(option_threads, n);
    (void)threads;
#pragma omp parallel for schedule(dynamic, 1) num_threads(threads) if (threads > 1)
    for (int k = 0; k < n; ++k) {
        PendingSection& ps = *pending[static_cast<std::size_t>(k)];
        if (ps.boundary_rc != 0)
            continue;
        try {
            ps.rc = openswmm::chebsec::compile(ps.cs, ps.elems.data(),
                                               static_cast<int>(ps.elems.size()), ps.is_open);
            if (ps.rc != 0)
                ps.cs = openswmm::chebsec::ChebSection{};
        } catch (...) {
            ps.thrown = std::current_exception();
        }
    }
    for (const PendingSection* ps : pending)
        if (ps->thrown)
            std::rethrow_exception(ps->thrown);
}

/// A POLYGON link's boundary from its curve @p ci: the curve's coordinates times the link's
/// scale, its bulges as they are (a bulge, tan(theta/4), does not scale).
void build_polygon_boundary(const openswmm::SimulationContext& ctx, std::size_t uj, int ci,
                            PendingSection& ps) {
    const auto& tbl = ctx.tables.tables[static_cast<std::size_t>(ci)];
    const int us = openswmm::ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double scale =
        polygon_scale_ft(ctx.links.xsect_geom1[uj],
                         openswmm::ucf::Ucf[openswmm::ucf::LENGTH][static_cast<std::size_t>(us)]);
    ps.is_open = ctx.links.xsect_geom2[uj] != 0.0;
    std::vector<double> px(tbl.x.size()), py(tbl.y.size());
    for (std::size_t i = 0; i < tbl.x.size(); ++i) {
        px[i] = tbl.x[i] * scale;
        py[i] = tbl.y[i] * scale;
    }
    const double* bulge_ptr = tbl.bulge.empty() ? nullptr : tbl.bulge.data();
    ps.boundary_rc = openswmm::xsboundary::fromArcSpec(px.data(), py.data(), bulge_ptr,
                                                       static_cast<int>(px.size()), ps.elems,
                                                       &ps.bad, &ps.partner);
}

/// Gives POLYGON link @p j the section in @p ps: 2 with @p error set when its boundary or
/// compile failed, leaving @p ps as it was; else 0, with the section moved into a slot.
int install_polygon_section(openswmm::SimulationContext& ctx, int j, PendingSection& ps,
                            std::string* error) {
    if (ps.boundary_rc != 0 || ps.rc != 0) {
        if (error)
            *error = ps.boundary_rc != 0
                         ? boundary_problem(ctx, j, ps.boundary_rc, ps.bad, ps.partner)
                         : boundary_problem(ctx, j, ps.rc, -1, -1);
        return 2;
    }
    // Parse time appends; swmm_link_set_xsect on an opened model has just
    // released the link's slot, which comes straight back here.
    const auto uj = static_cast<std::size_t>(j);
    const int cheb_idx = openswmm::input::take_cheb_slot(ctx, j, /*reuse_own=*/true);
    auto& cs = ctx.cheb_sections[static_cast<std::size_t>(cheb_idx)];
    cs = std::move(ps.cs);
    ctx.cheb_boundaries[static_cast<std::size_t>(cheb_idx)] = std::move(ps.elems);

    ctx.links.xsect_y_full[uj] = cs.y_full;
    ctx.links.xsect_a_full[uj] = cs.a_full;
    ctx.links.xsect_r_full[uj] = cs.r_full;
    ctx.links.xsect_w_max[uj] = cs.w_max;
    ctx.links.xsect_s_full[uj] = cs.s_full;
    ctx.links.xsect_s_max[uj] = cs.s_max;
    ctx.links.xsect_yw_max[uj] = cs.yw_max;
    ctx.links.xsect_cheb_idx[uj] = cheb_idx;
    return 0;
}

} // namespace
using openswmm::ERR_TRANSECT_MANNING;
using openswmm::WarnCode;
using openswmm::WARN_NEGATIVE_OFFSET;
using openswmm::WARN_MIN_ELEV_DROP;
using openswmm::WARN_REGULATOR_CREST_LOW;
using openswmm::WARN_MAX_DEPTH_INCREASED;
using openswmm::WARN_LINK_ABOVE_STORAGE;
using openswmm::WARN_INLET_REMOVED;
using openswmm::WARN_REPORT_OBJECT_UNDEFINED;

// -------------------------------------------------------------------------
// Load external FILE timeseries from disk
// -------------------------------------------------------------------------
// Parses standard SWMM timeseries .dat files with format:
//   ;;comments
//   MM/DD/YYYY  H:MM  value
//   MM/DD/YYYY  H:MM  value
//   ...
// Fields may be tab or space delimited.
//
// Multi-column files (CSV/TSV/TSF, optionally referenced as "path:column")
// are routed through the shared MultiColumnSeriesFile parse-once cache
// instead — see load_external_timeseries_files below.
// -------------------------------------------------------------------------
// -------------------------------------------------------------------------
// Slice IO-3: resolve every external-file slot's `original` token against
// the .inp directory, populating `.absolute` for downstream callers
// (engine `fopen` paths, the GUI's relative-path display, future
// `IoPortabilityNormalizer` pre-save pass).
//
// `original` is left untouched — InpWriter consumes it verbatim today;
// Slice IO-4 will rebase it against the destination directory at write
// time.
//
// Convention: for tokens that carry a non-path decorator (the
// `path:column` form used by file-backed timeseries), the decorator is
// preserved in `.absolute` too — `.absolute` is "the same token, made
// absolute", not "the fopen-ready file path". Consumers that need to
// open the file (e.g. `load_external_timeseries_files` below) strip the
// decorator the same way they did before this slice.
// -------------------------------------------------------------------------
void resolve_external_file_slots(SimulationContext& ctx, const std::string& anchor_dir) {
    auto resolve = [&](FilePathPair& slot) {
        if (slot.original.empty()) {
            slot.absolute.clear();
            return;
        }
        // Content embedded in a GeoPackage was already written to a scratch
        // file by the reader, which bound "<gpkg:...>" here with that file as
        // `.absolute`. The sentinel is not a path; anchoring it would replace
        // the scratch file with "<dir>/<gpkg:...>" and the open would fail.
        if (slot.original.rfind("<gpkg:", 0) == 0 && !slot.absolute.empty())
            return;
        slot.absolute = openswmm::io::resolveRelative(slot.original, anchor_dir);
    };

    auto& f = ctx.files;
    resolve(f.rainfall_path);
    resolve(f.runoff_path);
    resolve(f.rdii_path);
    resolve(f.inflows_path);
    resolve(f.outflows_path);
    resolve(f.hotstart_use_path);
    for (auto& save : f.hotstart_saves)
        resolve(save.path);
    resolve(ctx.restart.source_file);
    resolve(ctx.restart.record_file);

    for (auto& gfp : ctx.gages.file_path)
        resolve(gfp);

    resolve(ctx.options.temp_file);
    resolve(ctx.snowpacks.config.met_file);

    for (auto& tbl : ctx.tables.tables) {
        if (tbl.type != TableType::TIMESERIES)
            continue;
        resolve(tbl.file_path);
    }

    for (auto& rpt : ctx.lid_usage.rpt_file)
        resolve(rpt);

    // 2D slots live behind a non-owning pointer wired by SWMMEngine's
    // constructor, so it is non-null well before parsing — but a
    // SimulationContext built standalone (unit tests, programmatic models)
    // leaves it null. Without these two the external mesh reference could not
    // be re-anchored on Save-As: the writer only ever saw a bare relative
    // token with no way to tell what it was relative TO.
#ifdef OPENSWMM_HAS_2D
    if (ctx.twod_io.options) {
        resolve(ctx.twod_io.options->mesh_file);
        resolve(ctx.twod_io.options->output_file);
    }
#endif
}

/**
 * @brief Append external FILE-series samples into their in-memory execution tables.
 *
 * Processes TIMESERIES with authored FILE paths; shared multi-column parse is chosen by :column or
 * detected content, otherwise legacy date/time text is scanned with a 256-byte line buffer. Retains
 * canonical FILE token. Missing/unreadable/no-column/no-data cases append errors; earlier
 * series/rows remain. Multi-column NaNs skip, text values require full numeric parse; no full
 * finite/monotonic validation or clearing of preexisting x/y. Caller normally invokes once after
 * path resolution; reload would append again.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 * @param[in] inp_dir Input-directory fallback anchor when file_path has no cached absolute
 *     resolution.
 * @param[in,out] file_cache Borrowed per-resolution cache shared by gages and time-series
 *     consumers; parsed file objects remain cache-owned.
 */
/** @brief The section a link of type @p type is defined in (where its row errors belong). */
static const char* link_section(LinkType type) {
    switch (type) {
    case LinkType::PUMP:
        return "PUMPS";
    case LinkType::ORIFICE:
        return "ORIFICES";
    case LinkType::WEIR:
        return "WEIRS";
    case LinkType::OUTLET:
        return "OUTLETS";
    default:
        return "CONDUITS";
    }
}

static void load_external_timeseries_files(SimulationContext& ctx, const std::string& inp_dir,
                                           MultiColumnFileCache& file_cache) {
    for (std::size_t t = 0; t < ctx.tables.tables.size(); ++t) {
        auto& tbl = ctx.tables.tables[t];
        if (tbl.type != TableType::TIMESERIES)
            continue;

        // TablesHandler stores the FILE token (path, optionally with a
        // `:column` suffix) verbatim in Table::file_path.original. An
        // empty value means the series is inline, not file-backed.
        if (tbl.file_path.empty())
            continue;

        // Slice IO-3: resolve_external_file_slots() has already filled
        // .absolute from .original against the .inp directory. Prefer
        // the cached resolution; fall back to inline resolution for
        // callers that built the model programmatically and never ran
        // the resolver pass.
        std::string file_path;
        if (!tbl.file_path.absolute.empty()) {
            file_path = tbl.file_path.absolute; // already anchored to the .inp dir
        } else {
            file_path = tbl.file_path.str();
            // Resolve relative paths against INP file directory (legacy
            // fallback path — kept so a fresh programmatic Table still loads
            // even without the resolver pass). Applies only to the verbatim
            // token: .absolute is already anchored, and prepending inp_dir a
            // second time broke cwd-relative opens.
            if (!file_path.empty() && file_path[0] != '/' && file_path[0] != '\\') {
                if (!inp_dir.empty())
                    file_path = inp_dir + "/" + file_path;
            }
        }

        // Split the optional :column suffix (e.g. "path.csv:ColName") with the
        // SHARED rule the gage reader uses (MultiColumnSeriesFile.hpp): last
        // colon, ignoring a drive letter and any colon that belongs to a
        // directory name. Both consumers must derive the same path or they key
        // the cache differently and the file is read twice.
        std::string col_name;
        {
            std::string path_only;
            split_series_file_token(file_path, path_only, col_name);
            file_path = path_only;
        }

        // Multi-column route: an explicit `:column` selector, or a file
        // whose first content line reads as a header (CSV/TSV/TSF), goes
        // through the shared parse-once cache so a file referenced by many
        // series — and by rain gages — is read from disk exactly once per
        // resolve pass. Plain `date time value` files keep the legacy
        // whitespace path below.
        if (!col_name.empty() || looks_like_multicolumn_series_file(file_path)) {
            std::vector<std::string> file_errors;
            SeriesFileStatus st = SeriesFileStatus::OK;
            const ParsedSeriesFile* pf = file_cache.get_or_parse(file_path, file_errors, &st);
            if (!pf && st == SeriesFileStatus::OPEN_FAILED) {
                // Same final fallback the legacy fopen chain had: the
                // verbatim token (minus any :column suffix) relative to the
                // current working directory.
                std::string verbatim, vcol;
                split_series_file_token(tbl.file_path.str(), verbatim, vcol);
                if (verbatim != file_path)
                    pf = file_cache.get_or_parse(verbatim, file_errors, &st);
            }
            if (!pf) {
                // Loud, not silent: an unreadable FILE series previously
                // loaded as empty and read 0.0 at every lookup.
                ctx.validation_errors.emplace_back(SimulationContext::ValidationStage::TABLES,
                                                   format_error(st == SeriesFileStatus::OPEN_FAILED
                                                                    ? openswmm::ERR_TABLE_FILE_OPEN
                                                                    : openswmm::ERR_TABLE_FILE_READ,
                                                                tbl.id));
                continue;
            }
            const int col = col_name.empty() ? pf->first_data_column() : pf->find_column(col_name);
            if (col < 0) {
                ctx.validation_errors.emplace_back(
                    SimulationContext::ValidationStage::TABLES,
                    format_error(openswmm::ERR_TABLE_FILE_READ, tbl.id,
                                 "column \"" + col_name + "\" not found in " + file_path));
                continue;
            }
            const auto& vals = pf->columns[static_cast<std::size_t>(col)];
            tbl.x.reserve(pf->dates.size());
            tbl.y.reserve(pf->dates.size());
            for (std::size_t i = 0; i < pf->dates.size(); ++i) {
                if (std::isnan(vals[i]))
                    continue; // missing/unreadable cell
                tbl.x.push_back(pf->dates[i]);
                tbl.y.push_back(vals[i]);
            }
            if (tbl.x.empty()) {
                ctx.validation_errors.emplace_back(
                    SimulationContext::ValidationStage::TABLES,
                    format_error(openswmm::ERR_TABLE_FILE_READ, tbl.id, file_path));
                continue;
            }
            tbl.x.shrink_to_fit();
            tbl.y.shrink_to_fit();
            // file_path is intentionally retained (see the note at the end
            // of the legacy path below).
            continue;
        }

        // Open the file
        FILE* fp = openswmm::io::fopen_utf8(file_path, "r");
        if (!fp) {
            // Try the verbatim token as a final fallback (covers absolute
            // paths and same-cwd cases when inp_dir was empty).
            fp = openswmm::io::fopen_utf8(tbl.file_path, "r");
            if (!fp) {
                // Was a silent skip; legacy reports ERROR 361 and fails the
                // open, so match it — an unloadable series otherwise reads
                // as 0.0 everywhere with a clean-looking report.
                ctx.validation_errors.emplace_back(
                    SimulationContext::ValidationStage::TABLES,
                    format_error(openswmm::ERR_TABLE_FILE_OPEN, tbl.id));
                continue;
            }
        }

        // Reserve from the file's actual size rather than a flat 100k rows.
        // The old constant committed 1.6 MB per FILE-backed series before
        // reading a byte — on a model with hundreds of small rain files that
        // is hundreds of megabytes of untouched pages, and on a genuinely
        // large file it was too small anyway. ~24 bytes per "date time value"
        // row is a deliberate under-estimate: geometric growth handles the
        // remainder, whereas over-reserving cannot be given back.
        {
            std::error_code ec;
            // utf8_path, not the implicit std::string -> path conversion: the
            // open above already went through fopen_utf8, so a bare string
            // here failed on a non-ASCII path and silently fell back to the
            // 1024-row guess for a file we know the size of (issue #7).
            const auto bytes = std::filesystem::file_size(openswmm::io::utf8_path(file_path), ec);
            std::size_t rows = ec ? std::size_t{1024} : static_cast<std::size_t>(bytes) / 24u + 16u;
            rows = std::min<std::size_t>(rows, 2000000u);
            tbl.x.reserve(rows);
            tbl.y.reserve(rows);
        }

        // Row grammar — mirror legacy table_parseFileLine() (table.c:838).
        // Tokens split on space/tab/CR/LF/comma (legacy TBLSEPSTR); a first
        // token starting with ';' is a comment. A row is either
        //   date time value   — date M/D/Y with '/' or '-' separators,
        //                       numeric or 3-letter month name (DateFormat
        //                       is pinned M_D_Y at open, legacy swmm5.c:647)
        //   time value        — date carried from the last dated row
        // and the time token is decimal HOURS when it is entirely numeric,
        // else H:MM[:SS] (legacy datetime_strToTime). Rows before the first
        // dated row are elapsed times anchored at the simulation START
        // DATETIME: legacy input.c:176 seeds every series' lastDate with
        // StartDate + StartTime, and options are already parsed when this
        // loader runs, so the anchor is applied directly here (the rows are
        // stored absolute; the resolver's inline relative-row offset pass
        // does not apply to them). The previous parser accepted ONLY
        // "M/D/Y H:MM value" rows, so every elapsed-time or decimal-hour
        // legacy file loaded zero rows and failed the open with ERROR 363.
        double last_date = ctx.options.start_date; // date carried across rows

        auto next_tok = [](char*& p) -> char* {
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',')
                ++p;
            if (*p == '\0')
                return nullptr;
            char* start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != ',')
                ++p;
            if (*p) {
                *p = '\0';
                ++p;
            }
            return start;
        };

        auto parse_file_date = [](const char* s, double& d_out) -> bool {
            if (!std::strchr(s, '/') && !std::strchr(s, '-'))
                return false;
            unsigned m = 0, d = 0, y = 0;
            char sep1 = 0, sep2 = 0;
            if (std::sscanf(s, "%u%c%u%c%u", &m, &sep1, &d, &sep2, &y) < 5) {
                char mon[4] = {};
                if (std::sscanf(s, "%3[A-Za-z]%c%u%c%u", mon, &sep1, &d, &sep2, &y) < 5)
                    return false;
                static const char* kMonths[12] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                                  "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
                m = 0;
                for (unsigned i = 0; i < 12; ++i) {
                    if (std::toupper(static_cast<unsigned char>(mon[0])) == kMonths[i][0] &&
                        std::toupper(static_cast<unsigned char>(mon[1])) == kMonths[i][1] &&
                        std::toupper(static_cast<unsigned char>(mon[2])) == kMonths[i][2]) {
                        m = i + 1;
                        break;
                    }
                }
                if (m == 0)
                    return false;
            }
            const double enc =
                datetime::encodeDate(static_cast<int>(y), static_cast<int>(m), static_cast<int>(d));
            if (enc == -static_cast<double>(datetime::DateDelta))
                return false;
            d_out = enc;
            return true;
        };

        auto parse_file_time = [](const char* s, double& t_out) -> bool {
            char* endp = nullptr;
            const double hrs = std::strtod(s, &endp);
            if (endp && *endp == '\0') { // decimal hours
                t_out = hrs / 24.0;
                return true;
            }
            int hr = 0, min = 0, sec = 0;
            if (std::sscanf(s, "%d:%d:%d", &hr, &min, &sec) < 1)
                return false;
            if (hr < 0 || min < 0 || sec < 0)
                return false;
            t_out = datetime::encodeTime(hr, min, sec);
            return true;
        };

        char line[256];
        while (std::fgets(line, sizeof(line), fp)) {
            char* p = line;
            char* s1 = next_tok(p);
            if (!s1 || *s1 == ';')
                continue; // blank line or comment
            char* s2 = next_tok(p);
            char* s3 = next_tok(p); // extra tokens ignored

            const char* time_tok;
            const char* value_tok;
            double d = 0.0;
            if (s3) { // date  time  value
                if (!parse_file_date(s1, d))
                    continue;
                last_date = d;
                time_tok = s2;
                value_tok = s3;
            } else if (s2) { // time  value
                d = last_date;
                time_tok = s1;
                value_tok = s2;
            } else {
                continue;
            }

            double t = 0.0;
            if (!parse_file_time(time_tok, t))
                continue;
            char* endp = nullptr;
            const double value = std::strtod(value_tok, &endp);
            if (endp == value_tok || *endp != '\0')
                continue;

            tbl.x.push_back(d + t);
            tbl.y.push_back(value);
        }
        std::fclose(fp);

        // Loud, not silent: a file that opened but yielded no parseable
        // rows (wrong delimiter, wrong format) previously produced an
        // empty series that read as 0.0 at every lookup.
        if (tbl.x.empty()) {
            ctx.validation_errors.emplace_back(
                SimulationContext::ValidationStage::TABLES,
                format_error(openswmm::ERR_TABLE_FILE_READ, tbl.id, file_path));
            continue;
        }

        // Shrink to fit
        tbl.x.shrink_to_fit();
        tbl.y.shrink_to_fit();

        // file_path is intentionally retained so InpWriter can preserve the
        // FILE-form reference on round-trip; the in-memory x/y rows are an
        // execution cache, not the canonical representation.
    }
}

// -------------------------------------------------------------------------
// Load external FILE-source rain-gage data from disk
// -------------------------------------------------------------------------
// Standard SWMM rain files (STAN_PRCP) hold one record per line:
//   StationID  Year  Month  Day  Hour  Minute  Value
// A single file may contain many stations; each gage selects its own rows by
// station ID.  The whole file is scanned to gather the "Rainfall File Summary"
// statistics (first/last date, periods-with-precip). All records are retained
// for plotting and timestamp-based routing — kept in the gage's own
// `rain_series` Table so the runtime reuses the same step-function lookup as
// an inline [TIMESERIES] gage without polluting ctx.tables.
// -------------------------------------------------------------------------
// -------------------------------------------------------------------------
// USER_CSV rain files (multi-column CSV / TSV / PCSWMM TSF)
// -------------------------------------------------------------------------
// `FILE "rain.csv:COLUMN"` — a header row, with the value taken from the
// column whose header matches COLUMN (empty column = first data column).
// Column 0 carries a full date-time. The delimiter and TSF header form are
// auto-detected by MultiColumnSeriesFile. Values are in the PROJECT's rain
// units and are stored verbatim: unlike the standard format there is no
// legacy interface file to be bit-compatible with, so the read side
// interprets them per the gage's declared Format exactly as it does for an
// inline [TIMESERIES] gage. See gage::gageUnitsFactor, which is scoped to
// STAN_PRCP for this reason.
// -------------------------------------------------------------------------

/**
 * @brief Load one selected multi-column rain series and whole-file diagnostics.
 *
 * Selects named column or first data column, copies non-NaN samples and replaces this gage
 * rain_series plus first/last/positive-period summary. Values stay verbatim project rain units
 * interpreted later by declared format, without standard-file float/depth conversion.
 * Open/parse/column failures append errors and preserve old gage series; malformed cells append one
 * warning per gage. No date clipping or runtime cursor initialization.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 * @param[in] g Existing gage index with all rain-series/statistic columns allocated.
 * @param[in] path Resolved UTF-8 multi-column file path, with original-token open fallback.
 * @param[in,out] file_cache Borrowed per-resolution cache shared by gages and time-series
 *     consumers; parsed file objects remain cache-owned.
 */
static void load_rain_file_user_csv(SimulationContext& ctx, int g, const std::string& path,
                                    MultiColumnFileCache& file_cache) {
    const auto ug = static_cast<std::size_t>(g);

    // Parse-once: the shared cache reads the file on first request; every
    // other gage (and FILE timeseries) on the same file copies out of the
    // same ParsedSeriesFile. CSV/TSV/TSF are auto-detected by content, so
    // USER_CSV now means "multi-column text file" generally.
    std::vector<std::string> file_errors;
    SeriesFileStatus st = SeriesFileStatus::OK;
    const ParsedSeriesFile* pf = file_cache.get_or_parse(path, file_errors, &st);
    if (!pf && st == SeriesFileStatus::OPEN_FAILED && ctx.gages.file_path[ug].str() != path) {
        // Same fallback the direct fopen had: try the verbatim token.
        pf = file_cache.get_or_parse(ctx.gages.file_path[ug].str(), file_errors, &st);
    }
    if (!pf) {
        ctx.start_errors.push_back(format_error(st == SeriesFileStatus::OPEN_FAILED
                                                    ? openswmm::ERR_RAIN_FILE_OPEN
                                                    : openswmm::ERR_RAIN_FILE_FORMAT,
                                                path));
        return;
    }

    const std::string& want = ctx.gages.col_name[ug];
    // B2 fix: an empty column name selects the first data column, matching
    // the documented default (GageData.hpp col_name) instead of erroring.
    const int col = want.empty() ? pf->first_data_column() : pf->find_column(want);
    if (col < 0) {
        ctx.start_errors.push_back(
            format_error(openswmm::ERR_RAIN_FILE_FORMAT, path + " (column \"" + want + "\")"));
        return;
    }
    const auto uc = static_cast<std::size_t>(col);

    Table series;
    series.type = TableType::TIMESERIES;
    series.id = ctx.gage_names.name_of(g);

    // Retain the full record for plotting independently of simulation dates.
    // Keeping earlier records also preserves the CUMULATIVE baseline.
    const auto& vals = pf->columns[uc];
    for (std::size_t i = 0; i < pf->dates.size(); ++i) {
        const double val = vals[i];
        if (std::isnan(val))
            continue; // missing/unreadable cell
        const double dt = pf->dates[i];
        series.x.push_back(dt);
        series.y.push_back(val);
    }

    const long unparsed_rows = pf->unparsed_rows + pf->col_unparsed_cells[uc];
    if (unparsed_rows > 0) {
        // One warning per gage, not per row: a mis-specified file would
        // otherwise bury the report under thousands of identical lines.
        ctx.warnings.push_back(format_warning(openswmm::WARN_RAIN_CSV_ROWS_SKIPPED,
                                              ctx.gage_names.name_of(g),
                                              std::to_string(unparsed_rows) + " row(s), " + path));
    }

    series.x.shrink_to_fit();
    series.y.shrink_to_fit();

    // Whole-file, per-column statistics for the "Rainfall File Summary".
    ctx.gages.file_first_date[ug] = pf->col_first_date[uc];
    ctx.gages.file_last_date[ug] = pf->col_last_date[uc];
    ctx.gages.file_periods_precip[ug] = pf->col_periods_precip[uc];
    ctx.gages.rain_series[ug] = std::move(series);
}

// ============================================================================
// NWS / NCDC external rain file formats (legacy rain.c)
// ============================================================================
//
// A `FILE` gage whose data file is one of the NWS / NCDC layouts, rather than
// the "standard" `station date time value` one, used to read as a file with no
// parseable rows at all: every sscanf in the standard reader failed, the series
// came back empty, and an empty series answers 0.0 at every lookup. The run
// then completed, continuity closed at 0.000 %, and the .rpt printed a Rainfall
// File Summary — a model with no precipitation anywhere, reported as a success.
// events-example is the corpus case (legacy 12.02 in of rain, v6 none).
//
// Legacy sniffs the first five lines for the layout (findFileFormat) and reads
// the NWS family through one routine (readNWSLine). Both are mirrored here.
// The values these formats carry are depths in HUNDREDTHS OF AN INCH, and
// legacy writes them to its interface file WITHOUT the rain-type transform and
// WITHOUT the units factor that the standard reader applies — those belong to
// readStdLine alone. The recording interval comes from the FILE (the element
// type), overriding the interval the deck declared, exactly as legacy does at
// findFileFormat's last line.
//
// Not ported: the Canadian AES_HLY / CMC_FIF / CMC_HLY layouts, which legacy
// also detects. No corpus deck uses one; a file in those formats still reads as
// the standard layout, i.e. as no rows.

enum class NwsFormat { NONE, TAPE, SPACE_DELIMITED, COMMA_DELIMITED, ONLINE_60, ONLINE_15 };

struct NwsFileSpec {
    NwsFormat fmt = NwsFormat::NONE;
    int interval_sec = 0;
    int time_offset = 0; ///< legacy TimeOffset: stamps a reading at
                         ///< the START of the interval it ends
    int hdr_lines = 0;
    bool has_station_name = false;
    int value_offset = 0; ///< ONLINE_* only (column of "HPCP"/"QPCP")
    int data_offset = 0;  ///< ONLINE_* only (column of the date)
};

/**
 * @brief Map an exact NWS precipitation element code to recording seconds.
 *
 * @param[in] elem_type Non-NULL NUL-terminated case-sensitive code.
 * @return 3600 HPCP, 900 QPCP/QGAG, zero otherwise.
 */
static int nws_interval(const char* elem_type) {
    if (std::strcmp(elem_type, "HPCP") == 0)
        return 3600; // hourly
    if (std::strcmp(elem_type, "QPCP") == 0)
        return 900; // 15 minute
    if (std::strcmp(elem_type, "QGAG") == 0)
        return 900; // 15 minute
    return 0;
}

/**
 * @brief Probe NWS online headers and record field offsets.
 *
 * Does not validate all subsequent row widths; caller supplies files whose detected offsets are
 * usable by nws_read_file.
 *
 * @param[in,out] f Borrowed seekable FILE, rewound and advanced during probing; never closed here.
 * @param[in,out] spec Receives format/interval/offset fields incrementally; may be partially
 *     changed on failure.
 * @return True for HPCP/QPCP header and a COOP row among the following five lines with a last-colon
 *     date anchor.
 */
static bool nws_detect_online(std::FILE* f, NwsFileSpec& spec) {
    char line[1024];
    std::rewind(f);
    if (!std::fgets(line, sizeof(line), f))
        return false;

    if (const char* s = std::strstr(line, "HPCP")) {
        spec.interval_sec = 3600;
        spec.value_offset = static_cast<int>(s - line);
        spec.fmt = NwsFormat::ONLINE_60;
    } else if (const char* q = std::strstr(line, "QPCP")) {
        spec.interval_sec = 900;
        spec.value_offset = static_cast<int>(q - line);
        spec.fmt = NwsFormat::ONLINE_15;
    } else {
        return false;
    }
    spec.time_offset = spec.interval_sec;

    // The date begins 11 characters before the last ':' of the first data row.
    for (int n = 1; n <= 5; ++n) {
        if (!std::fgets(line, sizeof(line), f))
            return false;
        if (!std::strstr(line, "COOP:"))
            continue;
        const char* last = std::strrchr(line, ':');
        if (!last)
            return false;
        spec.data_offset = static_cast<int>(last - line) - 11;
        return true;
    }
    return false;
}

/**
 * @brief Probe the first five lines for supported NWS rain-file layouts.
 *
 * Recognizes HPCP/QPCP/QGAG intervals and optional station-name offset. Does not recognize Canadian
 * layouts, read all data or verify a complete file.
 *
 * @param[in,out] f Non-NULL borrowed seekable input stream; rewound/advanced, ownership retained by
 *     caller.
 * @return Detected tape/space/comma/online spec, or fmt=NONE for standard-reader fallback.
 */
static NwsFileSpec nws_detect_format(std::FILE* f) {
    NwsFileSpec spec;
    char line[1024];
    char elem[5] = "";
    char rec[4] = "";
    char coop[6] = "";
    long sn2 = 0;
    int div = 0, year = 0;

    std::rewind(f);
    for (int line_count = 1; line_count <= 5; ++line_count) {
        if (!std::fgets(line, sizeof(line), f))
            return spec;
        const std::size_t len = std::strlen(line);

        auto accept = [&](NwsFormat fmt, bool named) {
            spec.interval_sec = nws_interval(elem);
            spec.time_offset = spec.interval_sec;
            spec.has_station_name = named;
            if (spec.interval_sec > 0)
                spec.fmt = fmt;
            return spec.interval_sec > 0;
        };

        if (std::sscanf(line, "%6ld %2d %4s", &sn2, &div, elem) == 3 &&
            accept(NwsFormat::SPACE_DELIMITED, false))
            return spec;

        if (len > 37 && std::sscanf(&line[37], "%2d %4s %2s %4d", &div, elem, rec, &year) == 4 &&
            accept(NwsFormat::SPACE_DELIMITED, true))
            return spec;

        if (std::sscanf(line, "%6ld,%2d,%4s", &sn2, &div, elem) == 3 &&
            accept(NwsFormat::COMMA_DELIMITED, false))
            return spec;

        if (len > 37 && std::sscanf(&line[37], "%2d,%4s,%2s,%4d", &div, elem, rec, &year) == 4 &&
            accept(NwsFormat::COMMA_DELIMITED, true))
            return spec;

        if (std::sscanf(line, "%3s%6ld%2d%4s", rec, &sn2, &div, elem) == 4 &&
            accept(NwsFormat::TAPE, false))
            return spec;

        if (std::sscanf(line, "%5s%6ld", coop, &sn2) == 2 && std::strcmp(coop, "COOP:") == 0) {
            if (!nws_detect_online(f, spec))
                spec.fmt = NwsFormat::NONE;
            return spec;
        }

        ++spec.hdr_lines;
    }
    return spec;
}

/// legacy setCondition (rain.c).
enum class NwsCondition { NONE, ACCUMULATED, DELETED, MISSING };

/**
 * @brief Classify one NWS precipitation condition flag.
 *
 * @param[in] flag Recorded condition byte; case matters except a/A share the accumulated category.
 * @return ACCUMULATED for a/A, DELETED for braces, MISSING for brackets, otherwise NONE.
 */
static NwsCondition nws_condition(char flag) {
    switch (flag) {
    case 'a':
    case 'A':
        return NwsCondition::ACCUMULATED;
    case '{':
    case '}':
        return NwsCondition::DELETED;
    case '[':
    case ']':
        return NwsCondition::MISSING;
    default:
        return NwsCondition::NONE;
    }
}

/**
 * @brief Read an NWS online numeric value and optional condition flag.
 *
 * Any dot in s selects decimal-inch float parsing with 100*x+0.5 truncation; otherwise scans long
 * hundredths directly. No errno/full-token/range validation.
 *
 * @param[in] s Non-NULL NUL-terminated field text; caller ensures parsed decimal is finite and
 *     long-representable after scaling.
 * @param[out] v Hundredths-of-inch result; decimal branch always assigns its scaled float
 *     (default99.99 on failed number), integer branch changes it only when scanned.
 * @param[in,out] flag Assigned only when the optional character is scanned; otherwise retained.
 * @return sscanf conversion count, normally 0..2 or EOF.
 */
static int nws_read_online_value(const char* s, long& v, char& flag) {
    if (std::strchr(s, '.')) {
        float x = 99.99f;
        const int n = std::sscanf(s, "%f %c", &x, &flag);
        v = static_cast<long>(100.0f * x + 0.5f);
        return n;
    }
    return std::sscanf(s, "%ld %c", &v, &flag);
}

/**
 * @brief Append supported NWS precipitation periods with legacy condition/accumulation rules.
 *
 * Skips malformed/deleted/missing values, shifts end stamps back by time_offset and spreads a
 * completed accumulation evenly over covered periods. No station-ID filtering, unit conversion to
 * project units, final monotonic sort or error reporting. Separate x/y appends and summary updates
 * are not rolled back on allocation failure.
 *
 * @param[in,out] f Borrowed seekable file, rewound then scanned; never closed here.
 * @param[in] spec Detected layout/positive interval and valid nonnegative offsets suitable for this
 *     file.
 * @param[in] file_start OADate day filter; rows dated earlier are skipped.
 * @param[in,out] series Owned destination x/y arrays appended with OADate period-start stamps and
 *     depth in inches.
 * @param[in,out] first_date Earliest emitted timestamp; initialize zero for a fresh summary.
 * @param[in,out] last_date Latest emitted timestamp; initialize zero.
 * @param[in,out] periods_precip Count incremented for positive emitted periods; initialize zero.
 */
static void nws_read_file(std::FILE* f, const NwsFileSpec& spec, double file_start, Table& series,
                          double& first_date, double& last_date, long& periods_precip) {
    char line[4096];
    NwsCondition condition = NwsCondition::NONE;
    double accum_start = 0.0; // legacy AccumStartDate (NO_DATE == 0)

    // legacy saveRainfall: a reading is stamped at the start of the interval it
    // ends, and only a non-missing value reaches the interface file.
    auto emit = [&](double day, int hour, int minute, float x) {
        const double when =
            datetime::addSeconds(day, 3600.0 * hour + 60.0 * minute - spec.time_offset);
        if (first_date == 0.0 || when < first_date)
            first_date = when;
        if (when > last_date)
            last_date = when;
        if (x > 0.0f)
            ++periods_precip;
        series.x.push_back(when);
        series.y.push_back(static_cast<double>(x));
    };

    std::rewind(f);
    for (int i = 1; i <= spec.hdr_lines; ++i) {
        if (!std::fgets(line, sizeof(line), f))
            return;
    }

    while (std::fgets(line, sizeof(line), f)) {
        const int line_length = static_cast<int>(std::strlen(line)) - 1;
        int y = 0, m = 0, d = 0, n = 0, k = 0;

        switch (spec.fmt) {
        case NwsFormat::TAPE:
            if (line_length <= 30)
                continue;
            if (std::sscanf(&line[17], "%4d%2d%4d%3d", &y, &m, &d, &n) < 4)
                continue;
            k = 30;
            break;
        case NwsFormat::SPACE_DELIMITED: {
            const int name_length = spec.has_station_name ? 31 : 0;
            if (line_length <= 28 + name_length)
                continue;
            k = 18 + name_length;
            if (std::sscanf(&line[k], "%4d %2d %2d", &y, &m, &d) < 3)
                continue;
            k += 10;
            break;
        }
        case NwsFormat::COMMA_DELIMITED:
            if (line_length <= 28)
                continue;
            if (std::sscanf(&line[18], "%4d,%2d,%2d", &y, &m, &d) < 3)
                continue;
            k = 28;
            break;
        case NwsFormat::ONLINE_60:
        case NwsFormat::ONLINE_15:
            if (line_length <= spec.data_offset + 23)
                continue;
            if (std::sscanf(&line[spec.data_offset], "%4d%2d%2d", &y, &m, &d) < 3)
                continue;
            k = spec.data_offset + 8;
            break;
        default:
            return;
        }

        double date1 = datetime::encodeDate(y, m, d);
        // legacy readNWSLine (rain.c:774): a line dated
        // before the FILE start date is skipped whole.
        if (date1 < file_start)
            continue;

        // --- each recorded time, value & condition code on the line
        while (k < line_length) {
            char flag1 = 0, flag2 = 0;
            long v = 99999;
            int hour = 25, minute = 0;

            switch (spec.fmt) {
            case NwsFormat::TAPE:
                n = std::sscanf(&line[k], "%2d%2d%6ld%c%c", &hour, &minute, &v, &flag1, &flag2);
                k += 12;
                break;
            case NwsFormat::SPACE_DELIMITED:
                n = std::sscanf(&line[k], " %2d%2d %6ld %c %c", &hour, &minute, &v, &flag1, &flag2);
                k += 16;
                break;
            case NwsFormat::COMMA_DELIMITED:
                n = std::sscanf(&line[k], ",%2d%2d,%6ld,%c,%c", &hour, &minute, &v, &flag1, &flag2);
                k += 16;
                break;
            default: // ONLINE_60 / ONLINE_15
                n = std::sscanf(&line[k], " %2d:%2d", &hour, &minute);
                n += nws_read_online_value(&line[spec.value_offset], v, flag1);
                // ending hour 0 is really hour 24 of the previous day
                if (hour == 0) {
                    hour = 24;
                    date1 -= 1.0;
                }
                k += line_length;
                break;
            }

            // an hour, a minute and a value are the minimum; codes may be absent
            if (n < 3 || hour >= 25)
                break;

            condition = nws_condition(flag1);
            const bool is_missing =
                (condition == NwsCondition::DELETED || condition == NwsCondition::MISSING ||
                 flag1 == 'M' || v >= 9999);

            if (flag1 == 'a') {
                accum_start = date1 + datetime::encodeTime(hour, minute, 0);
            } else if (flag1 == 'A') {
                // legacy saveAccumRainfall: spread the accumulated total evenly
                // over the recording periods it covers.
                if (accum_start != 0.0 && v != 99999 && spec.interval_sec > 0) {
                    const double date2 = date1 + datetime::encodeTime(hour, minute, 0);
                    const int np = static_cast<int>(datetime::timeDiff(date2, accum_start) /
                                                    spec.interval_sec) +
                                   1;
                    const float x = static_cast<float>(v) / static_cast<float>(np) / 100.0f;
                    if (x > 0.0f) {
                        double when = datetime::addSeconds(accum_start, -spec.time_offset);
                        for (int j = 0; j < np; ++j) {
                            if (first_date == 0.0 || when < first_date)
                                first_date = when;
                            if (when > last_date)
                                last_date = when;
                            ++periods_precip;
                            series.x.push_back(when);
                            series.y.push_back(static_cast<double>(x));
                            when = datetime::addSeconds(when, spec.interval_sec);
                        }
                    }
                }
                accum_start = 0.0;
            } else if (!is_missing) {
                emit(date1, hour, minute, static_cast<float>(v) / 100.0f);
            }

            if (flag1 == 'A' || flag1 == '}' || flag1 == ']')
                condition = NwsCondition::NONE;
        }
    }
}

/**
 * @brief Replace FILE-gage execution series from multi-column, NWS or standard text files.
 *
 * Processes USER_CSV/STAN_PRCP slots; empty-station multi-column content can promote STAN_PRCP to
 * USER_CSV. Missing open appends errors, retaining earlier data. NWS overrides interval from file
 * and stores inch depths. Standard station/start-date filtering uses float
 * intensity/cumulative-to-depth conversion then inch scaling and sorts accepted rows by date.
 * Standard empty/unsupported files can produce empty series without a format error. Per-gage
 * series/statistics replace on successful scan; no whole-model rollback or runtime simulation step.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 * @param[in,out] file_cache Borrowed per-resolution cache shared by gages and time-series
 *     consumers; parsed file objects remain cache-owned.
 */
static void load_external_rain_files_impl(SimulationContext& ctx,
                                          MultiColumnFileCache& file_cache) {
    const int n_gages = ctx.gages.count();
    if (n_gages == 0)
        return;

    for (int g = 0; g < n_gages; ++g) {
        const auto ug = static_cast<std::size_t>(g);
        if (ctx.gages.source[ug] != RainSource::FILE_RAIN)
            continue;

        bool is_csv = ctx.gages.file_format[ug] == RainFileFormat::USER_CSV;
        if (!is_csv && ctx.gages.file_format[ug] != RainFileFormat::STAN_PRCP)
            continue;

        std::string path = !ctx.gages.file_path[ug].absolute.empty()
                               ? ctx.gages.file_path[ug].absolute
                               : ctx.gages.file_path[ug].str();

        // A USER_CSV gage whose column is empty (= "first data column") is
        // written as a bare `FILE "path"` token, because `FILE "path:"` is
        // malformed for EPA SWMM / PCSWMM. That token re-parses as STAN_PRCP,
        // so recover the format here, where the path is resolved and the file
        // can be inspected: an empty station id plus multi-column CONTENT can
        // only mean the compact form. The STAN_PRCP reader would otherwise
        // fail every sscanf and hand back a silently empty series — the exact
        // failure mode this change set exists to remove. Gated on an empty
        // station id and on content, so a whitespace station file (which the
        // sniff rejects) and any gage that names a station are untouched.
        if (!is_csv && ctx.gages.station_id[ug].empty() &&
            looks_like_multicolumn_series_file(path)) {
            ctx.gages.file_format[ug] = RainFileFormat::USER_CSV;
            is_csv = true;
        }

        if (is_csv) {
            load_rain_file_user_csv(ctx, g, path, file_cache);
            continue;
        }

        FILE* fp = openswmm::io::fopen_utf8(path, "r");
        if (!fp) {
            fp = openswmm::io::fopen_utf8(ctx.gages.file_path[ug], "r");
            if (!fp) {
                // A gage that declares FILE but whose file cannot be opened is
                // FATAL, exactly as in legacy (ERROR 317). Skipping it silently
                // leaves the series empty, which reads as 0.0 at every lookup —
                // indistinguishable from "it wasn't raining". The run then
                // completes, continuity closes, and the .rpt even prints a
                // Rainfall File Summary, so a model whose rain file was moved,
                // renamed, or left behind by a save-to-another-folder produces a
                // clean-looking result with no precipitation anywhere. Collect
                // and continue so every unopenable gage is named, then let the
                // open-time gate in SWMMEngine fail the load. Legacy raises it at
                // swmm_start (rain_open), after validation, hence start_errors.
                ctx.start_errors.push_back(format_error(openswmm::ERR_RAIN_FILE_OPEN, path));
                continue;
            }
        }

        // An NWS / NCDC layout is read by its own reader, which carries the
        // recording interval the FILE declares (legacy findFileFormat's last
        // line: Gage[i].rainInterval = Interval) and neither the rain-type
        // transform nor the units factor below — those are readStdLine's.
        const NwsFileSpec nws = nws_detect_format(fp);
        if (nws.fmt != NwsFormat::NONE) {
            Table nws_series;
            nws_series.type = TableType::TIMESERIES;
            nws_series.id = ctx.gage_names.name_of(g);
            double nws_first = 0.0, nws_last = 0.0;
            long nws_periods = 0;
            nws_read_file(fp, nws, ctx.gages.file_start_date[ug], nws_series, nws_first, nws_last,
                          nws_periods);
            std::fclose(fp);

            ctx.gages.interval_sec[ug] = nws.interval_sec;
            ctx.gages.file_first_date[ug] = nws_first;
            ctx.gages.file_last_date[ug] = nws_last;
            ctx.gages.file_periods_precip[ug] = nws_periods;
            ctx.gages.rain_series[ug] = std::move(nws_series);
            continue;
        }
        std::rewind(fp);

        // PARITY: legacy pipes external rain files through a binary "rain
        // interface file" that stores depths in INCHES as 4-byte FLOATS:
        //   - parseStdLine (rain.c) reads the value with sscanf "%f" (float);
        //   - readStdLine applies the rain-type transform in float
        //     (INTENSITY: x = x*Interval/3600.0f; CUMULATIVE: incremental
        //     delta via a float accumulator; VOLUME: none);
        //   - then x *= (float)UnitsFactor with UnitsFactor = 1.0/MMperINCH
        //     iff the file units are MM (rain.c:570), and the float is
        //     written to the interface file.
        // The gage read-back (gage.c convertRainfall) later multiplies by
        // Gage.unitsFactor = MMperINCH for SI projects (gage.c:300) — see
        // Gage.cpp. Keep the series in float-quantized INCHES here so the
        // composite conversion is bit-identical to legacy.
        const bool file_mm = ctx.gages.rain_units[ug] == 1;
        const float units_factor_f = file_mm ? static_cast<float>(1.0 / 25.40) : 1.0f;
        const int rain_type_w = ctx.gages.rain_type[ug];
        const float interval_f = static_cast<float>(ctx.gages.interval_sec[ug]);
        float rain_accum_f = 0.0f; // legacy rain.c file-scope RainAccum

        const std::string& sta = ctx.gages.station_id[ug];
        const double file_start = ctx.gages.file_start_date[ug];

        Table series;
        series.type = TableType::TIMESERIES;
        series.id = ctx.gage_names.name_of(g);
        series.x.reserve(8192);
        series.y.reserve(8192);

        double first_date = 0.0, last_date = 0.0;
        long periods_precip = 0;

        char line[256];
        char tok[64];
        int yr, mo, dy, hr, mn;
        float val;
        while (std::fgets(line, sizeof(line), fp)) {
            if (line[0] == ';' || line[0] == '\n' || line[0] == '\r')
                continue;
            if (std::sscanf(line, "%63s %d %d %d %d %d %f", tok, &yr, &mo, &dy, &hr, &mn, &val) !=
                7)
                continue;
            if (!sta.empty() && sta != tok)
                continue;

            // legacy readStdLine (rain.c:1015): a record dated before the
            // FILE start date is skipped before anything else sees it.
            const double day = datetime::encodeDate(yr, mo, dy);
            if (day < file_start)
                continue;
            const double dt = day + datetime::encodeTime(hr, mn, 0);

            // Whole-file statistics for the report summary.
            if (first_date == 0.0 || dt < first_date)
                first_date = dt;
            if (dt > last_date)
                last_date = dt;
            if (val > 0.0f)
                ++periods_precip;

            // PARITY: legacy readStdLine (rain.c) write-side transform, all
            // in single precision.
            float x = val;
            if (rain_type_w == 0) { // RAINFALL_INTENSITY → depth
                x = x * interval_f / 3600.0f;
            } else if (rain_type_w == 2) { // CUMULATIVE_RAINFALL → delta
                if (x >= rain_accum_f) {
                    x = x - rain_accum_f;
                    rain_accum_f += x;
                } else
                    rain_accum_f = x;
            }
            x *= units_factor_f; // file units → inches (float)

            series.x.push_back(dt);
            series.y.push_back(static_cast<double>(x));
        }
        std::fclose(fp);

        // Records may be out of order across stations in a shared file; the
        // step-function lookup assumes ascending time.
        if (!std::is_sorted(series.x.begin(), series.x.end())) {
            std::vector<std::size_t> order(series.x.size());
            for (std::size_t i = 0; i < order.size(); ++i)
                order[i] = i;
            std::sort(order.begin(), order.end(),
                      [&](std::size_t a, std::size_t b) { return series.x[a] < series.x[b]; });
            std::vector<double> sx(series.x.size()), sy(series.y.size());
            for (std::size_t i = 0; i < order.size(); ++i) {
                sx[i] = series.x[order[i]];
                sy[i] = series.y[order[i]];
            }
            series.x.swap(sx);
            series.y.swap(sy);
        }
        series.x.shrink_to_fit();
        series.y.shrink_to_fit();

        ctx.gages.file_first_date[ug] = first_date;
        ctx.gages.file_last_date[ug] = last_date;
        ctx.gages.file_periods_precip[ug] = periods_precip;
        ctx.gages.rain_series[ug] = std::move(series);
    }
}

/**
 * @brief Reload all external rain files using a fresh shared parse cache.
 *
 * Delegates load_external_rain_files_impl, replacing applicable gage series/statistics and
 * appending diagnostics. Each unique multi-column path parses once within this call; a new call
 * creates a new cache. Does not clear existing error/warning vectors, reset engine weather cursors
 * or reload separate FILE timeseries.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 */
void load_external_rain_files(SimulationContext& ctx) {
    // Standalone entry point (swmm_gage_reload_rain_files): a fresh cache
    // per call still guarantees one parse per unique file within the call.
    // The resolve pass instead shares one cache with the timeseries loader
    // (see resolve_cross_references).
    MultiColumnFileCache file_cache;
    load_external_rain_files_impl(ctx, file_cache);
}

int conduit_transect(const SimulationContext& ctx, int j) {
    const auto uj = static_cast<std::size_t>(j);
    if (ctx.links.xsect_shape[uj] != XsectShape::IRREGULAR)
        return -1;
    const int ti = ctx.links.xsect_curve[uj];
    const bool in_store = ti >= 0 && ti < ctx.transects.count();
    const std::string& name = ctx.links.pump_curve_name[uj];
    if (name.empty())
        return in_store ? ti : -1;
    if (in_store && ieq(ctx.transects.names[static_cast<std::size_t>(ti)], name))
        return ti;
    for (int t = 0; t < ctx.transects.count(); ++t)
        if (ieq(ctx.transects.names[static_cast<std::size_t>(t)], name))
            return t;
    return -1;
}

/**
 * @brief Resolve effective conduit Manning roughness for the current routing/section model.
 *
 * IRREGULAR prefers positive transect channel n and applies sqrt(positive length_factor).
 * DYNWAVE/FV FORCE_MAIN uses equivalent n from friction model/geometry, falling back to authored
 * conduit roughness when not positive. Does not overwrite authored roughness or validate all
 * geometric inputs.
 *
 * @param[in] ctx Borrowed resolved link/subtype/transect geometry with coherent force-main options.
 * @param[in] j Existing model link index; unchecked base-array access.
 * @return Zero for nonconduit/missing subtype, otherwise effective n.
 */
double conduit_manning_n(const SimulationContext& ctx, int j) {
    const auto uj = static_cast<std::size_t>(j);
    if (ctx.links.type[uj] != LinkType::CONDUIT)
        return 0.0;
    const int cr = ctx.link_subtypes.conduit_row(j);
    if (cr < 0)
        return 0.0;
    const auto& CD = ctx.link_subtypes.conduits;
    const auto ucr = static_cast<std::size_t>(cr);
    const XsectShape shape = ctx.links.xsect_shape[uj];

    double n_val = CD.roughness[ucr];

    // IRREGULAR (transect) conduits take their Manning's n from the transect's
    // MAIN-CHANNEL roughness, NOT the [CONDUITS] value — legacy link.c:1024
    //   Conduit[k].roughness = Transect[xsect.transect].roughness;
    // (Transect.roughness is the un-Lfactor-adjusted main-channel n.) Using the
    // [CONDUITS] n made the dynamic-wave friction/conveyance wrong by the ratio
    // n_conduit/n_transect — e.g. user5's LIB transects (conduit n=0.014 vs
    // transect n=0.04) conveyed ~2.9× too much flow; 50-transects authors 1.0
    // against a transect n of 0.1.
    const int ti = conduit_transect(ctx, j);
    if (ti >= 0 && static_cast<std::size_t>(ti) < ctx.transects.n_channel.size()) {
        const double nch = ctx.transects.n_channel[static_cast<std::size_t>(ti)];
        if (nch > 0.0)
            n_val = nch;
    }

    // For DW force mains, substitute equivalent Manning's n (Gap #22)
    // Matches legacy conduit_validate in link.c lines 1094-1096:
    //   if (RouteModel == DW && xsect.type == FORCE_MAIN)
    //       roughness = forcemain_getEquivN(j, k);
    // ==DYNWAVE audit (plan §4.1): FV solves the same momentum equation, so
    // the force-main equivalent-n substitution applies to it identically.
    const bool is_dw = (ctx.options.routing_model == RoutingModel::DYNWAVE ||
                        ctx.options.routing_model == RoutingModel::FV);
    if (is_dw && shape == XsectShape::FORCE_MAIN) {
        auto fm = static_cast<forcemain::FrictionModel>(ctx.options.force_main_eqn);
        const double r_bot = ctx.links.xsect_r_bot[uj];
        const double y_full = ctx.links.xsect_y_full[uj];
        const double slope = std::fabs(CD.slope[ucr]);
        const double eq = forcemain::getEquivN(fm, r_bot, y_full, slope, n_val);
        n_val = (eq > 0.0) ? eq : CD.roughness[ucr];
    }

    // PARITY link.c:1101-1105: a meandering natural channel's n is raised by
    // the square root of its transect's length factor (channel length over
    // flood-plain length; legacy defaults a 0 on the X1 line to 1.0). This is
    // on top of the sqrt(Lfactor) the transect table build already folds into
    // its own conveyance (transect.c:232), exactly as legacy applies both.
    if (ti >= 0 && static_cast<std::size_t>(ti) < ctx.transects.length_factor.size()) {
        const double lf = ctx.transects.length_factor[static_cast<std::size_t>(ti)];
        if (lf > 0.0)
            n_val *= std::sqrt(lf);
    }
    return n_val;
}

/**
 * @brief Read the physical conduit length with irregular-channel meander correction.
 *
 * @param[in] ctx Borrowed resolved link/subtype/transect columns.
 * @param[in] j Link index; invalid/nonconduit/missing subtype returns zero.
 * @return Stored conduit length divided by positive transect length_factor for IRREGULAR, otherwise
 *     stored length; internal feet after resolution.
 */
double conduit_true_length(const SimulationContext& ctx, int j) {
    if (j < 0 || j >= ctx.n_links())
        return 0.0;
    const auto uj = static_cast<std::size_t>(j);
    if (ctx.links.type[uj] != LinkType::CONDUIT)
        return 0.0;
    const int cr = ctx.link_subtypes.conduit_row(j);
    if (cr < 0)
        return 0.0;
    const double len = ctx.link_subtypes.conduits.length[static_cast<std::size_t>(cr)];
    const int ti = conduit_transect(ctx, j);
    if (ti < 0 || static_cast<std::size_t>(ti) >= ctx.transects.length_factor.size())
        return len;
    const double lf = ctx.transects.length_factor[static_cast<std::size_t>(ti)];
    // legacy defaults a 0 on the X1 line to 1.0 (transect.c:377).
    return (lf > 0.0) ? len / lf : len;
}

double conduit_slope(SimulationContext& ctx, int j, double length, bool warn) {
    using constants::MIN_DELTA_Z;
    const auto uj = static_cast<std::size_t>(j);
    const auto n1 = static_cast<std::size_t>(ctx.links.node1[uj]);
    const auto n2 = static_cast<std::size_t>(ctx.links.node2[uj]);
    double elev1 = ctx.links.offset1[uj] + ctx.nodes.invert_elev[n1];
    double elev2 = ctx.links.offset2[uj] + ctx.nodes.invert_elev[n2];
    double delta = std::fabs(elev1 - elev2);

    // Enforce minimum elevation change (matches legacy WARNING 04)
    if (delta < MIN_DELTA_Z) {
        delta = MIN_DELTA_Z;
        if (warn)
            ctx.warnings.push_back(format_warning(WARN_MIN_ELEV_DROP, ctx.link_names.name_of(j)));
    }

    double slope;
    if (delta >= length) {
        // Elevation drop meets or exceeds the conduit length (legacy WARNING 08)
        slope = delta / length;
        if (warn)
            ctx.warnings.push_back(
                format_warning(WARN_ELEV_DROP_EXCEEDS, ctx.link_names.name_of(j)));
    } else {
        // slope = elev drop / horizontal distance
        slope = delta / std::sqrt(length * length - delta * delta);
    }

    // Apply minimum slope (legacy WARNING 05). Legacy conduit_getSlope
    // (link.c:1291-1298) RETURNS the positive MinSlope for SF/KW routing
    // before the adverse-sign flip — a sub-MinSlope adverse conduit is
    // sanitized to a positive slope under those models.
    // MIN_SLOPE is written in PERCENT (legacy project.c:737 `MinSlope
    // /= 100.0` at read; the option keeps the percent here so the
    // writers echo it): a deck's `MIN_SLOPE 0.1` is a slope of 0.001.
    // Applied as 0.1 it clamped force-main-reynolds' 0.03 conduits to
    // 0.1 and put the normal-flow limit (beta) 10x high.
    const double min_slope = ctx.options.min_slope / 100.0;
    bool min_slope_kw_sf = false;
    if (min_slope > 0.0 && slope < min_slope) {
        slope = min_slope;
        if (warn)
            ctx.warnings.push_back(format_warning(WARN_MIN_SLOPE, ctx.link_names.name_of(j)));
        min_slope_kw_sf = (ctx.options.routing_model == RoutingModel::STEADY ||
                           ctx.options.routing_model == RoutingModel::KINWAVE);
    }

    // Negative slope for adverse gradient
    if (elev1 < elev2 && !min_slope_kw_sf)
        slope = -slope;
    return slope;
}

void refresh_conduit_slope(SimulationContext& ctx, int j) {
    if (ctx.state != EngineState::OPENED || j < 0 || j >= ctx.n_links())
        return;
    const auto uj = static_cast<std::size_t>(j);
    const int n1 = ctx.links.node1[uj];
    const int n2 = ctx.links.node2[uj];
    const int cr = ctx.link_subtypes.conduit_row(j);
    if (ctx.links.type[uj] != LinkType::CONDUIT || cr < 0 || n1 < 0 || n2 < 0 ||
        n1 >= ctx.n_nodes() || n2 >= ctx.n_nodes())
        return;
    // The open's guards: a conduit without a length gets no slope.
    const auto ucr = static_cast<std::size_t>(cr);
    if (ctx.link_subtypes.conduits.length[ucr] <= 0.0)
        return;
    const double length = conduit_true_length(ctx, j);
    if (length <= 0.0)
        return;
    ctx.link_subtypes.conduits.slope[ucr] = conduit_slope(ctx, j, length, false);
    recompute_conduit_flow_properties(ctx, j);
}

std::span<const int> node_links(SimulationContext& ctx, int node) {
    auto& index = ctx.node_link_index;
    const int n_nodes = ctx.n_nodes();
    const int n_links = ctx.n_links();
    if (index.generation != ctx.link_ends_generation || index.n_links != n_links ||
        index.start.size() != static_cast<std::size_t>(n_nodes) + 1) {
        const auto ends = [&](int j, auto&& visit) {
            const auto uj = static_cast<std::size_t>(j);
            const int a = ctx.links.node1[uj];
            const int b = ctx.links.node2[uj];
            if (a >= 0 && a < n_nodes)
                visit(static_cast<std::size_t>(a));
            if (b >= 0 && b < n_nodes && b != a)
                visit(static_cast<std::size_t>(b));
        };
        auto& start = index.start;
        start.assign(static_cast<std::size_t>(n_nodes) + 1, 0);
        for (int j = 0; j < n_links; ++j)
            ends(j, [&](std::size_t n) { ++start[n + 1]; });
        for (std::size_t n = 0; n + 1 < start.size(); ++n)
            start[n + 1] += start[n];
        index.links.resize(static_cast<std::size_t>(start.back()));
        std::vector<int> next(start.begin(), start.end() - 1);
        for (int j = 0; j < n_links; ++j)
            ends(j, [&](std::size_t n) { index.links[static_cast<std::size_t>(next[n]++)] = j; });
        index.generation = ctx.link_ends_generation;
        index.n_links = n_links;
    }
    if (node < 0 || node >= n_nodes)
        return {};
    const auto first = static_cast<std::size_t>(index.start[static_cast<std::size_t>(node)]);
    const auto last = static_cast<std::size_t>(index.start[static_cast<std::size_t>(node) + 1]);
    return std::span<const int>(index.links).subspan(first, last - first);
}

void refresh_node_conduit_slopes(SimulationContext& ctx, int node) {
    if (ctx.state != EngineState::OPENED)
        return;
    for (const int j : node_links(ctx, node))
        refresh_conduit_slope(ctx, j);
}

void refresh_transect_conduit_slopes(SimulationContext& ctx, int transect) {
    if (ctx.state != EngineState::OPENED)
        return;
    for (int j = 0; j < ctx.n_links(); ++j)
        if (conduit_transect(ctx, j) == transect)
            refresh_conduit_slope(ctx, j);
}

void recompute_conduit_flow_properties(SimulationContext& ctx, int j) {
    using constants::GRAVITY;
    using constants::PHI;

    auto uj = static_cast<std::size_t>(j);
    if (ctx.links.type[uj] != LinkType::CONDUIT)
        return;
    auto& CD = ctx.link_subtypes.conduits;
    const auto ucr = static_cast<std::size_t>(ctx.link_subtypes.conduit_row(j));

    // Signal XSectParams-cache holders (e.g. SWMMEngine's reporting cache)
    // that this link's cross-section-derived fields are changing.
    ++ctx.xsect_generation;

    // The effective n (transect channel n / force-main equivalent n / meander
    // factor — legacy conduit_validate's `roughness`); see conduit_manning_n.
    // Router::init applies the same helper when it lengthens a conduit, so a
    // lengthened transect conduit keeps its transect n as legacy does.
    double n_val = conduit_manning_n(ctx, j);
    double slope = std::fabs(CD.slope[ucr]);
    double a_full = ctx.links.xsect_a_full[uj];
    double s_full = ctx.links.xsect_s_full[uj];
    double s_max = ctx.links.xsect_s_max[uj];

    if (n_val <= 0.0 || a_full <= 0.0)
        return;

    // Roughness factor for DW friction slope: GRAVITY * (n/PHI)^2.
    // PARITY link.c:1133: GRAVITY * SQR(roughness/PHI) — the square is grouped
    // FIRST, then multiplied by GRAVITY. Left-to-right G*(x)*(x) rounds
    // differently by 1 ULP and seeds dq1 divergence in the momentum kernel.
    CD.rough_factor[ucr] = GRAVITY * ((n_val / PHI) * (n_val / PHI));

    // Conveyance factor: beta = PHI * sqrt(|slope|) / n
    double beta = PHI * std::sqrt(slope) / n_val;
    CD.beta[ucr] = beta;

    // Full-flow rate: q_full = sFull * beta
    CD.q_full[ucr] = s_full * beta;

    // Max flow at max section factor
    CD.q_max[ucr] = s_max * beta;

    // Conduit volume = A_full * modLength (or length if no lengthening)
    double mod_len = CD.mod_length[ucr];
    if (mod_len <= 0.0)
        mod_len = CD.length[ucr];
    CD.mod_length[ucr] = mod_len;
    ctx.links.volume[uj] = a_full * mod_len;

    // For DW force mains, store roughness factor in xsect_s_bot (Gap #22)
    // Matches legacy link.c lines 1127-1130:
    //   Link[j].xsect.sBot = forcemain_getRoughFactor(j, lengthFactor)
    // The lengthFactor = mod_length / length (1.0 if not lengthened).
    const bool is_force_main = (ctx.links.xsect_shape[uj] == XsectShape::FORCE_MAIN);
    const bool is_dw = (ctx.options.routing_model == RoutingModel::DYNWAVE ||
                        ctx.options.routing_model == RoutingModel::FV);
    if (is_dw && is_force_main) {
        double length_factor = (CD.length[ucr] > 0.0) ? mod_len / CD.length[ucr] : 1.0;
        auto fm = static_cast<forcemain::FrictionModel>(ctx.options.force_main_eqn);
        ctx.links.xsect_s_bot[uj] =
            forcemain::getRoughFactor(fm, ctx.links.xsect_r_bot[uj], length_factor);
    }
}

// ---------------------------------------------------------------------------
// Centralised display → internal (feet/cfs/ft³) unit conversion.
// ---------------------------------------------------------------------------
// The engine computes internally in US/imperial units (GRAVITY = 32.2 ft/s²,
// PHI = 1.486), exactly like legacy EPA-SWMM, which converts every input at
// parse via `value / UCF(quantity)`.  The refactored parsers stored many
// hydraulic-geometry fields RAW (metres / m² / m³·s⁻¹ for SI models); this pass
// converts them once, here, using the precomputed reciprocal tables (multiply,
// never divide).  US models have inv_len == 1.0 → early return (no-op), which is
// why the existing US regression tests never exercised this path.
//
// Runs at the TOP of resolve_cross_references so every downstream derived value
// (node head init, cross-section a_full/s_full, conduit slope/volume/conveyance,
// outfall normal depth) sees feet.
//
// Fields already converted at init/at-use (subcatch area, depression storage,
// infiltration, rainfall, DWF, storage/pump curve lookups) are intentionally
// EXCLUDED — converting them here would double-convert and break the (correct)
// runoff hydrology.  See docs/UNIT_CONVERSION_AUDIT.md.
/**
 * @brief Convert the selected freshly parsed hydraulic input fields to internal units once.
 *
 * Requires valid flow_units. Converts seepage project rain rate to ft/s in both systems; GPM/MGD
 * flow fields to cfs; metric node/link lengths/areas and subcatchment width to feet/ft2 with legacy
 * divide rounding. Leaves functional/tabular storage coefficients, raw xsect_geom values and
 * catchment area/infiltration/depression storage in authored units for at-use conversion. Not
 * idempotent; caller skips for GeoPackage internal-unit records and never applies twice.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 * @param[in] n_nodes Nonnegative node count bounded by all node/subtype columns.
 * @param[in] n_links Nonnegative link count bounded by base/subtype arrays.
 * @param[in] n_subcatch Nonnegative subcatchment count bounded by width array.
 */
static void convert_inputs_to_internal(SimulationContext& ctx, int n_nodes, int n_links,
                                       int n_subcatch) {
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const auto usz = static_cast<std::size_t>(us);

    // Rainfall-dimensioned inputs convert in BOTH unit systems, so they must be
    // handled before the US early-out below.
    //
    // That early-out is keyed on the LENGTH factor being 1, which is the right
    // test for lengths, areas and flows: US input arrives in feet and cfs, which
    // are already the internal units. It is the WRONG test for [LOSSES] seepage,
    // which arrives in in/hr in both systems while the solver consumes ft/s —
    // UCF(RAINFALL) is 43200 for US, not 1. Skipping it left the rate 43200×
    // too large, and the loss then saturated at the availability cap: measured
    // −67 % routing continuity on a model whose only seepage was one conduit at
    // 0.20 in/hr. Legacy converts it unconditionally (link.c conduit_validate,
    // `seepRate /= UCF(RAINFALL)`), which is what this restores.
    {
        const double rain0 = ucf::Ucf[ucf::RAINFALL][usz];
        if (rain0 != 1.0) {
            auto& CD = ctx.link_subtypes.conduits;
            for (int j = 0; j < n_links; ++j) {
                if (ctx.links.type[static_cast<std::size_t>(j)] != LinkType::CONDUIT)
                    continue;
                const int cr = ctx.link_subtypes.conduit_row(j);
                if (cr >= 0)
                    CD.seep_rate[static_cast<std::size_t>(cr)] /= rain0;
            }
        }
    }

    const double inv_len = ucf::Ucf_inv[ucf::LENGTH][usz];
    if (inv_len == 1.0) {
        // US units: lengths are already internal feet, but flow-dimension
        // inputs are in the deck's FLOW_UNITS — a GPM or MGD deck still
        // needs the Qcf division legacy applies to every parsed flow
        // (link.c:352-353 `x[4]/UCF(FLOW)`, node.c divider cutoff). Skipping
        // it left q0/q_limit/cutoff in user units: a 2.6 MGD MaxFlow acted
        // as a 2.6 cfs cap (small-orifice: pipe held to 1.68 instead of
        // 4.02 cfs and the whole storage drawdown diverged).
        const double qcf_us = ucf::Qcf[static_cast<std::size_t>(ctx.options.flow_units)];
        if (qcf_us != 1.0) {
            for (int i = 0; i < n_nodes; ++i) {
                if (ctx.nodes.type[static_cast<std::size_t>(i)] != NodeType::DIVIDER)
                    continue;
                const int r = ctx.node_subtypes.divider_row(i);
                if (r >= 0)
                    ctx.node_subtypes.dividers.cutoff[static_cast<std::size_t>(r)] /= qcf_us;
            }
            for (int j = 0; j < n_links; ++j) {
                const auto uj = static_cast<std::size_t>(j);
                if (ctx.links.type[uj] != LinkType::CONDUIT)
                    continue;
                ctx.links.q0[uj] /= qcf_us;
                ctx.links.q_limit[uj] /= qcf_us;
            }
        }
        return;
    }

    // PARITY: legacy converts metric input to internal feet by DIVIDING by the
    // forward factor (internal = display / UCF, e.g. m / 0.3048), NOT multiplying
    // by the precomputed reciprocal (display * (1/0.3048)). The two differ by up
    // to 1 ULP (e.g. 223.48/0.3048 = 733.2020997375328 vs *recip 733.2020997375326),
    // which breaks the exact flatness of an initial water surface (h1==h2) and
    // seeds a spurious sign-flip/clamp flow in the dynamic-wave solve. Divide by
    // the forward length factor here (one-time at parse — no hot-loop cost) to
    // match legacy bit-for-bit. See UnitConversion.hpp ("internal = display / Ucf").
    // Same divide convention for area (legacy node.c:154 `/ (UCF_L*UCF_L)`), flow
    // (`/ Qcf`), and rainfall (`/ UCF(RAINFALL)`).
    const double len = ucf::Ucf[ucf::LENGTH][usz];
    const double len2 = len * len;
    const double qcf = ucf::Qcf[static_cast<std::size_t>(ctx.options.flow_units)];
    const double rain = ucf::Ucf[ucf::RAINFALL][usz];

    // --- Nodes: elevations/depths → ft, ponded area → ft², stage/cutoff ---
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ctx.nodes.invert_elev[ui] /= len;
        ctx.nodes.full_depth[ui] /= len;
        ctx.nodes.init_depth[ui] /= len;
        ctx.nodes.sur_depth[ui] /= len;
        ctx.nodes.ponded_area[ui] /= len2;
        ctx.nodes.storage_area[ui] /= len2;
        ctx.nodes.rim_depth[ui] /= len; // display-only, but still a length
        if (ctx.nodes.type[ui] == NodeType::OUTFALL) {
            const int r = ctx.node_subtypes.outfall_row(i);
            if (r >= 0 && ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)] ==
                              OutfallType::FIXED)
                ctx.node_subtypes.outfalls.param[static_cast<std::size_t>(r)] /= len;
        }
        if (ctx.nodes.type[ui] == NodeType::DIVIDER) {
            const int r = ctx.node_subtypes.divider_row(i);
            if (r >= 0)
                ctx.node_subtypes.dividers.cutoff[static_cast<std::size_t>(r)] /= qcf;
        }
        // Functional storage A(d) = a0 + a1·d^a2 coefficients are NOT
        // pre-converted. PARITY: legacy keeps them in USER units and converts
        // per call inside storage_getVolume/getSurfArea/getDepth (node.c:895,
        // 944, 778) using the TRUNCATED SI VOLUME factor 0.02832 ≠ 0.3048³
        // (swmm5.c:157), which is FP-distinguishable from evaluating
        // pre-converted internal coefficients. Node.cpp mirrors that per-call
        // regime, so the parsed user-unit values must stay as-is. Tabulated
        // storage (curve >= 0) likewise self-converts at lookup.
    }

    // --- Links: cross-section geometry, length, offsets, flow limits ---
    for (int j = 0; j < n_links; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const XsectShape shp = ctx.links.xsect_shape[uj];
        // geom1 (full depth/diameter) — always a length, every shape.
        ctx.links.xsect_y_full[uj] /= len;
        // geom2 (width) — a length for every shape EXCEPT FORCE_MAIN, whose
        // geom2 is the Hazen-Williams C-factor / Darcy-Weisbach roughness
        // height (saved to r_bot in the xsect loop). For shapes that derive
        // w_max from y_full the input is overwritten, so converting is harmless.
        if (shp != XsectShape::FORCE_MAIN)
            ctx.links.xsect_w_max[uj] /= len;
        // geom3 (y_bot/r_bot) — a length only for these three shapes; for
        // RECT_OPEN it is a sides flag and for TRAPEZOIDAL/TRIANGULAR/POWER a
        // side slope/exponent (dimensionless) — leave those.
        if (shp == XsectShape::RECT_TRIANG || shp == XsectShape::RECT_ROUND ||
            shp == XsectShape::MODBASKETHANDLE)
            ctx.links.xsect_y_bot[uj] /= len;

        if (ctx.links.type[uj] == LinkType::CONDUIT) {
            const int cr = ctx.link_subtypes.conduit_row(j);
            const auto ucr = static_cast<std::size_t>(cr);
            if (cr >= 0 && ctx.link_subtypes.conduits.length[ucr] > 0.0)
                ctx.link_subtypes.conduits.length[ucr] /= len;
            ctx.links.q0[uj] /= qcf;
            ctx.links.q_limit[uj] /= qcf;
        }
        // Offsets are length-dimension; crest lives on the weir/outlet row.
        ctx.links.offset1[uj] /= len;
        ctx.links.offset2[uj] /= len;
        const int wr = ctx.link_subtypes.weir_row(j);
        if (wr >= 0) {
            ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)] /= len;
            // legacy link_setParams: Weir.roadWidth = x[7] / UCF(LENGTH)
            ctx.link_subtypes.weirs.road_width[static_cast<std::size_t>(wr)] /= len;
        } else {
            const int olr = ctx.link_subtypes.outlet_row(j);
            if (olr >= 0)
                ctx.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)] /= len;
        }
    }

    // --- Subcatchments: width → ft.  Area/infiltration/depression storage are
    //     converted at init/at-use and intentionally excluded here. ---
    for (int s = 0; s < n_subcatch; ++s)
        ctx.subcatches.width[static_cast<std::size_t>(s)] /= len;
}

// ---------------------------------------------------------------------------
// Internal (feet/cfs/ft³) → display unit conversion — exact inverse of
// convert_inputs_to_internal above.
// ---------------------------------------------------------------------------
// The .inp writer must emit values in the project's display units, but the
// engine stores them internally in feet/cfs after parse. Without this, every
// save dumps internal feet and the next open re-applies the m→ft factor, so
// repeated save/open cycles multiply length-dimensioned fields by 3.28084 each
// time (the "exploding model" bug). Mirrors convert_inputs_to_internal
// FIELD-FOR-FIELD with the forward UCF in place of its reciprocal — keep the
// two in lock-step. US models have len == 1.0 → early return (no-op).
void convert_internal_to_display(SimulationContext& ctx) {
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const auto usz = static_cast<std::size_t>(us);

    // Mirror of the hoist in convert_inputs_to_internal: seepage is in/hr in
    // both unit systems, so it converts even when lengths do not.
    {
        const double rain0 = ucf::Ucf[ucf::RAINFALL][usz];
        if (rain0 != 1.0) {
            auto& CD = ctx.link_subtypes.conduits;
            for (int j = 0; j < ctx.n_links(); ++j) {
                if (ctx.links.type[static_cast<std::size_t>(j)] != LinkType::CONDUIT)
                    continue;
                const int cr = ctx.link_subtypes.conduit_row(j);
                if (cr >= 0)
                    CD.seep_rate[static_cast<std::size_t>(cr)] *= rain0;
            }
        }
    }

    const double len = ucf::Ucf[ucf::LENGTH][usz];
    if (len == 1.0) {
        // US units: lengths are display-identical, but GPM/MGD flow fields
        // were divided by Qcf on the way in (see convert_inputs_to_internal)
        // and must be multiplied back for writer round-trips.
        const double qcf_us = ucf::Qcf[static_cast<std::size_t>(ctx.options.flow_units)];
        if (qcf_us != 1.0) {
            for (int i = 0; i < ctx.n_nodes(); ++i) {
                if (ctx.nodes.type[static_cast<std::size_t>(i)] != NodeType::DIVIDER)
                    continue;
                const int r = ctx.node_subtypes.divider_row(i);
                if (r >= 0)
                    ctx.node_subtypes.dividers.cutoff[static_cast<std::size_t>(r)] *= qcf_us;
            }
            for (int j = 0; j < ctx.n_links(); ++j) {
                const auto uj = static_cast<std::size_t>(j);
                if (ctx.links.type[uj] != LinkType::CONDUIT)
                    continue;
                ctx.links.q0[uj] *= qcf_us;
                ctx.links.q_limit[uj] *= qcf_us;
            }
        }
        return;
    }

    const double area = len * len;
    const double flow = ucf::Qcf[static_cast<std::size_t>(ctx.options.flow_units)];
    const double rain = ucf::Ucf[ucf::RAINFALL][usz];

    const int n_nodes = ctx.n_nodes();
    const int n_links = ctx.n_links();
    const int n_subcatch = ctx.subcatch_names.size();

    // --- Nodes ---
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        ctx.nodes.invert_elev[ui] *= len;
        ctx.nodes.full_depth[ui] *= len;
        // Not an input field (the open records it, already internal), but the writers restore it.
        if (ui < ctx.nodes.full_depth_authored.size())
            ctx.nodes.full_depth_authored[ui] *= len;
        ctx.nodes.init_depth[ui] *= len;
        ctx.nodes.sur_depth[ui] *= len;
        ctx.nodes.ponded_area[ui] *= area;
        ctx.nodes.storage_area[ui] *= area;
        ctx.nodes.rim_depth[ui] *= len; // display-only, but still a length
        if (ctx.nodes.type[ui] == NodeType::OUTFALL) {
            const int r = ctx.node_subtypes.outfall_row(i);
            if (r >= 0 && ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)] ==
                              OutfallType::FIXED)
                ctx.node_subtypes.outfalls.param[static_cast<std::size_t>(r)] *= len;
        }
        if (ctx.nodes.type[ui] == NodeType::DIVIDER) {
            const int r = ctx.node_subtypes.divider_row(i);
            if (r >= 0)
                ctx.node_subtypes.dividers.cutoff[static_cast<std::size_t>(r)] *= flow;
        }
        // Functional storage A(d) = a0 + a1·d^a2 coefficients stay in USER
        // units end-to-end (see convert_inputs_to_internal — legacy converts
        // per call in node.c), so there is nothing to back-convert; the .inp
        // writer emits the stored values directly.
    }

    // --- Links ---
    for (int j = 0; j < n_links; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const XsectShape shp = ctx.links.xsect_shape[uj];
        ctx.links.xsect_y_full[uj] *= len;
        if (shp != XsectShape::FORCE_MAIN)
            ctx.links.xsect_w_max[uj] *= len;
        if (shp == XsectShape::RECT_TRIANG || shp == XsectShape::RECT_ROUND ||
            shp == XsectShape::MODBASKETHANDLE)
            ctx.links.xsect_y_bot[uj] *= len;

        if (ctx.links.type[uj] == LinkType::CONDUIT) {
            const int cr = ctx.link_subtypes.conduit_row(j);
            const auto ucr = static_cast<std::size_t>(cr);
            if (cr >= 0 && ctx.link_subtypes.conduits.length[ucr] > 0.0)
                ctx.link_subtypes.conduits.length[ucr] *= len;
            ctx.links.q0[uj] *= flow;
            ctx.links.q_limit[uj] *= flow;
        }
        ctx.links.offset1[uj] *= len;
        ctx.links.offset2[uj] *= len;
        const int wr = ctx.link_subtypes.weir_row(j);
        if (wr >= 0) {
            ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)] *= len;
            ctx.link_subtypes.weirs.road_width[static_cast<std::size_t>(wr)] *= len;
        } else {
            const int olr = ctx.link_subtypes.outlet_row(j);
            if (olr >= 0)
                ctx.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)] *= len;
        }
        // Pump startup/shutoff depths — mirror the display→internal conversion
        // applied at load (the "/= ucf_len" block in resolve_cross_references).
        // Without this the writer dumps internal feet, inflating them ×3.28084
        // per save/open cycle on SI projects.
        const int pr = ctx.link_subtypes.pump_row(j);
        if (pr >= 0) {
            const auto upr = static_cast<std::size_t>(pr);
            if (ctx.link_subtypes.pumps.startup[upr] > 0.0)
                ctx.link_subtypes.pumps.startup[upr] *= len;
            if (ctx.link_subtypes.pumps.shutoff[upr] > 0.0)
                ctx.link_subtypes.pumps.shutoff[upr] *= len;
        }
    }

    // --- Subcatchments ---
    for (int s = 0; s < n_subcatch; ++s)
        ctx.subcatches.width[static_cast<std::size_t>(s)] *= len;
}

// ============================================================================
// convert_internal_to_authored()
// ============================================================================
// resolve_cross_references applies two parse-time normalisations that mutate
// authored link data in place: (1) adverse-slope conduits are reversed under
// DYNWAVE/FV (node1/node2, offset1/offset2, q0 sign, inlet/outlet losses;
// direction = -1), and (2) in LINK_OFFSETS=ELEVATION mode every offset/crest
// is rewritten as a depth above its node invert. Neither was undone by the
// .inp writer, so Open → Save silently swapped adverse conduits and wrote
// depths under an ELEVATION header (destroying offsets on the next open).
// Legacy SWMM-GUI never hit this because it exports its own object model, not
// engine state. This is the exact inverse; call it on a COPY.
/**
 * @brief Detect hydraulic input normalizations requiring inverse serialization conversion.
 *
 * Does not perform conversion or inspect all unit factors; callers separately decide display-unit
 * conversion.
 *
 * @param[in] ctx Borrowed coherent base link/type/direction/shape arrays and offset convention.
 * @return True for ELEVATION offsets, any negative direction flag, positive sediment depth on
 *     FILLED_CIRCULAR conduit or a node full depth the open raised to a link's crown.
 */
bool needs_authored_conversion(const SimulationContext& ctx) {
    if (ctx.options.link_offsets == 1)
        return true;
    for (int j = 0; j < ctx.n_links(); ++j)
        if (ctx.links.direction[static_cast<std::size_t>(j)] < 0)
            return true;
    // A node the open raised to a link's crown is saved at the depth it states.
    for (const double d : ctx.nodes.full_depth_authored)
        if (!std::isnan(d))
            return true;
    // A partly filled circular conduit carries its sediment bump in offset1/2
    // (resolve_cross_references, legacy link.c:1072-1077); the file must get
    // the authored offsets back.
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] == LinkType::CONDUIT &&
            ctx.links.xsect_shape[uj] == XsectShape::FILLED_CIRCULAR &&
            ctx.links.xsect_y_bot[uj] > 0.0)
            return true;
    }
    return false;
}

namespace {

/// Whether the routing model reverses adverse conduits: DYNWAVE, as legacy does, and FV (see the
/// reversal in resolve_cross_references).
bool reverses_adverse_slopes(const SimulationContext& ctx) {
    return ctx.options.routing_model == RoutingModel::DYNWAVE ||
           ctx.options.routing_model == RoutingModel::FV;
}

/// Reverse conduit @p j (matching legacy conduit_reverse in link.c): swap its end nodes, offsets
/// and inlet/outlet losses, negate its initial flow and slope, and flip its direction.
void reverse_conduit(SimulationContext& ctx, int j) {
    const auto uj = static_cast<std::size_t>(j);
    std::swap(ctx.links.node1[uj], ctx.links.node2[uj]);
    std::swap(ctx.links.offset1[uj], ctx.links.offset2[uj]);
    ctx.links.direction[uj] *= -1;
    ctx.links.q0[uj] = -ctx.links.q0[uj];
    const int cr = ctx.link_subtypes.conduit_row(j);
    if (cr >= 0) {
        const auto ucr = static_cast<std::size_t>(cr);
        std::swap(ctx.link_subtypes.conduits.loss_inlet[ucr],
                  ctx.link_subtypes.conduits.loss_outlet[ucr]);
        ctx.link_subtypes.conduits.slope[ucr] = -ctx.link_subtypes.conduits.slope[ucr];
    }
}

} // namespace

// Un-reverse adverse-slope conduits. Offsets/losses travel with their node, so
// swapping both pairs keeps them aligned. Vertices were never touched by the
// reversal and stay as authored. Safe on a live editing context: the GUI runs
// simulations from a separately opened engine, never from the edit context.
/**
 * @brief Undo adverse-slope conduit reversal in a context used for authoring.
 *
 * Swaps end nodes/offsets and inlet/outlet loss coefficients, negates initial flow/slope, sets
 * direction=1. Leaves vertex order and runtime flow arrays unchanged. No solver/cache
 * reinitialization or lifecycle guard; use a writer copy or a separate edit context, not an
 * actively routed network.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 * @return Number of negative-direction conduits restored.
 */
int restore_authored_orientation(SimulationContext& ctx) {
    int n = 0;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT || ctx.links.direction[uj] >= 0)
            continue;
        std::swap(ctx.links.node1[uj], ctx.links.node2[uj]);
        std::swap(ctx.links.offset1[uj], ctx.links.offset2[uj]);
        ctx.links.q0[uj] = -ctx.links.q0[uj];
        ctx.links.direction[uj] = 1;
        const int cr = ctx.link_subtypes.conduit_row(j);
        if (cr >= 0) {
            const auto ucr = static_cast<std::size_t>(cr);
            std::swap(ctx.link_subtypes.conduits.loss_inlet[ucr],
                      ctx.link_subtypes.conduits.loss_outlet[ucr]);
            ctx.link_subtypes.conduits.slope[ucr] = -ctx.link_subtypes.conduits.slope[ucr];
        }
        ++n;
    }
    return n;
}

int reverse_adverse_conduits(SimulationContext& ctx) {
    if (!reverses_adverse_slopes(ctx))
        return 0;
    int n = 0;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const int cr = ctx.link_subtypes.conduit_row(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT || cr < 0 ||
            ctx.links.xsect_shape[uj] == XsectShape::DUMMY ||
            !(ctx.link_subtypes.conduits.slope[static_cast<std::size_t>(cr)] < 0.0))
            continue;
        reverse_conduit(ctx, j);
        ++n;
    }
    return n;
}

/**
 * @brief Undo conduit orientation, sediment offsets and elevation-offset normalization.
 *
 * Intended for a serialization copy after convert_internal_to_display: most geometric authoring
 * fields are then display lengths while xsect_y_bot remains internal feet. Restores direction,
 * subtracts sediment depth times project length factor, and adds node invert to nonpump depth
 * offsets/crest fields for ELEVATION convention. Mutates in place without an idempotency flag;
 * repeated calls can corrupt authoring values. Does not write files or update running solver
 * caches.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 */
void convert_internal_to_authored(SimulationContext& ctx) {
    const int n_links = ctx.n_links();
    const int n_nodes = ctx.n_nodes();

    // (1) Orientation.
    restore_authored_orientation(ctx);

    // (1a) Node full depth: the open raised it to a connected link's crown (legacy link_validate);
    // the file keeps the depth the model states. Converted with full_depth when display units are.
    for (int n = 0; n < n_nodes; ++n) {
        const auto un = static_cast<std::size_t>(n);
        if (un < ctx.nodes.full_depth_authored.size() &&
            !std::isnan(ctx.nodes.full_depth_authored[un]))
            ctx.nodes.full_depth[un] = ctx.nodes.full_depth_authored[un];
    }

    // (1b) FILLED_CIRCULAR: resolve_cross_references raised both offsets by the
    // sediment depth yBot (legacy link.c:1072-1077) so the hydraulics see the
    // effective invert. Restore the AUTHORED offsets before the ELEVATION step
    // below reads them. xsect_y_bot stays in internal ft, while the offsets are
    // in display units iff convert_internal_to_display() ran on this copy —
    // which is exactly when the LENGTH factor is not 1 — so scaling yBot by that
    // factor is right in both unit systems.
    {
        const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        const double len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(us)];
        for (int j = 0; j < n_links; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (ctx.links.type[uj] != LinkType::CONDUIT ||
                ctx.links.xsect_shape[uj] != XsectShape::FILLED_CIRCULAR)
                continue;
            const double dz = ctx.links.xsect_y_bot[uj] * len;
            ctx.links.offset1[uj] -= dz;
            ctx.links.offset2[uj] -= dz;
        }
    }

    // (2) Depth → elevation (inverse of the two ELEV_OFFSET passes above).
    if (ctx.options.link_offsets != 1)
        return;
    for (int j = 0; j < n_links; ++j) {
        const auto uj = static_cast<std::size_t>(j);
        const LinkType lt = ctx.links.type[uj];
        if (lt == LinkType::PUMP)
            continue;
        const int n1 = ctx.links.node1[uj];
        const int n2 = ctx.links.node2[uj];
        const bool ok1 = n1 >= 0 && n1 < n_nodes;
        const bool ok2 = n2 >= 0 && n2 < n_nodes;
        const double inv1 = ok1 ? ctx.nodes.invert_elev[static_cast<std::size_t>(n1)] : 0.0;
        const double inv2 = ok2 ? ctx.nodes.invert_elev[static_cast<std::size_t>(n2)] : 0.0;

        if (lt == LinkType::CONDUIT) {
            if (ok1)
                ctx.links.offset1[uj] += inv1;
            if (ok2)
                ctx.links.offset2[uj] += inv2;
        } else if (lt == LinkType::ORIFICE) {
            if (ok1)
                ctx.links.offset1[uj] += inv1;
        } else if (lt == LinkType::WEIR || lt == LinkType::OUTLET) {
            const int wr = ctx.link_subtypes.weir_row(j);
            const int olr = (wr < 0) ? ctx.link_subtypes.outlet_row(j) : -1;
            double* crest =
                (wr >= 0)
                    ? &ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)]
                    : (olr >= 0
                           ? &ctx.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)]
                           : nullptr);
            if (crest && ok1)
                *crest += inv1;
        }
    }
}

// ============================================================================
// validate_virtual_junctions()
// ============================================================================
// Refactored engine only — see plans/VIRTUAL_JUNCTION_IMPLEMENTATION_PLAN.md §6.
// Runs after conduit slope computation and adverse-slope reversal so the
// attachment orientation observed here is final. The per-node rules live in
// edit::vj_rule_violation (shared with the C API set-virtual/split/fuse
// operations); each violated rule produces its own error code so callers can
// render actionable messages.
/**
 * @brief Validate virtual-junction topology and apply accepted derived geometry.
 *
 * Requires resolved final conduit orientation/slopes and aligned node flags. Reports unsupported
 * routing once unless DYNWAVE/FV, then each virtual node's shared vj_rule_violation. Rule-passing
 * nodes receive pipe-crown full depth and zero surcharge/ponding even if a model-level routing
 * diagnostic exists. No error_code assignment, automatic rollback or full inlet-specific
 * validation.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 */
static void validate_virtual_junctions(SimulationContext& ctx) {
    const int n_nodes = ctx.nodes.count();

    bool any = false;
    for (int i = 0; i < n_nodes; ++i) {
        if (ctx.nodes.is_virtual[static_cast<std::size_t>(i)]) {
            any = true;
            break;
        }
    }
    if (!any)
        return;

    // Rule 8 (model-level): only meaningful under dynamic-wave routing.
    // ==DYNWAVE audit: virtual junctions are meaningful under DW and are
    // EXACT under FV (they become plain interior faces), so FV joins DW here.
    if (ctx.options.routing_model != RoutingModel::DYNWAVE &&
        ctx.options.routing_model != RoutingModel::FV) {
        for (int i = 0; i < n_nodes; ++i) {
            if (ctx.nodes.is_virtual[static_cast<std::size_t>(i)]) {
                ctx.errors.push_back(format_error(ERR_VJ_ROUTING_MODEL, ctx.node_names.name_of(i)));
                break;
            }
        }
    }

    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (!ctx.nodes.is_virtual[ui])
            continue;
        const int code = edit::vj_rule_violation(ctx, i);
        if (code != 0) {
            ctx.errors.push_back(format_error(code, ctx.node_names.name_of(i)));
            continue;
        }
        // Derived geometry: full depth = shared pipe crown, no surcharge
        // depth, no ponding. The JUNCTION-only full-depth raise below is
        // skipped for virtual nodes (exact by construction).
        edit::vj_apply_derived_geometry(ctx, i);
    }
}

// ============================================================================
// Inlet reference resolution + validate_inlet_junctions()
// ============================================================================
// Refactored engine only — see
// plans/INLET_JUNCTION_IMPLEMENTATION_PLAN_2026-09-05.md §2.4/§4.8. Runs with
// validate_virtual_junctions, after slope computation and adverse-slope
// reversal, so the attachment orientation observed here is final.

namespace {

/**
 * @brief Collect the first two conduit ends touching a node and count all touches.
 *
 * @param[in] ctx Borrowed coherent link endpoints/types.
 * @param[in] node_idx Stored node key, not model-range validated.
 * @param[out] link_a First touching conduit index or -1.
 * @param[out] link_b Second touching conduit index or -1.
 * @return Number of touching conduit ends; a self-loop counts twice, and later touches still
 *     increase the total.
 */
int ij_attached_conduits(const SimulationContext& ctx, int node_idx, int& link_a, int& link_b) {
    link_a = link_b = -1;
    int touches = 0;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT)
            continue;
        const int ends[2] = {ctx.links.node1[uj], ctx.links.node2[uj]};
        for (const int n : ends) {
            if (n != node_idx)
                continue;
            if (touches == 0)
                link_a = j;
            else if (touches == 1)
                link_b = j;
            ++touches;
        }
    }
    return touches;
}

/**
 * @brief Resolve a STREET conduit's retained section name against street definitions.
 *
 * Returns -1 for non-STREET/missing name; does not inspect conduit subtype or inlet placement.
 *
 * @param[in] ctx Borrowed coherent link shape/name and street-name stores.
 * @param[in] link_idx Model link index; invalid index safely returns -1.
 * @return First ASCII-insensitive matching street index, otherwise -1.
 */
int ij_street_of_link(const SimulationContext& ctx, int link_idx) {
    if (link_idx < 0 || link_idx >= ctx.n_links())
        return -1;
    const auto uj = static_cast<std::size_t>(link_idx);
    if (ctx.links.xsect_shape[uj] != XsectShape::STREET_XSECT)
        return -1;
    if (uj >= ctx.links.pump_curve_name.size())
        return -1;
    const std::string& sname = ctx.links.pump_curve_name[uj];
    if (sname.empty())
        return -1;
    for (int s = 0; s < ctx.streets.count(); ++s)
        if (ieq(ctx.streets.names[static_cast<std::size_t>(s)], sname))
            return s;
    return -1;
}

/**
 * @brief Test whether an inlet design is one of the two drop families.
 *
 * @param[in] ctx Borrowed aligned inlet names/type strings.
 * @param[in] design_idx Design index; invalid values return false.
 * @return True for exact stored DROP_GRATE/DROP_CURB, false otherwise.
 */
bool ij_is_drop_design(const SimulationContext& ctx, int design_idx) {
    if (design_idx < 0 || design_idx >= ctx.inlets.count())
        return false;
    const std::string& t = ctx.inlets.inlet_type[static_cast<std::size_t>(design_idx)];
    return t == "DROP_GRATE" || t == "DROP_CURB";
}

} // namespace

/**
 * @brief Bind custom inlet curves, deferred placement names and host street references.
 *
 * CUSTOM requires DIVERSION/RATING curve, otherwise errors. Clears pending design/capture names
 * after attempted resolution; node-host capture cannot be absent/self/virtual. Determines host
 * conduit/street for either usage host kind. A conduit-hosted usage whose design the host shape
 * cannot take appends WARNING 12 and is erased; node-host incompatibility remains for explicit
 * validation. Incremental mutations persist despite later errors; no runtime inlet solver
 * initialization.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 */
static void resolve_inlet_references(SimulationContext& ctx) {
    // --- CUSTOM designs: capture curve name → index + kind ---
    for (int i = 0; i < ctx.inlets.count(); ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.inlets.inlet_type[ui] != "CUSTOM")
            continue;
        const int c = ctx.find_curve(ctx.inlets.curve_id[ui]);
        if (c < 0) {
            ctx.push_row_error(format_error(ERR_NAME, ctx.inlets.curve_id[ui]), "INLETS",
                               ctx.inlets.names[ui]);
            continue;
        }
        const TableType tt = ctx.tables[c].type;
        if (tt == TableType::CURVE_DIVERSION)
            ctx.inlets.curve_kind[ui] = 1;
        else if (tt == TableType::CURVE_RATING)
            ctx.inlets.curve_kind[ui] = 2;
        else {
            // Legacy drops the usage (WARN12); the curve itself is the defect,
            // so report it against the only curve-specific parse code we have.
            ctx.push_row_error(format_error(ERR_CURVE_SEQUENCE, ctx.inlets.curve_id[ui],
                                            "(a custom inlet needs a DIVERSION or RATING curve)"),
                               "INLETS", ctx.inlets.names[ui]);
            continue;
        }
        ctx.inlets.curve_index[ui] = c;
    }

    // --- Usage rows: pending names, host conduit, street, shape ---
    std::vector<int> removed;
    for (int r = 0; r < ctx.inlet_usages.count(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        auto& U = ctx.inlet_usages;
        const int host_node = U.node_host[ur];

        if (host_node >= 0) {
            const std::string& node_name = ctx.node_names.name_of(host_node);
            // Design name → index (625).
            if (!U.pending_design_name[ur].empty()) {
                int di = -1;
                for (int i = 0; i < ctx.inlets.count(); ++i)
                    if (ieq(ctx.inlets.names[static_cast<std::size_t>(i)],
                            U.pending_design_name[ur])) {
                        di = i;
                        break;
                    }
                // At the [INLET_JUNCTIONS] row when the open fails (benchmarks #10).
                if (di < 0)
                    ctx.push_row_error(format_error(ERR_IJ_DESIGN, node_name,
                                                    "('" + U.pending_design_name[ur] + "')"),
                                       "INLET_JUNCTIONS", node_name);
                U.design_index[ur] = di;
                U.pending_design_name[ur].clear();
            }
            // Capture node name → index (627): must exist, differ from the
            // host, and be a real (non-virtual) node.
            if (!U.pending_capture_name[ur].empty()) {
                const int ci = ctx.node_names.find(U.pending_capture_name[ur]);
                const bool bad = (ci < 0) || (ci == host_node) ||
                                 ctx.nodes.is_virtual[static_cast<std::size_t>(ci)] != 0;
                if (bad)
                    ctx.push_row_error(format_error(ERR_IJ_CAPTURE_NODE, node_name,
                                                    "('" + U.pending_capture_name[ur] + "')"),
                                       "INLET_JUNCTIONS", node_name);
                U.node_index[ur] = bad ? -1 : ci;
                U.pending_capture_name[ur].clear();
            }
        } else if (!U.pending_capture_name[ur].empty()) {
            // Conduit-hosted row whose capture node was a forward reference
            // in [INLET_USAGE]: bind it now, ERR_NAME (legacy
            // inlet_readUsageParams parity) if the node never appeared.
            const int ci = ctx.node_names.find(U.pending_capture_name[ur]);
            if (ci < 0)
                ctx.push_row_error(format_error(ERR_NAME, U.pending_capture_name[ur]),
                                   "INLET_USAGE", ctx.link_names.name_of(U.link_index[ur]));
            U.node_index[ur] = ci;
            U.pending_capture_name[ur].clear();
        }

        // Street geometry always comes from the host conduit's cross-section,
        // never from the row (plan §4.8) — so it is resolved for both host
        // kinds and stays -1 when that conduit is not a street.
        const int host_link = (host_node >= 0)
                                  ? edit::ij_host_conduit(ctx, /*host_kind=*/1, host_node)
                                  : U.link_index[ur];
        U.street_index[ur] = ij_street_of_link(ctx, host_link);

        // Shape compatibility, LINK-hosted rows only. Legacy removes an
        // incompatible conduit usage with WARNING 12 (inlet.c inlet_validate)
        // rather than refusing the model, so the row is warned about here and
        // erased below: neither the inlet solver nor the Street Inlet Flow
        // Summary sees it. A node-hosted row keeps its design: an inlet
        // junction has a dedicated rule (623) which validate_inlet_junctions
        // below reports, and removing the row here would mask it behind 633.
        if (host_node < 0 && U.design_index[ur] >= 0 &&
            !edit::ij_usage_shape_ok(ctx, U.design_index[ur], host_link)) {
            ctx.warnings.push_back(format_warning(
                WARN_INLET_REMOVED,
                (host_link >= 0) ? ctx.link_names.name_of(host_link) : std::string()));
            removed.push_back(r);
        }
    }
    // Last row first, so the indices still to erase stay valid.
    for (auto it = removed.rbegin(); it != removed.rend(); ++it)
        ctx.inlet_usages.erase_row(*it);
}

/**
 * @brief Report inlet-junction routing/usage/host incompatibilities after reference binding.
 *
 * Requires virtual-junction checks already run. Refuses FV because its virtual-node splice loses
 * the sink; requires a valid usage and two touching conduits, then checks design/shape on both and
 * duplicate conduit-attribute usage. Drop designs use their own RECT_OPEN/TRAPEZOIDAL rule. Appends
 * diagnostics only; does not remove nodes/usages, clear flags or fix topology.
 *
 * @param[in,out] ctx Coherent model context modified incrementally; caller serializes
 *     parsing/initialization and supplies aligned name/data columns.
 */
static void validate_inlet_junctions(SimulationContext& ctx) {
    const int n_nodes = ctx.nodes.count();
    for (int i = 0; i < n_nodes; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ui >= ctx.nodes.is_inlet.size() || !ctx.nodes.is_inlet[ui])
            continue;
        const std::string& name = ctx.node_names.name_of(i);

        // Rule 619 (the virtual-junction routing rule) admits FV because the
        // FV mesh splices a virtual junction out at construction; an inlet
        // junction cannot be spliced out — its capture sink needs the node —
        // so under FV it is refused here. KINWAVE/STEADY already fail 619 in
        // validate_virtual_junctions.
        if (ctx.options.routing_model == RoutingModel::FV) {
            ctx.errors.push_back(
                format_error(ERR_VJ_ROUTING_MODEL, name,
                             "(an inlet junction needs DYNWAVE: the finite-volume mesh splices "
                             "virtual junctions out and would drop the inlet)"));
            continue;
        }

        // Rule 633: the node must own a usage row. The virtual-junction rules
        // (609/611/613/617/619) already ran for this node in
        // validate_virtual_junctions — is_inlet implies is_virtual.
        const int row = ctx.inlet_usages.find_by_node_host(i);
        if (row < 0 || ctx.inlet_usages.design_index[static_cast<std::size_t>(row)] < 0) {
            ctx.errors.push_back(format_error(ERR_IJ_NO_USAGE, name));
            continue;
        }

        int j1 = -1, j2 = -1;
        if (ij_attached_conduits(ctx, i, j1, j2) != 2)
            continue; // 609 already reported

        // Rule 623: both conduits carry the street section the inlet needs.
        const int design = ctx.inlet_usages.design_index[static_cast<std::size_t>(row)];
        if (!edit::ij_usage_shape_ok(ctx, design, j1) || !edit::ij_usage_shape_ok(ctx, design, j2))
            ctx.errors.push_back(
                format_error(ERR_IJ_NOT_STREET, name,
                             ij_is_drop_design(ctx, design)
                                 ? "(a drop inlet needs RECT_OPEN or TRAPEZOIDAL conduits)"
                                 : ""));

        // Rule 629: no conduit-attribute inlet on the same pair (double capture).
        if (ctx.inlet_usages.find_by_link(j1) >= 0 || ctx.inlet_usages.find_by_link(j2) >= 0)
            ctx.errors.push_back(format_error(ERR_IJ_USAGE_ON_PAIR, name));
    }
}

// Virtual-junction initial-state seeding (issue #156)
// [VIRTUAL_JUNCTIONS] carries no init-depth column, so VJs started dry
// regardless of their neighbors — a deck whose real nodes define an
// initial pool began with a hole at every splice (found by the mixed-flow
// study P0 verification: a station VJ drained the Aureli initial pool).
// Seed each VJ head by distance-weighted linear interpolation between the
// nearest NON-virtual nodes reached by walking its spliced conduit chain
// in both directions. Decks without VJs (or with all-dry neighbors) are
// bitwise untouched.
//
// DYNWAVE ONLY, and that restriction is measured, not cautionary. Under FV
// the initial condition does not live in the node state: Router::initFv
// lays each conduit's cells at a UNIFORM DEPTH taken from links.depth (the
// average of the two end-node depths), and only overrides that where one
// bank is dry across a bed step. Seeding the node alone therefore starts
// the run with a VJ head that its own adjacent cells contradict, and the
// junction coupling drives the difference: measured on the study's e3
// deck (a pressurized 0.094 m pipe, FV_SLOT_CELERITY 300), the flow-
// routing continuity error went 0.000% -> -19.133% and VJ99's head
// excursion reached 4371 m. Making FV benefit needs the level-surface
// both-wet cell projection that Router::initFv deliberately does not do
// (see the comment block there, and the P0 verification's open issue 2);
// that is its own change with its own gates, so FV is left exactly as it
// was rather than half-seeded.
//
// Called twice. At post-parse (resolve_cross_references) so a caller that has
// only opened the model sees the seeded state, and again from
// SWMMEngine::initialize once the outfall stages are set: at post-parse an
// outfall has depth 0, so a chain ending at a FIXED outfall was interpolated
// to the outfall INVERT, a wedge tapering to dry where the real nodes define
// a pool. On the SWASHES bend chain (0.4 m junction, 0.4 m stage) that wedge
// under INERTIAL_DAMPING NONE flooded the first junction at 718 CMS on a
// 2.5 CMS inflow (#227). The second pass recomputes every seeded head from
// the real endpoints, so the first pass's values never feed it.
void seed_virtual_junction_heads(SimulationContext& ctx) {
    const int n_nodes = ctx.n_nodes();
    const int n_links = ctx.n_links();
    if (ctx.options.routing_model == RoutingModel::DYNWAVE) {
        // Incident CONDUITS per node (VJ splices are conduit-only by
        // validation; a VJ with conduit-degree != 2 is left unseeded here and
        // rejected later by the mesh builder / DW vjunc validation).
        std::vector<std::array<int, 2>> inc(static_cast<std::size_t>(n_nodes), {-1, -1});
        std::vector<int> inc_n(static_cast<std::size_t>(n_nodes), 0);
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.type[uj] != LinkType::CONDUIT)
                continue;
            for (int nd : {ctx.links.node1[uj], ctx.links.node2[uj]}) {
                if (nd < 0 || nd >= n_nodes)
                    continue;
                auto und = static_cast<std::size_t>(nd);
                if (ctx.nodes.is_virtual[und] == 0)
                    continue;
                if (inc_n[und] < 2)
                    inc[und][inc_n[und]] = j;
                ++inc_n[und];
            }
        }
        auto walk = [&](int start_vj, int via_link, double& head_out, double& dist_out,
                        bool& wet_out) -> bool {
            int node = start_vj, link = via_link;
            double dist = 0.0;
            for (int guard = 0; guard <= n_links; ++guard) {
                auto ul = static_cast<std::size_t>(link);
                const int cr = ctx.link_subtypes.conduit_row(link);
                dist += (cr >= 0) ? ctx.link_subtypes.conduits.length[static_cast<std::size_t>(cr)]
                                  : 0.0;
                const int other =
                    (ctx.links.node1[ul] == node) ? ctx.links.node2[ul] : ctx.links.node1[ul];
                if (other < 0 || other >= n_nodes)
                    return false;
                auto uo = static_cast<std::size_t>(other);
                if (ctx.nodes.is_virtual[uo] == 0) {
                    head_out = ctx.nodes.head[uo];
                    dist_out = dist;
                    wet_out = ctx.nodes.depth[uo] > 0.0;
                    return true;
                }
                if (inc_n[uo] != 2)
                    return false;
                link = (inc[uo][0] == link) ? inc[uo][1] : inc[uo][0];
                if (link < 0)
                    return false;
                node = other;
            }
            return false; // cycle of VJs (rejected elsewhere)
        };
        for (int i = 0; i < n_nodes; ++i) {
            auto ui = static_cast<std::size_t>(i);
            if (ctx.nodes.is_virtual[ui] == 0 || inc_n[ui] != 2)
                continue;
            double hA = 0.0, dA = 0.0, hB = 0.0, dB = 0.0;
            bool wetA = false, wetB = false;
            const bool okA = walk(i, inc[ui][0], hA, dA, wetA);
            const bool okB = walk(i, inc[ui][1], hB, dB, wetB);
            // A dry node's head is just its invert — interpolating between two
            // dry endpoints with differing inverts would MANUFACTURE water on a
            // dry deck (P1 verification finding: vj_fv_invert_collision seeded
            // 1 ft from nothing). Seeding requires at least one WET endpoint.
            if (!(okA && wetA) && !(okB && wetB))
                continue;
            double head;
            if (okA && okB) {
                const double dt_sum = dA + dB;
                head = (dt_sum > 0.0) ? (hA * dB + hB * dA) / dt_sum : 0.5 * (hA + hB);
            } else if (okA) {
                head = hA;
            } else if (okB) {
                head = hB;
            } else {
                continue;
            }
            const double depth = head - ctx.nodes.invert_elev[ui];
            if (depth > 0.0) {
                // init_depth is the field that SURVIVES: SWMMEngine::initialize
                // calls NodeData::reset_state(), which re-derives depth,
                // old_depth and head from init_depth on every cold start. A
                // seeding that wrote only depth/head was visible to a caller
                // that just opened the model and gone by the first routing
                // step — measured on the study's e4 deck, where base and
                // seeded binaries produced byte-identical .out files.
                ctx.nodes.init_depth[ui] = depth;
                ctx.nodes.depth[ui] = depth;
                ctx.nodes.old_depth[ui] = depth;
                ctx.nodes.head[ui] = head;
            }
        }
    }
}

namespace {

/// The circles XSECT_GEOMETRY EXACT compiles, keyed by (batch shape, y_full, w_max), the only
/// inputs buildLegacyBoundary reads: every link with the same diameter shares one section.
struct ExactCircles {
    std::map<std::tuple<int, double, double>, int> memo;             ///< key -> slot
    std::map<std::tuple<int, double, double>, PendingSection> ahead; ///< compiled in parallel
};

/// Whether link @p j is a CIRCULAR or FORCE_MAIN conduit, orifice or weir: the links
/// XSECT_GEOMETRY EXACT compiles.
bool is_exact_circle_link(const SimulationContext& ctx, int j) {
    const auto uj = static_cast<std::size_t>(j);
    const auto lt = ctx.links.type[uj];
    const int type = link::translateShape(ctx.links.xsect_shape[uj]);
    return (lt == LinkType::CONDUIT || lt == LinkType::ORIFICE || lt == LinkType::WEIR) &&
           (type == static_cast<int>(XSectShape::CIRCULAR) ||
            type == static_cast<int>(XSectShape::FORCE_MAIN));
}

/// Builds and compiles, in parallel, every distinct circle among @p links, from the same
/// setParams values and key resolve_standard_section uses; it still takes them in link order.
void compile_exact_circles_ahead(SimulationContext& ctx, const std::vector<int>& links,
                                 ExactCircles& cache) {
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double ucf_len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(us)];
    std::vector<PendingSection*> order;
    for (const int j : links) {
        const auto uj = static_cast<std::size_t>(j);
        if (!is_exact_circle_link(ctx, j))
            continue;
        const int type = link::translateShape(ctx.links.xsect_shape[uj]);
        XSectParams xs;
        const double p[4] = {ctx.links.xsect_geom1[uj], ctx.links.xsect_geom2[uj],
                             ctx.links.xsect_geom3[uj], ctx.links.xsect_geom4[uj]};
        if (xsect::setParams(xs, type, p, ucf_len) != 0 || !(xs.a_full > 0.0) || xs.type != type)
            continue;
        const auto [it, fresh] = cache.ahead.try_emplace({xs.type, xs.y_full, xs.w_max});
        if (!fresh)
            continue;
        it->second.boundary_rc =
            xsboundary::buildLegacyBoundary(static_cast<XSectShape>(xs.type), xs, it->second.elems)
                ? 0
                : 1;
        order.push_back(&it->second);
    }
    compile_pending(order, ctx.options.num_threads);
}

/// Full-flow values of a section, as the resolver writes them onto a link.
struct SectionFull {
    double y_full = 0.0, w_max = 0.0, yw_max = 0.0;
    double a_full = 0.0, r_full = 0.0, s_full = 0.0, s_max = 0.0;
};

/// What resolve_standard_section found.
enum class StandardSection {
    RESOLVED, ///< values in @c out
    REFUSED,  ///< xsect::setParams cannot build a section from Geom1-4 (legacy ERROR 119)
    NO_AREA,  ///< setParams left the fields to the caller (DUMMY): no full area
};

/// The resolver's body for every shape xsect::setParams describes on its own: the section from
/// the link's raw Geom1-4, its bottom fields written onto the link, and under XSECT_GEOMETRY
/// EXACT a CIRCULAR or FORCE_MAIN link compiled as a true circle, its slot taken and its full
/// values taken from that circle. Shared by the deck open, swmm_link_set_xsect and an
/// XSECT_GEOMETRY change on an opened model, so each computes the section the same way.
StandardSection resolve_standard_section(SimulationContext& ctx, int j, ExactCircles& cache,
                                         SectionFull& out) {
    const auto uj = static_cast<std::size_t>(j);
    const XsectShape shape = ctx.links.xsect_shape[uj];
    // SINGLE SOURCE OF TRUTH: delegate every self-contained shape to the
    // legacy-faithful xsect::setParams. Feed the RAW [XSECTIONS] Geom1–4
    // (display units, never overwritten) plus the length ucf, exactly as
    // legacy xsect_setParams expects — setParams divides only the
    // length-valued params by ucf and leaves slopes / size-codes /
    // C-factors raw. Reading raw geom (not the derived working fields)
    // makes setup idempotent and identical across the INP and
    // programmatic-builder paths. (LinkData::XsectShape is renumbered vs
    // the legacy/batch XSectShape, so translate first.)
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double ucf_len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(us)];
    XSectParams xs;
    double p[4] = {ctx.links.xsect_geom1[uj], ctx.links.xsect_geom2[uj], ctx.links.xsect_geom3[uj],
                   ctx.links.xsect_geom4[uj]};
    // Legacy link_readXsectParams ignores Geom3 and Geom4 of an open rectangle that is
    // not a conduit (link.c:255).
    if (shape == XsectShape::RECT_OPEN && ctx.links.type[uj] != LinkType::CONDUIT)
        p[2] = p[3] = 0.0;
    const int rc = xsect::setParams(xs, link::translateShape(shape), p, ucf_len);
    if (rc != 0)
        return StandardSection::REFUSED;
    if (!(xs.a_full > 0.0))
        return StandardSection::NO_AREA;
    out.y_full = xs.y_full;
    out.w_max = xs.w_max;
    out.yw_max = xs.yw_max;
    out.a_full = xs.a_full;
    out.r_full = xs.r_full;
    out.s_full = xs.s_full;
    out.s_max = xs.s_max;
    ctx.links.xsect_y_bot[uj] = xs.y_bot;
    ctx.links.xsect_a_bot[uj] = xs.a_bot;
    ctx.links.xsect_s_bot[uj] = xs.s_bot;
    ctx.links.xsect_r_bot[uj] = xs.r_bot;
    // legacy conduit_validate (link.c:1037): a Darcy-Weisbach
    // force main's Geom2 is a roughness HEIGHT in inches (mm on
    // an SI deck) and is brought to feet here — the equivalent
    // Manning n and every per-step friction factor read it as
    // feet. It stayed in inches, so the D-W force-main decks
    // (extran1-forcemain-dw, routing-force-main-dw,
    // force-main-reynolds, user1/user4-force-main-dw) ran with a
    // 12x roughness height. The H-W C-factor is unitless.
    if (shape == XsectShape::FORCE_MAIN &&
        ctx.options.force_main_eqn == static_cast<int>(forcemain::FrictionModel::DARCY_WEISBACH)) {
        ctx.links.xsect_r_bot[uj] /= ucf::Ucf[ucf::RAINDEPTH][static_cast<std::size_t>(us)];
    }

    // EXACT compiles only CIRCULAR and FORCE_MAIN. Those are rebuilt
    // as a true circle; the tabulated shapes LegacyShapeBoundary can
    // also rebuild come from EPA's 21-26-point width tables, and that
    // polyline comes out 2-8% smaller in area than each shape's own
    // catalogue (egg -4.5%, basket-handle -8.3%, standard ellipse
    // -5.1%, measured at full depth). Compiling them would leave the
    // full values below (from the catalogue) disagreeing with the
    // geometry the solver routes through; taking the full values from
    // the polyline instead would cut their capacity by 4-12%. So they
    // stay on their LEGACY tables until there is better source
    // geometry for them.
    const bool exact_circle = xs.type == static_cast<int>(XSectShape::CIRCULAR) ||
                              xs.type == static_cast<int>(XSectShape::FORCE_MAIN);
    if (ctx.options.xsect_geometry != XsectGeometryMode::EXACT || !exact_circle)
        return StandardSection::RESOLVED;

    const auto key = std::tuple<int, double, double>{xs.type, xs.y_full, xs.w_max};
    const auto memo = cache.memo.find(key);
    if (memo != cache.memo.end()) {
        ctx.links.xsect_cheb_idx[uj] = memo->second;
    } else {
        PendingSection own;
        const auto ahead = cache.ahead.find(key);
        PendingSection& ps = ahead != cache.ahead.end() ? ahead->second : own;
        if (&ps == &own) {
            own.boundary_rc =
                xsboundary::buildLegacyBoundary(static_cast<XSectShape>(xs.type), xs, own.elems)
                    ? 0
                    : 1;
            compile_pending({&own}, 1);
        }
        if (ps.boundary_rc == 0 && ps.rc == 0) {
            const int slot = take_cheb_slot(ctx, j, false);
            ctx.cheb_sections[static_cast<std::size_t>(slot)] = std::move(ps.cs);
            ctx.cheb_boundaries[static_cast<std::size_t>(slot)] = std::move(ps.elems);
            ctx.links.xsect_cheb_idx[uj] = slot;
            cache.memo.emplace(key, slot);
        } else {
            // LEGACY already evaluates this shape correctly, so the link
            // keeps its tables (xsect_cheb_idx stays -1); the user asked
            // for EXACT and is told.
            ctx.warnings.push_back(
                format_warning(openswmm::WARN_XSECT_EXACT_FALLBACK, ctx.link_names.name_of(j)));
        }
    }
    // The full values must describe the geometry the solver
    // routes through, as they do for POLYGON. setParams' values
    // are the LEGACY ones, and for FORCE_MAIN its section factor
    // is the Hazen-Williams A*R^0.63 (issue #166), so full flow
    // would come out 5-8% high for small mains under EXACT too.
    const int ci = ctx.links.xsect_cheb_idx[uj];
    if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.cheb_sections.size()) {
        const auto& cs = ctx.cheb_sections[static_cast<std::size_t>(ci)];
        out.a_full = cs.a_full;
        out.r_full = cs.r_full;
        out.s_full = cs.s_full;
        out.s_max = cs.s_max;
        out.yw_max = cs.yw_max;
    }
    return StandardSection::RESOLVED;
}

} // namespace

namespace {

/// The tables of a CUSTOM section: SHAPE curve @p tbl (x = depth / full depth,
/// y = width / full depth) at full depth @p y_full (ft).
transect::TransectData custom_section_table(const std::string& name, const Table& tbl,
                                            double y_full) {
    double w_max_norm = 0.0;
    for (std::size_t i = 0; i < tbl.y.size(); ++i) {
        if (tbl.y[i] > w_max_norm)
            w_max_norm = tbl.y[i];
    }
    transect::TransectData ctd;
    ctd.name = name;
    ctd.y_full = y_full;
    ctd.a_full = 0.0; // Computed by buildCustomTables
    ctd.r_full = 0.0;
    ctd.w_max = w_max_norm * y_full; // an estimate; buildCustomTables sets the true value
    transect::buildCustomTables(ctd, y_full, tbl.x.data(), tbl.y.data(),
                                static_cast<int>(tbl.x.size()));
    return ctd;
}

/// The full-flow values of a CUSTOM section tabulated in ctx.transect_tables[@p ti].
XSectParams custom_full_values(const SimulationContext& ctx, int ti, double y_full) {
    XSectParams xs;
    xs.type = link::translateShape(XsectShape::CUSTOM);
    link::applyTabulatedXSectParams(xs, ctx.transect_tables[static_cast<std::size_t>(ti)], y_full,
                                    ti);
    return xs;
}

} // namespace

void build_street_table(const SimulationContext& ctx, int s, transect::TransectData& td) {
    const auto su = static_cast<std::size_t>(s);
    const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    // legacy street_readParams DIVIDES by UCF(LENGTH) (street.c:125-132);
    // multiplying by the inverse differs by an ulp in SI
    const double ucf_len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(us)];
    street::StreetParams sp;
    sp.width = ctx.streets.t_crown[su] / ucf_len;
    sp.curb_height = ctx.streets.h_curb[su] / ucf_len;
    sp.slope = ctx.streets.sx[su] / 100.0; // % → fraction
    sp.roughness = ctx.streets.n_road[su];
    sp.gutter_depression = ctx.streets.gutter_depres[su] / ucf_len;
    sp.gutter_width = ctx.streets.gutter_width[su] / ucf_len;
    sp.sides = ctx.streets.sides[su];
    sp.back_width = ctx.streets.back_width[su] / ucf_len;
    sp.back_slope = ctx.streets.back_slope[su] / 100.0; // % → fraction
    sp.back_roughness = ctx.streets.back_n[su];
    street::buildTransect(sp, td);
}

void resolve_cross_references(SimulationContext& ctx) {
    // -------------------------------------------------------------------------
    // Final counts → allocate SoA arrays to exact size
    // -------------------------------------------------------------------------
    const int n_nodes = ctx.node_names.size();
    const int n_links = ctx.link_names.size();
    const int n_subcatch = ctx.subcatch_names.size();
    const int n_gages = ctx.gage_names.size();
    const int n_polluts = ctx.pollutant_names.size();

    // Ensure all SoA arrays match final counts (handles forward-declared objects)
    if (ctx.nodes.count() != n_nodes)
        ctx.nodes.resize(n_nodes);
    if (ctx.links.count() != n_links)
        ctx.links.resize(n_links);
    if (ctx.subcatches.count() != n_subcatch)
        ctx.subcatches.resize(n_subcatch);
    if (ctx.gages.count() != n_gages)
        ctx.gages.resize(n_gages);

    // Allocate quality matrices now that all counts are final
    if (n_polluts > 0) {
        // Only (re)allocate the pollutant definition arrays if the count
        // actually changed — resize_pollutants() zero-fills, so calling it
        // unconditionally here would wipe the concentrations (Crain/Cgw/
        // Crdii/Cdwf/Cinit/Kdecay/units) already parsed by handle_pollutants.
        // Mirrors the guarded node/link/subcatch resizes above.
        if (ctx.pollutants.n_pollutants() != n_polluts)
            ctx.pollutants.resize_pollutants(n_polluts);
        ctx.nodes.resize_quality(n_polluts);
        ctx.links.resize_quality(n_polluts);
        // Guarded (iteration 4): resize_quality() zero-fills, and the
        // subcatchment conc array already carries the [LOADINGS] initial
        // buildup parsed by handle_loadings — an unconditional call here
        // wiped it. Same rationale as the pollutant-definition guard above.
        if (ctx.subcatches.conc_n_pollutants != n_polluts ||
            static_cast<int>(ctx.subcatches.conc.size()) != n_subcatch * n_polluts)
            ctx.subcatches.resize_quality(n_polluts);
        ctx.nodes.resize_loads(n_polluts);
        ctx.links.resize_loads(n_polluts);
    }

    // -------------------------------------------------------------------------
    // Display → internal (feet) unit conversion — must run before any derived
    // geometry/head/conveyance computation below.
    // -------------------------------------------------------------------------
    // A GeoPackage stores hydraulic fields already in internal units (its
    // canonical form); converting again would be wrong (and the non-invertible
    // ×0.3048 would also break bit-exact round-trip). The .inp path leaves the
    // flag false and converts here as before.
    if (!ctx.gpkg_units_internal)
        convert_inputs_to_internal(ctx, n_nodes, n_links, n_subcatch);

    // Spatial coordinate arrays
    const auto un = static_cast<std::size_t>(n_nodes);
    if (ctx.spatial.node_x.size() < un)
        ctx.spatial.node_x.resize(un, 0.0);
    if (ctx.spatial.node_y.size() < un)
        ctx.spatial.node_y.resize(un, 0.0);

    const auto ul = static_cast<std::size_t>(n_links);
    if (ctx.spatial.link_x.size() < ul)
        ctx.spatial.link_x.resize(ul, 0.0);
    if (ctx.spatial.link_y.size() < ul)
        ctx.spatial.link_y.resize(ul, 0.0);

    const auto us = static_cast<std::size_t>(n_subcatch);
    if (ctx.spatial.subcatch_x.size() < us)
        ctx.spatial.subcatch_x.resize(us, 0.0);
    if (ctx.spatial.subcatch_y.size() < us)
        ctx.spatial.subcatch_y.resize(us, 0.0);

    const auto ug = static_cast<std::size_t>(n_gages);
    if (ctx.spatial.gage_x.size() < ug)
        ctx.spatial.gage_x.resize(ug, 0.0);
    if (ctx.spatial.gage_y.size() < ug)
        ctx.spatial.gage_y.resize(ug, 0.0);

    if (ctx.spatial.link_vertices_x.size() < ul)
        ctx.spatial.link_vertices_x.resize(ul);
    if (ctx.spatial.link_vertices_y.size() < ul)
        ctx.spatial.link_vertices_y.resize(ul);
    if (ctx.spatial.subcatch_polygon_x.size() < us)
        ctx.spatial.subcatch_polygon_x.resize(us);
    if (ctx.spatial.subcatch_polygon_y.size() < us)
        ctx.spatial.subcatch_polygon_y.resize(us);

    // -------------------------------------------------------------------------
    // Slice IO-3: Resolve every external-file slot to an absolute path.
    // Runs BEFORE load_external_timeseries_files so the loader can read
    // each file's resolved path directly from `tbl.file_path.absolute`.
    // -------------------------------------------------------------------------
    const std::string inp_dir = openswmm::io::parentDir(ctx.inp_file_path);
    resolve_external_file_slots(ctx, inp_dir);
    // An undefined snowpack is ERROR 209 at its row, as legacy reports an undefined name
    // (benchmarks #10 P9b c-names); a row from no .inp has no line.
    const auto validate_snow_rows = [&](const auto& rows, const char* section) {
        for (const auto& [key, row] : rows)
            if (!ieq(row.pack, "NONE") && ctx.snowpack_names.find(row.pack) < 0)
                ctx.push_error_at(
                    token_error(ERR_NAME, row.pack, "[" + std::string(section) + "] snowpack"),
                    section, row.line);
    };
    validate_snow_rows(ctx.snowpacks.mesh_config.defaults, "2D_SNOW_DEFAULTS");
    validate_snow_rows(ctx.snowpacks.mesh_config.cells, "2D_SNOW");
    if (const auto error = ctx.snowpacks.config.parameters.validate(); !error.empty())
        ctx.errors.push_back("[UEB_OPTIONS] " + error);
    if (!ctx.snowpacks.config.met_file.empty()) {
        const auto error = ctx.snowpacks.meteorology.load(ctx.snowpacks.config.met_file.absolute);
        if (!error.empty())
            ctx.errors.push_back(error);
    }

    // -------------------------------------------------------------------------
    // Load external FILE-referenced timeseries from disk
    // -------------------------------------------------------------------------
    // Timeseries with FILE references (e.g., rainfall .dat files) need to be
    // loaded into memory before any date offset or gage resolution.
    const auto _pt_extfiles0 = perf::now();
    {
        // One parse-once cache shared by BOTH external-file loaders: a
        // multi-column file referenced by any number of timeseries and rain
        // gages is read from disk exactly once per resolve pass (plan
        // MULTICOLUMN_SERIES_SINGLE_READ_2026-08-17 §5). Freed at the end of
        // this scope — every consumer has copied its column into its own
        // x/y arrays by then.
        MultiColumnFileCache series_file_cache;
        load_external_timeseries_files(ctx, inp_dir, series_file_cache);

        // ---------------------------------------------------------------------
        // Load external FILE-source rain-gage data (standard SWMM rain files).
        // Must run after resolve_external_file_slots (for absolute paths) and
        // after options parsing (needs the simulation window to bound retained
        // records).
        // ---------------------------------------------------------------------
        load_external_rain_files_impl(ctx, series_file_cache);
    }
    if (perf::enabled())
        perf::sec_res_extfiles += perf::since(_pt_extfiles0);

    // -------------------------------------------------------------------------
    // Timeseries date offset resolution
    // -------------------------------------------------------------------------
    // Rows authored without a date are elapsed times anchored at the
    // simulation start (legacy input.c:170 seeds every series' lastDate with
    // StartDate + StartTime before parsing). The parser stored those rows
    // relative to 0 and counted them in Table::n_relative; add start_date to
    // exactly those rows here so absolute OADate lookups work. Rows past
    // n_relative carry explicit dates and must NOT move — the old x[0] < 366
    // heuristic shifted a whole mixed series, pushing its dated rows ~107
    // years out. rel_anchor records the offset currently baked in, which
    // makes a re-resolve idempotent and re-anchors by the delta if
    // START_DATE was edited between resolves.
    for (std::size_t t = 0; t < ctx.tables.tables.size(); ++t) {
        auto& tbl = ctx.tables.tables[t];
        if (tbl.type != TableType::TIMESERIES)
            continue;
        if (tbl.n_relative <= 0)
            continue;

        const double start = ctx.options.start_date;
        const double delta = start - tbl.rel_anchor;
        if (delta == 0.0)
            continue;
        const std::size_t n = std::min(tbl.x.size(), static_cast<std::size_t>(tbl.n_relative));
        for (std::size_t k = 0; k < n; ++k)
            tbl.x[k] += delta;
        tbl.rel_anchor = start;
    }

    // -------------------------------------------------------------------------
    // Gage timeseries re-resolution
    // -------------------------------------------------------------------------
    // Start of the name-binding region: gage/co-gage, subcatchment outlet and
    // gage, storage and outfall and pump curves, external-inflow series. These
    // are the find_timeseries/find_curve callers.
    const auto _pt_tables0 = perf::now();
    // If RAINGAGES section appeared before TIMESERIES, ts_index will be -1.
    // Re-resolve using the stored ts_name.
    for (int g = 0; g < n_gages; ++g) {
        auto ug = static_cast<std::size_t>(g);
        if (ctx.gages.ts_index[ug] < 0 && ctx.gages.source[ug] == RainSource::TIMESERIES &&
            !ctx.gages.ts_name[ug].empty()) {
            ctx.gages.ts_index[ug] = ctx.find_timeseries(ctx.gages.ts_name[ug]);
            // Legacy readGageSeriesFormat refuses a series not in [TIMESERIES] with ERROR 209
            // naming it, InpWriter's '*' for a gage with no series too; v6 ran the gage without
            // rain, silently (benchmarks #10).
            if (ctx.gages.ts_index[ug] < 0)
                ctx.push_row_error(format_error(ERR_NAME, ctx.gages.ts_name[ug]), "RAINGAGES",
                                   ctx.gage_names.name_of(g));
        }

        // SR-1a: late resolution for [SOFT_RAINGAGES] TIMESERIES spread names.
        if (ug < ctx.soft_rain.spread_ts.size() &&
            ctx.soft_rain.spread_ts[ug] < 0 &&
            !ctx.soft_rain.spread_ts_name[ug].empty()) {
            ctx.soft_rain.spread_ts[ug] = ctx.find_timeseries(ctx.soft_rain.spread_ts_name[ug]);
        }
    }

    // -------------------------------------------------------------------------
    // Subcatchment outlet re-resolution
    // -------------------------------------------------------------------------
    // If SUBCATCHMENTS parsed before JUNCTIONS/OUTFALLS, outlet_node will be -1.
    // Re-resolve using the stored outlet_name string.
    for (int s = 0; s < n_subcatch; ++s) {
        auto us = static_cast<std::size_t>(s);
        if (us >= ctx.subcatches.outlet_name.size())
            continue;
        const auto& name = ctx.subcatches.outlet_name[us];
        // `*`: the subcatchment delivers straight to 2D cells ([2D_SUBCATCHMENT_CELL_MAP]);
        // the open checks that it is mapped.
        if (name.empty() || name == "*")
            continue;

        // An outlet name matching BOTH a node and a subcatchment is ambiguous
        // (ERROR 108). Legacy raises it in subcatch_validate, i.e. only once
        // the input reads clean, so SWMMEngine::validate_project reports it;
        // here the outlet is just left unresolved.
        if (ctx.node_names.find(name) >= 0 && ctx.subcatch_names.find(name) >= 0) {
            continue;
        }

        // Already resolved during parsing — validate it
        if (ctx.subcatches.outlet_node[us] >= 0 && ctx.subcatches.outlet_node[us] < n_nodes) {
            continue;
        }
        if (ctx.subcatches.outlet_subcatch[us] >= 0 &&
            ctx.subcatches.outlet_subcatch[us] < n_subcatch) {
            continue;
        }

        // Try node first, then subcatchment
        int node_idx = ctx.node_names.find(name);
        if (node_idx >= 0) {
            ctx.subcatches.outlet_node[us] = node_idx;
            ctx.subcatches.outlet_subcatch[us] = -1;
        } else {
            int sub_idx = ctx.subcatch_names.find(name);
            if (sub_idx >= 0) {
                ctx.subcatches.outlet_subcatch[us] = sub_idx;
                ctx.subcatches.outlet_node[us] = -1;
            } else {
                // Outlet references neither a node nor a subcatchment — legacy
                // raises a fatal ERR_NAME (209 undefined object). Surface it so
                // the open fails instead of silently dropping the outlet.
                ctx.push_row_error(format_error(ERR_NAME, name), "SUBCATCHMENTS",
                                   ctx.subcatch_names.name_of(s));
            }
        }
    }

    // -------------------------------------------------------------------------
    // Subcatchment groundwater receiving-node re-resolution
    // -------------------------------------------------------------------------
    // [GROUNDWATER] normally precedes [JUNCTIONS], so handle_groundwater()
    // resolved the node against an empty name index and stored -1. The raw name
    // was captured in ctx.pending_gw_nodes for exactly this pass; the aquifer
    // likewise when [AQUIFERS] comes later. A name that still fails to resolve
    // is ERROR 209, as legacy gwater_readGroundwaterParams raises it
    // (gwater.c:223-226). It used to stay -1 silently: an unknown aquifer
    // switched the subcatchment's groundwater off, an unknown node sent the
    // flow to the subcatchment outlet instead.
    for (const auto& [si, nm] : ctx.pending_gw_aquifers) {
        if (si < 0 || si >= n_subcatch)
            continue;
        auto us = static_cast<std::size_t>(si);
        if (us >= ctx.subcatches.gw_aquifer.size() || ctx.subcatches.gw_aquifer[us] >= 0)
            continue;
        ctx.subcatches.gw_aquifer[us] = ctx.aquifer_names.find(nm);
        if (ctx.subcatches.gw_aquifer[us] < 0)
            ctx.push_row_error(format_error(ERR_NAME, nm), "GROUNDWATER",
                               ctx.subcatch_names.name_of(si));
    }
    ctx.pending_gw_aquifers.clear();
    for (const auto& [si, nm] : ctx.pending_gw_nodes) {
        if (si < 0 || si >= n_subcatch)
            continue;
        auto us = static_cast<std::size_t>(si);
        if (us >= ctx.subcatches.gw_node.size() || ctx.subcatches.gw_node[us] >= 0)
            continue;
        ctx.subcatches.gw_node[us] = ctx.node_names.find(nm);
        if (ctx.subcatches.gw_node[us] < 0)
            ctx.push_row_error(format_error(ERR_NAME, nm), "GROUNDWATER",
                               ctx.subcatch_names.name_of(si));
    }
    ctx.pending_gw_nodes.clear();

    // -------------------------------------------------------------------------
    // Subcatchment snow pack resolution
    // -------------------------------------------------------------------------
    // SUBCATCHMENTS is normally parsed before SNOWPACKS, so the snowpack index
    // could not be resolved at parse time. Resolve it here from the stored
    // name; without this the pack is never linked and never accumulates.
    for (int s = 0; s < n_subcatch; ++s) {
        auto us = static_cast<std::size_t>(s);
        if (us >= ctx.subcatches.snowpack_name.size())
            continue;
        const auto& name = ctx.subcatches.snowpack_name[us];
        if (name.empty())
            continue;
        if (ctx.subcatches.snowpack[us] >= 0)
            continue; // already resolved
        ctx.subcatches.snowpack[us] = ctx.snowpack_names.find(name);
        if (ctx.subcatches.snowpack[us] < 0)
            // Dangling reference: legacy resolves the pack while reading the
            // row (subcatch.c:171-174, project_findObject(SNOWMELT, tok[8]))
            // and raises fatal ERROR 209 when it is absent — the parser has
            // already excluded the "*" placeholder, so a stored name is
            // always a real reference. Falling through left the subcatchment
            // with no pack and no diagnostic: it simply never accumulated
            // snow, and a deck legacy refuses ran to completion. Mirrors the
            // IRREGULAR transect and CUSTOM curve checks.
            ctx.push_row_error(format_error(ERR_NAME, name), "SUBCATCHMENTS",
                               ctx.subcatch_names.name_of(s));
    }

    // -------------------------------------------------------------------------
    // Subcatchment gage re-resolution
    // -------------------------------------------------------------------------
    // If SUBCATCHMENTS parsed before RAINGAGES, gage indices may be -1. The
    // handler stored the gage NAME in gage_name for exactly this case: re-resolve
    // from the name, and raise a fatal ERR_NAME (209) if it names no defined gage
    // (legacy project.c behavior). A blank name means no gage assigned (allowed).
    for (int s = 0; s < n_subcatch; ++s) {
        auto us = static_cast<std::size_t>(s);
        int gi = ctx.subcatches.gage[us];
        if (gi >= 0 && gi < n_gages)
            continue; // already resolved and in range

        const auto& name =
            (us < ctx.subcatches.gage_name.size()) ? ctx.subcatches.gage_name[us] : std::string{};
        if (name.empty()) {
            ctx.subcatches.gage[us] = -1;
            continue;
        }
        int idx = ctx.gage_names.find(name);
        if (idx >= 0 && idx < n_gages) {
            ctx.subcatches.gage[us] = idx;
        } else {
            ctx.subcatches.gage[us] = -1;
            ctx.push_row_error(format_error(ERR_NAME, name), "SUBCATCHMENTS",
                               ctx.subcatch_names.name_of(s));
        }
    }

    // -------------------------------------------------------------------------
    // Gap #53: Co-gage detection (legacy gage_validate)
    // -------------------------------------------------------------------------
    // A gage sharing a TIMESERIES with an earlier gage copies that gage's
    // rainfall instead of reading the series itself — but only among USED
    // gages (one some subcatchment or [HYDROGRAPHS] group reads): legacy
    // gage_validate returns at once for an unused gage and skips unused
    // candidates for the primary. An unused primary never advances its
    // state (gage_setState returns for it), so a used gage pointed at one
    // would read a frozen rainfall (132-nodes-96-subs: RAINGAGE-3, unused,
    // shares EXTREME with RAINGAGE-5, which every subcatchment reads).
    // Placed after the subcatchment gage re-resolution above so the usage
    // test sees resolved indices.
    {
        std::vector<uint8_t> used(static_cast<std::size_t>(n_gages), 0);
        for (int s2 = 0; s2 < n_subcatch; ++s2) {
            const int gi = ctx.subcatches.gage[static_cast<std::size_t>(s2)];
            if (gi >= 0 && gi < n_gages)
                used[static_cast<std::size_t>(gi)] = 1;
        }
        for (const auto& gname : ctx.unit_hyds.gage_names) {
            const int gi = ctx.gage_names.find(gname);
            if (gi >= 0 && gi < n_gages)
                used[static_cast<std::size_t>(gi)] = 1;
        }
        std::unordered_map<int, int> first_on_ts; // ts index -> first USED gage
        first_on_ts.reserve(static_cast<std::size_t>(n_gages));
        for (int gj = 0; gj < n_gages; ++gj) {
            auto ugj = static_cast<std::size_t>(gj);
            ctx.gages.co_gage_index[ugj] = -1;
            if (!used[ugj])
                continue;
            if (ctx.gages.source[ugj] != RainSource::TIMESERIES)
                continue;
            const int ts_j = ctx.gages.ts_index[ugj];
            if (ts_j < 0)
                continue;
            const auto ins = first_on_ts.emplace(ts_j, gj);
            if (!ins.second)
                ctx.gages.co_gage_index[ugj] = ins.first->second;
        }
    }

    // -------------------------------------------------------------------------
    // Storage curve name resolution
    // -------------------------------------------------------------------------
    for (int i = 0; i < n_nodes; ++i) {
        if (ctx.nodes.type[static_cast<std::size_t>(i)] != NodeType::STORAGE)
            continue;
        const int r = ctx.node_subtypes.storage_row(i);
        if (r < 0)
            continue;
        auto& S = ctx.node_subtypes.storages;
        const auto ur = static_cast<std::size_t>(r);
        if (S.curve[ur] < 0 && !S.curve_name[ur].empty()) {
            S.curve[ur] = ctx.find_curve(S.curve_name[ur]);
            if (S.curve[ur] < 0)
                ctx.push_row_error(format_error(ERR_NAME, S.curve_name[ur]), "STORAGE",
                                   ctx.node_names.name_of(i));
        }
    }

    // -------------------------------------------------------------------------
    // Outfall return destinations may precede SUBCATCHMENTS in ordinary INP order.
    // Retain the authored name through parsing; an unknown destination must not
    // silently turn a physical return into a system discharge.
    for (int r = 0; r < ctx.node_subtypes.outfalls.count(); ++r) {
        auto& outfalls = ctx.node_subtypes.outfalls;
        const auto& name = outfalls.route_to_name[r];
        if (name.empty() || outfalls.route_to[r] >= 0)
            continue;
        const int sc = ctx.subcatch_names.find(name);
        if (sc < 0)
            ctx.push_row_error(format_error(ERR_NAME, name), "OUTFALLS",
                               ctx.node_names.name_of(outfalls.node_idx[r]));
        else
            outfalls.route_to[r] = sc;
    }

    // Outfall stage-data name resolution (TIDAL curve / TIMESERIES stage series)
    // -------------------------------------------------------------------------
    // [OUTFALLS] may precede [CURVES]/[TIMESERIES] in the .inp, so the handler
    // stores the raw name and defers resolution to here. Curves and timeseries
    // share one index space (ctx.tables), so an unresolved param of 0 would
    // silently alias whatever table happens to be first — hence -1 as the
    // sentinel and a fatal ERR_NAME on failure, matching legacy
    // outfall_readParams() (node.c:1345-1354).
    for (int i = 0; i < n_nodes; ++i) {
        if (ctx.nodes.type[static_cast<std::size_t>(i)] != NodeType::OUTFALL)
            continue;
        const int r = ctx.node_subtypes.outfall_row(i);
        if (r < 0)
            continue;
        auto& O = ctx.node_subtypes.outfalls;
        const auto ur = static_cast<std::size_t>(r);
        const bool is_tidal = (O.bc_type[ur] == OutfallType::TIDAL);
        if (!is_tidal && O.bc_type[ur] != OutfallType::TIMESERIES)
            continue;
        if (O.param[ur] >= 0.0)
            continue; // already resolved (e.g. via API)

        const std::string& nm = O.param_name[ur];
        const int t = nm.empty() ? -1 : (is_tidal ? ctx.find_curve(nm) : ctx.find_timeseries(nm));
        if (t < 0) {
            ctx.push_row_error(format_error(ERR_NAME, nm), "OUTFALLS", ctx.node_names.name_of(i));
            continue;
        }
        // Enforce the referent kind legacy got for free from separate
        // Curve[]/Tseries[] arrays: TIDAL wants a curve, TIMESERIES a series.
        const bool is_ts =
            (ctx.tables.tables[static_cast<std::size_t>(t)].type == TableType::TIMESERIES);
        if (is_tidal == is_ts) {
            ctx.push_row_error(format_error(ERR_NAME, nm), "OUTFALLS", ctx.node_names.name_of(i));
            continue;
        }
        O.param[ur] = static_cast<double>(t);
    }

    // -------------------------------------------------------------------------
    // Pump curve name resolution
    // -------------------------------------------------------------------------
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::PUMP)
            continue;
        const int pr = ctx.link_subtypes.pump_row(j);
        if (pr < 0)
            continue;
        const auto upr = static_cast<std::size_t>(pr);
        if (ctx.link_subtypes.pumps.curve[upr] >= 0)
            continue; // already resolved
        // Empty or "*" means no curve — an IDEAL pump (legacy link.c:1437).
        // "*" can still arrive here from the GeoPackage reader / API, which
        // store the raw name.
        if (ctx.links.pump_curve_name[uj].empty() || ctx.links.pump_curve_name[uj] == "*")
            continue;
        ctx.link_subtypes.pumps.curve[upr] = ctx.find_curve(ctx.links.pump_curve_name[uj]);
        if (ctx.link_subtypes.pumps.curve[upr] < 0)
            ctx.push_row_error(format_error(ERR_NAME, ctx.links.pump_curve_name[uj]), "PUMPS",
                               ctx.link_names.name_of(j));
    }

    // Outlet (TABULAR) rating curve name resolution — curve name stored in
    // pump_curve_name; resolved index stored in OutletData.curve.
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::OUTLET)
            continue;
        const int olr = ctx.link_subtypes.outlet_row(j);
        if (olr < 0)
            continue;
        const auto uolr = static_cast<std::size_t>(olr);
        int outlet_type = static_cast<int>(ctx.link_subtypes.outlets.outlet_type[uolr]);
        if (outlet_type < 2)
            continue; // FUNCTIONAL — no curve needed
        if (ctx.link_subtypes.outlets.curve[uolr] >= 0)
            continue; // already resolved
        if (ctx.links.pump_curve_name[uj].empty())
            continue;
        ctx.link_subtypes.outlets.curve[uolr] = ctx.find_curve(ctx.links.pump_curve_name[uj]);
        if (ctx.link_subtypes.outlets.curve[uolr] < 0)
            ctx.push_row_error(format_error(ERR_NAME, ctx.links.pump_curve_name[uj]), "OUTLETS",
                               ctx.link_names.name_of(j));
    }

    // Weir discharge-coefficient curve (legacy Weir.cdCurve, the [WEIRS]
    // line's 13th column) — same name slot, resolved into WeirData.cd_curve.
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::WEIR)
            continue;
        const int wr = ctx.link_subtypes.weir_row(j);
        if (wr < 0)
            continue;
        const auto uwr = static_cast<std::size_t>(wr);
        if (ctx.link_subtypes.weirs.cd_curve[uwr] >= 0)
            continue; // already resolved
        if (ctx.links.pump_curve_name[uj].empty() || ctx.links.pump_curve_name[uj] == "*")
            continue;
        ctx.link_subtypes.weirs.cd_curve[uwr] = ctx.find_curve(ctx.links.pump_curve_name[uj]);
        if (ctx.link_subtypes.weirs.cd_curve[uwr] < 0)
            ctx.push_row_error(format_error(ERR_NAME, ctx.links.pump_curve_name[uj]), "WEIRS",
                               ctx.link_names.name_of(j));
    }

    // Convert pump startup/shutoff depths from display units → internal (ft)
    {
        int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        double ucf_len = ucf::Ucf[ucf::LENGTH][us];
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.type[uj] != LinkType::PUMP)
                continue;
            const int pr = ctx.link_subtypes.pump_row(j);
            if (pr < 0)
                continue;
            const auto upr = static_cast<std::size_t>(pr);
            if (ctx.link_subtypes.pumps.startup[upr] > 0.0)
                ctx.link_subtypes.pumps.startup[upr] /= ucf_len;
            if (ctx.link_subtypes.pumps.shutoff[upr] > 0.0)
                ctx.link_subtypes.pumps.shutoff[upr] /= ucf_len;
        }
    }

    // NOTE: A centralised display→internal (feet) unit conversion for node and
    // cross-section geometry was prototyped here but reverted — see the audit
    // in docs/UNIT_CONVERSION_AUDIT.md.  Converting geometry in isolation made
    // SI routing continuity *worse* (dry −13.9% → −577%) because the hydraulic
    // core (volume / continuity accounting) carries compensating unit bugs that
    // were tuned to the un-converted (metres) geometry.  The full fix must
    // convert every field in the audit AND repair the exposed core accounting
    // together, validated by a metric (SI) regression model.

    // -------------------------------------------------------------------------
    // Node init_depth → head initialisation
    // -------------------------------------------------------------------------
    for (int i = 0; i < n_nodes; ++i) {
        ctx.nodes.head[i] = ctx.nodes.invert_elev[i] + ctx.nodes.init_depth[i];
        ctx.nodes.depth[i] = ctx.nodes.init_depth[i];
    }

    // No external-inflow timeseries resolution here: ExtInflowData carries no
    // index field, only ts_name, and InflowSolver::init resolves the name
    // itself (hydrology/Inflow.cpp). This used to run find_timeseries() once
    // per external inflow and discard the result.
    if (perf::enabled())
        perf::sec_res_tables += perf::since(_pt_tables0);

    // -------------------------------------------------------------------------
    // [INFLOWS] / [DWF] / [RDII] node re-resolution
    // -------------------------------------------------------------------------
    // The .inp reader reads these sections after every other one and refuses
    // a row whose node is undefined (InflowsHandler). A row from another
    // source (a GeoPackage, the API) may still name a node not yet resolved:
    // a name that still fails to resolve is a fatal input error, matching
    // legacy error_setInpError(ERR_NAME, ...) in inflow_readExtInflow/
    // inflow_readDwfInflow/rdii_readRdiiInflow.
    // Iterate backwards so erase() keeps remaining indices valid.
    {
        auto resolve_node_rows = [&ctx](auto& store, std::vector<int>& idx,
                                        const std::vector<std::string>& names,
                                        const char* section) {
            for (int i = store.count() - 1; i >= 0; --i) {
                auto ui = static_cast<std::size_t>(i);
                if (idx[ui] >= 0)
                    continue;
                const std::string& name = names[ui];
                if (!name.empty()) {
                    idx[ui] = ctx.node_names.find(name);
                    if (idx[ui] >= 0)
                        continue;
                    ctx.push_row_error(format_error(ERR_NAME, name), section, name);
                }
                store.erase(i); // never expose an unresolved row downstream
            }
        };
        resolve_node_rows(ctx.ext_inflows, ctx.ext_inflows.node_idx, ctx.ext_inflows.node_name,
                          "INFLOWS");
        resolve_node_rows(ctx.dwf_inflows, ctx.dwf_inflows.node_idx, ctx.dwf_inflows.node_name,
                          "DWF");
        resolve_node_rows(ctx.rdii_assigns, ctx.rdii_assigns.node_idx, ctx.rdii_assigns.node_name,
                          "RDII");
    }

    // -------------------------------------------------------------------------
    // [INFLOWS] baseline / [DWF] time pattern names (legacy inflow.c:124 and
    // :270, ERR_NAME). InflowSolver::init skips a name it cannot find, so a
    // deck naming patterns it never defines ran with unpatterned inflow.
    // -------------------------------------------------------------------------
    {
        std::unordered_map<std::string, int, CiHash, CiEqual> pattern_by_name;
        for (int k = 0; k < ctx.patterns.count(); ++k)
            pattern_by_name.emplace(ctx.patterns.names[static_cast<std::size_t>(k)], k);
        auto check = [&](const std::string& name, const char* section, const std::string& node) {
            if (!name.empty() && pattern_by_name.find(name) == pattern_by_name.end() &&
                ctx.declared_patterns.count(name) == 0)
                ctx.push_row_error(format_error(ERR_NAME, name), section, node);
        };
        for (int i = 0; i < ctx.ext_inflows.count(); ++i)
            check(ctx.ext_inflows.pattern_name[static_cast<std::size_t>(i)], "INFLOWS",
                  ctx.ext_inflows.node_name[static_cast<std::size_t>(i)]);
        // A pollutant inflow's type is CONCEN or MASS (legacy inflow.c ERR_KEYWORD otherwise;
        // InflowsHandler has already checked .inp rows). FLOW is what swmm_ext_inflow_add stores
        // when given no type: such a row runs as CONCEN and InpWriter writes it CONCEN.
        for (int i = 0; i < ctx.ext_inflows.count(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const std::string& type = ctx.ext_inflows.inflow_type[ui];
            if (ctx.pollutant_names.find(ctx.ext_inflows.constituent[ui]) >= 0 &&
                type != "CONCEN" && type != "MASS" && type != "FLOW")
                ctx.push_row_error(format_error(ERR_KEYWORD, type), "INFLOWS",
                                   ctx.ext_inflows.node_name[ui]);
        }
        for (int i = 0; i < ctx.dwf_inflows.count(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const std::string& node = ctx.dwf_inflows.node_name[ui];
            check(ctx.dwf_inflows.pat1[ui], "DWF", node);
            check(ctx.dwf_inflows.pat2[ui], "DWF", node);
            check(ctx.dwf_inflows.pat3[ui], "DWF", node);
            check(ctx.dwf_inflows.pat4[ui], "DWF", node);
        }
    }

    // -------------------------------------------------------------------------
    // [INITIAL_QUALITY] element + constituent resolution
    // -------------------------------------------------------------------------
    // The section may precede the node/link/pollutant sections, so the handler
    // stored raw names; resolve and classify here. Every failure is loud
    // (fatal on strict open) and the failing row is erased so downstream
    // consumers never see an unresolved entry. Iterate backwards so erase()
    // keeps remaining indices valid.
    {
        auto& iq = ctx.initial_quality;

        // U2: `[INITIAL_QUALITY] FILE <csv>` — append the sidecar's rows
        // (scope,element,constituent,value; comma or whitespace separated;
        // a header line whose value column is not numeric is skipped) so
        // they resolve below exactly like inline rows. Rows previously
        // loaded from the file are dropped first (re-resolve is idempotent).
        for (int i = iq.count() - 1; i >= 0; --i)
            if (static_cast<std::size_t>(i) < iq.from_file.size() &&
                iq.from_file[static_cast<std::size_t>(i)])
                iq.erase(i);
        if (!iq.file.empty()) {
            const std::string dir = openswmm::io::parentDir(ctx.inp_file_path);
            const std::string path = openswmm::io::resolveRelative(iq.file, dir);
            std::ifstream in(openswmm::io::utf8_path(path));
            if (!in.is_open()) {
                ctx.errors.push_back("[INITIAL_QUALITY] FILE '" + iq.file +
                                     "' not found or unreadable (" + path + ").");
            } else {
                std::string line;
                int lineno = 0;
                while (std::getline(in, line)) {
                    ++lineno;
                    for (char& ch : line)
                        if (ch == ',' || ch == ';' || ch == '\t')
                            ch = ' ';
                    auto tok = Tokenizer::tokenize(line);
                    if (tok.empty())
                        continue;
                    if (tok.size() < 4) {
                        ctx.errors.push_back("[INITIAL_QUALITY] FILE '" + iq.file + "' line " +
                                             std::to_string(lineno) +
                                             ": needs scope element constituent value.");
                        continue;
                    }
                    const std::string scope = Tokenizer::to_upper(tok[0]);
                    double v = 0.0;
                    const bool numeric =
                        openswmm::from_chars_double(tok[3].data(), tok[3].data() + tok[3].size(), v)
                            .ec == std::errc{};
                    if (!numeric) {
                        if (lineno == 1)
                            continue; // header
                        ctx.errors.push_back("[INITIAL_QUALITY] FILE '" + iq.file + "' line " +
                                             std::to_string(lineno) + ": bad value '" + tok[3] +
                                             "'.");
                        continue;
                    }
                    if (scope != "NODE" && scope != "LINK") {
                        ctx.errors.push_back("[INITIAL_QUALITY] FILE '" + iq.file + "' line " +
                                             std::to_string(lineno) +
                                             ": scope must be NODE or LINK.");
                        continue;
                    }
                    iq.add(scope == "LINK", tok[1], tok[2], v, -1,
                           InitialQualityData::kKindUnresolved, /*fromFile*/ true);
                }
            }
        }

        for (int i = iq.count() - 1; i >= 0; --i) {
            auto ui = static_cast<std::size_t>(i);
            const bool link = iq.is_link[ui] != 0;
            const auto& en = iq.elem_name[ui];
            const auto& cons = iq.constituent[ui];
            // An unknown name is placed at the first inline row that names it, when the open
            // fails (benchmarks #10); a sidecar row has no line.
            const auto push_name_error = [&](std::string msg, const std::string& name, int token) {
                if (ui < iq.from_file.size() && iq.from_file[ui] != 0)
                    ctx.errors.push_back(std::move(msg));
                else
                    ctx.push_row_error(std::move(msg), "INITIAL_QUALITY", name, token);
            };

            // Element name → index.
            iq.elem_idx[ui] = link ? ctx.link_names.find(en) : ctx.node_names.find(en);
            if (iq.elem_idx[ui] < 0) {
                push_name_error(std::string("[INITIAL_QUALITY] unknown ") +
                                    (link ? "link" : "node") + " '" + en + "'.",
                                en, 1);
                iq.erase(i);
                continue;
            }

            // Constituent → kind. Pollutant first, then the reserved species.
            if (cons == "__WATER_AGE__") {
                iq.kind[ui] = InitialQualityData::kKindWaterAge;
                if (!ctx.options.water_age)
                    ctx.warnings.push_back("[INITIAL_QUALITY] __WATER_AGE__ rows are present but "
                                           "[OPTIONS] WATER_AGE is OFF — the rows are inert this "
                                           "simulation.");
            } else if (cons == "__TEMPERATURE__") {
                iq.kind[ui] = InitialQualityData::kKindTemperature;
                if (!ctx.options.heat_transport)
                    ctx.warnings.push_back("[INITIAL_QUALITY] __TEMPERATURE__ rows are present "
                                           "but [OPTIONS] HEAT_TRANSPORT is OFF — the rows are "
                                           "inert this simulation.");
            } else {
                iq.kind[ui] = ctx.pollutant_names.find(cons);
                // U2 (2026-09-07): an MSX species of the reactions component
                // is accepted here on the same footing as a pollutant — the
                // one species resolver (SpeciesRegistry) knows both. The
                // row is mirrored into ReactionData::init_elem_* below, the
                // table every quality engine seeds from; [REACTION_QUALITY]
                // NODE|LINK in the .rxn remains a read alias.
                //
                // An MSX kind is ENCODED NEGATIVE (kKindMsxFirst - m), so
                // "did it resolve" cannot be spelled `kind >= 0` here.
                bool resolved = iq.kind[ui] >= 0;
                if (!resolved && ctx.reactions.configured) {
                    const int m = ctx.reactions.find_species(cons);
                    if (m >= 0) {
                        iq.kind[ui] = InitialQualityData::msxKind(m);
                        resolved = true;
                    }
                }
                if (!resolved) {
                    push_name_error("[INITIAL_QUALITY] unknown constituent '" + cons + "' at " +
                                        std::string(link ? "link" : "node") + " '" + en +
                                        "' — [POLLUTANTS] names, reactions-component "
                                        "species and __WATER_AGE__/__TEMPERATURE__ are "
                                        "accepted here.",
                                    cons, 2);
                    iq.erase(i);
                    continue;
                }
                // Age (signed per D-NS1) and temperature (degC) may be
                // negative; a pollutant or species concentration may not.
                if (iq.value[ui] < 0.0) {
                    ctx.errors.push_back("[INITIAL_QUALITY] negative value for '" + cons + "' at " +
                                         std::string(link ? "link" : "node") + " '" + en + "'.");
                    iq.erase(i);
                    continue;
                }
            }
        }

        // Duplicate (scope, element, constituent) keys are an error, not
        // last-wins — silent override order in a hand-edited deck is exactly
        // the ambiguity this section should refuse. Forward scan so the
        // SECOND occurrence is the one reported.
        for (int i = 0; i < iq.count(); ++i) {
            auto ui = static_cast<std::size_t>(i);
            for (int j = 0; j < i; ++j) {
                auto uj = static_cast<std::size_t>(j);
                if (iq.is_link[ui] == iq.is_link[uj] && iq.elem_idx[ui] == iq.elem_idx[uj] &&
                    iq.kind[ui] == iq.kind[uj]) {
                    ctx.errors.push_back("[INITIAL_QUALITY] duplicate row for '" +
                                         iq.constituent[ui] + "' at " +
                                         std::string(iq.is_link[ui] ? "link" : "node") + " '" +
                                         iq.elem_name[ui] + "'.");
                    iq.erase(i);
                    --i;
                    break;
                }
            }
        }

        // U2: mirror the MSX rows into the reactions component's
        // per-element seed table (refusing a row the .rxn already carries).
        if (ctx.reactions.configured) {
            const auto errs = transport::mirrorInitialQualityMsxRows(ctx);
            for (const auto& e : errs)
                ctx.errors.push_back(e);
        }
    }

    // -------------------------------------------------------------------------
    // Link end-node re-resolution
    // -------------------------------------------------------------------------
    // Legacy parsing is order-independent, so [CONDUITS]/[PUMPS]/[ORIFICES]/
    // [WEIRS]/[OUTLETS] may precede the node sections. The handlers resolve
    // eagerly (yielding -1) and record the raw names in ctx.pending_link_nodes;
    // re-resolve them here. A name that still fails to resolve is a fatal
    // ERR_NAME, matching legacy link_readParams(). Previously such a link was
    // loaded silently orphaned and then written back out with '*' end nodes.
    // Runs before any consumer of links.node1/node2 further down this function.
    {
        auto resolve_end = [&ctx, n_nodes](int li, int& idx, const std::string& name) {
            if (idx >= 0 && idx < n_nodes)
                return;
            idx = ctx.node_names.find(name);
            if (idx < 0)
                ctx.push_row_error(format_error(ERR_NAME, name),
                                   link_section(ctx.links.type[static_cast<std::size_t>(li)]),
                                   ctx.link_names.name_of(li));
        };
        for (const auto& [li, names] : ctx.pending_link_nodes) {
            if (li < 0 || li >= ctx.links.count())
                continue;
            auto ul = static_cast<std::size_t>(li);
            resolve_end(li, ctx.links.node1[ul], names.first);
            resolve_end(li, ctx.links.node2[ul], names.second);
        }
        ctx.pending_link_nodes.clear();
    }

    // -------------------------------------------------------------------------
    // Quality data matrix sizing
    // -------------------------------------------------------------------------
    // Resize buildup/washoff matrices now that landuse and pollutant counts are final
    const int n_landuses = ctx.landuse_names.size();
    if (n_landuses > 0 && n_polluts > 0) {
        if (ctx.buildup.n_landuses == 0) {
            ctx.buildup.resize(n_landuses, n_polluts);
        }
        if (ctx.washoff.n_landuses == 0) {
            ctx.washoff.resize(n_landuses, n_polluts);
        }
    }
    if (n_polluts > 0 && n_nodes > 0) {
        if (ctx.treatment.n_nodes == 0) {
            ctx.treatment.resize(n_nodes, n_polluts);
        }
    }

    // -------------------------------------------------------------------------
    // Subcatchment coverage matrix sizing
    // -------------------------------------------------------------------------
    if (n_landuses > 0 && n_subcatch > 0) {
        auto total = static_cast<std::size_t>(n_subcatch * n_landuses);
        if (ctx.subcatches.coverage.size() < total) {
            ctx.subcatches.coverage.resize(total, 0.0);
        }
        ctx.subcatches.coverage_n_landuses = n_landuses;
    }

    // -------------------------------------------------------------------------
    // Divider link and curve re-resolution
    // -------------------------------------------------------------------------
    for (int i = 0; i < n_nodes; ++i) {
        if (ctx.nodes.type[static_cast<std::size_t>(i)] != NodeType::DIVIDER)
            continue;
        const int r = ctx.node_subtypes.divider_row(i);
        if (r < 0)
            continue;
        auto& D = ctx.node_subtypes.dividers;
        const auto ur = static_cast<std::size_t>(r);

        // Re-resolve diversion link name → index. `*` (or blank) is legacy's
        // "no diversion link" (node.c:1133); any other unknown name is
        // ERROR 209 at read time (node.c:1137-1138).
        bool bad_name = false;
        if (D.link[ur] < 0 && !D.link_name[ur].empty() && D.link_name[ur] != "*") {
            D.link[ur] = ctx.link_names.find(D.link_name[ur]);
            if (D.link[ur] < 0) {
                ctx.push_row_error(format_error(ERR_NAME, D.link_name[ur]), "DIVIDERS",
                                   ctx.node_names.name_of(i));
                bad_name = true;
            }
        }
        // Re-resolve diversion curve name → index (TABULAR dividers). Legacy
        // divider_readParams: an unknown curve is ERROR 209, read after the
        // diversion link; v6 left the curve unresolved without a word
        // (benchmarks #10).
        if (D.curve[ur] < 0 && !D.curve_name[ur].empty()) {
            D.curve[ur] = ctx.find_curve(D.curve_name[ur]);
            if (D.curve[ur] < 0 && D.method[ur] == DividerType::TABULAR && !bad_name)
                ctx.push_row_error(format_error(ERR_NAME, D.curve_name[ur]), "DIVIDERS",
                                   ctx.node_names.name_of(i));
        }
    }

    // -------------------------------------------------------------------------
    // Node degree (connectivity) computation
    // -------------------------------------------------------------------------
    // Count the number of links connected to each node for downstream routing
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        int n1 = ctx.links.node1[uj];
        int n2 = ctx.links.node2[uj];
        if (n1 >= 0 && n1 < n_nodes)
            ctx.nodes.degree[static_cast<std::size_t>(n1)]++;
        if (n2 >= 0 && n2 < n_nodes)
            ctx.nodes.degree[static_cast<std::size_t>(n2)]++;
    }
    // NOTE: the degree SIGN (negated for upstream-terminal nodes, used by the
    // EXTRAN surcharge corr=0.6 factor) is applied once at the END of node
    // initialisation in SWMMEngine (after the second, conduit-only degree pass),
    // matching legacy flowrout.c::validateGeneralLayout.

    // -------------------------------------------------------------------------
    // Virtual-junction initial-state seeding (issue #156)
    // -------------------------------------------------------------------------
    // See seed_virtual_junction_heads; SWMMEngine::initialize calls it again
    // once the outfall stages exist (#227).
    seed_virtual_junction_heads(ctx);

    // -------------------------------------------------------------------------
    // Evaporation timeseries resolution
    // -------------------------------------------------------------------------
    // Nothing to do: SWMMEngine::initHydrology resolves evap_ts_name into
    // climate_state.evap_ts_index. The lookup that used to sit here discarded
    // its result.

    // -------------------------------------------------------------------------
    // Link cross-section derived properties
    // -------------------------------------------------------------------------
    // -------------------------------------------------------------------------
    // Non-conduit link offset conversion (ELEVATION → DEPTH)
    // -------------------------------------------------------------------------
    // The conduit pass below skips non-conduit links (length==0). We need a
    // separate pass for pumps, orifices, weirs, outlets.
    //
    // A GeoPackage already holds RESOLVED offsets — it is the engine's
    // canonical internal store, which is why convert_inputs_to_internal is
    // skipped for it too (see the gpkg_units_internal gate below). Running the
    // ELEVATION pass over values that are already depths subtracted the node
    // invert a SECOND time, and the negative result clamped to zero: every
    // link offset in an ELEVATION-mode model collapsed to its node invert on
    // the first .gpkg round trip.
    if (ctx.options.link_offsets == 1 && !ctx.gpkg_units_internal) { // ELEV_OFFSET
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            auto lt = ctx.links.type[uj];
            if (lt == LinkType::CONDUIT || lt == LinkType::PUMP)
                continue;
            int n1 = ctx.links.node1[uj];
            int n2 = ctx.links.node2[uj];

            if (lt == LinkType::ORIFICE) {
                // [ORIFICES] offset1 = absolute invert elevation → convert to depth above n1
                if (n1 >= 0 && n1 < n_nodes) {
                    ctx.links.offset1[uj] = legacyOffsetHeight(
                        ctx.links.offset1[uj], ctx.nodes.invert_elev[static_cast<std::size_t>(n1)],
                        ctx, ctx.link_names.name_of(j));
                }
            } else if (lt == LinkType::WEIR || lt == LinkType::OUTLET) {
                // [WEIRS]/[OUTLETS]: crest_height = absolute crest elevation →
                // convert to depth above n1, operating on the side-table row.
                const int wr = ctx.link_subtypes.weir_row(j);
                const int olr = (wr < 0) ? ctx.link_subtypes.outlet_row(j) : -1;
                double* crest =
                    (wr >= 0) ? &ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)]
                              : (olr >= 0 ? &ctx.link_subtypes.outlets
                                                 .crest_height[static_cast<std::size_t>(olr)]
                                          : nullptr);
                if (crest && n1 >= 0 && n1 < n_nodes) {
                    const double rawCrest = *crest;
                    *crest = legacyOffsetHeight(rawCrest,
                                                ctx.nodes.invert_elev[static_cast<std::size_t>(n1)],
                                                ctx, ctx.link_names.name_of(j));
                }
            }
        }
    } else {
        // DEPTH mode. Legacy zeroes a negative authored offset in each link
        // type's OWN validator, and the validators do not agree with each
        // other:
        //   CONDUIT  conduit_validate (link.c:1061-1070): offset1 AND
        //            offset2, each with WARNING 03 (800-node-sewer: legacy
        //            WARN03 on conduit 136687's -0.01 inOffset).
        //   ORIFICE  orifice_validate (link.c:1719): offset1 only, SILENTLY.
        //   WEIR     weir_validate (link.c:2188): offset1 only, SILENTLY.
        //   OUTLET   nothing — a negative outlet crest is kept as authored
        //            (it still passes through the WARNING-10 raise below).
        //   PUMP     has no offsets.
        // A regulator's offset2 is NEVER zeroed: link_setParams mirrors the
        // authored value into it (link.c:366-391) and its one reader is the
        // node crown-elevation pass, which legacy runs on the RAW value — an
        // orifice authored with a large negative offset contributes a crown
        // far BELOW its node and never raises the EXTRAN surcharge
        // threshold. v6 zeroed both ends of every link (and warned each
        // time), which lifted ST2337's crown in
        // subcatchments-no-infiltration from legacy's 1.75 ft (conduit
        // 334.1's crown) to 2.0 ft (the zeroed orifice INLET's), so legacy
        // switched that junction to the surcharged dqdh depth update one
        // step before v6 did — bit-exact for 776 report periods, then a
        // permanent 0.1 % flow bias. The ELEV branch above is different and
        // untouched: there link_getOffsetHeight converts and clamps every
        // end, warning included, before the validators run.
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            const auto lt = ctx.links.type[uj];
            if (lt == LinkType::CONDUIT) {
                if (ctx.links.offset1[uj] < 0.0) {
                    ctx.warnings.push_back(
                        format_warning(WARN_NEGATIVE_OFFSET, ctx.link_names.name_of(j)));
                    ctx.links.offset1[uj] = 0.0;
                }
                if (ctx.links.offset2[uj] < 0.0) {
                    ctx.warnings.push_back(
                        format_warning(WARN_NEGATIVE_OFFSET, ctx.link_names.name_of(j)));
                    ctx.links.offset2[uj] = 0.0;
                }
            } else if (lt == LinkType::WEIR) {
                // A weir's WORKING crest is the side-table copy, zeroed next
                // to the WARNING-10 raise below, AFTER the authored value is
                // mirrored into offset2 — legacy's order (link_setParams
                // mirror -> validator zero -> raise). links.offset1 is not
                // read for weirs past this point; keep it on the value the
                // old path left there.
                if (ctx.links.offset1[uj] < 0.0)
                    ctx.links.offset1[uj] = 0.0;
            }
        }
    }

    // -------------------------------------------------------------------------
    // Regulator cross-section shape (legacy ERROR 143)
    // -------------------------------------------------------------------------
    // PARITY link.c orifice_validate / weir_validate: an orifice must be
    // CIRCULAR or RECT_CLOSED, and a weir's shape is fixed by its type
    // (TRANSVERSE, SIDEFLOW and ROADWAY: RECT_OPEN; V-NOTCH: TRIANGULAR;
    // TRAPEZOIDAL: TRAPEZOIDAL), because each flow equation takes its crest
    // length, notch slope or opening from that shape. v6 ran any shape, so a
    // V-notch weir on a RECT_OPEN section passed no flow without a message.
    // A regulator with no [XSECTIONS] row is refused too, as in legacy, whose
    // default section is DUMMY. v6 defaults it to CIRCULAR with Geom1 0, and
    // every allowed shape refuses Geom1 <= 0 at read, so that marks the
    // missing row.
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        const auto lt = ctx.links.type[uj];
        if (lt != LinkType::ORIFICE && lt != LinkType::WEIR)
            continue;
        const XsectShape shape = ctx.links.xsect_shape[uj];
        bool valid = false;
        if (lt == LinkType::ORIFICE) {
            valid = shape == XsectShape::CIRCULAR || shape == XsectShape::RECT_CLOSED;
        } else {
            const int wr = ctx.link_subtypes.weir_row(j);
            const int wt =
                (wr >= 0) ? static_cast<int>(
                                ctx.link_subtypes.weirs.weir_type[static_cast<std::size_t>(wr)])
                          : 0;
            switch (wt) {
            case 2: // V-NOTCH
                valid = shape == XsectShape::TRIANGULAR;
                break;
            case 3: // TRAPEZOIDAL
                valid = shape == XsectShape::TRAPEZOIDAL;
                break;
            default: // TRANSVERSE, SIDEFLOW, ROADWAY
                valid = shape == XsectShape::RECT_OPEN;
                break;
            }
        }
        if (!valid || !(ctx.links.xsect_geom1[uj] > 0.0))
            ctx.validation_errors.emplace_back(
                SimulationContext::ValidationStage::LINKS,
                format_error(ERR_REGULATOR_SHAPE, ctx.link_names.name_of(j)));
    }

    // -------------------------------------------------------------------------
    // Regulator crest below downstream invert (legacy WARNING 10)
    // -------------------------------------------------------------------------
    // PARITY link.c link_validate:424-439: for ORIFICE/WEIR/OUTLET links whose
    // crest (invert(n1) + offset) lies below the downstream node invert, DW
    // routing RAISES the crest with offset = invert(n2) - invert(n1). Legacy
    // applies this for BOTH offset conventions (it runs after the ELEV→DEPTH
    // conversion in link_validate), so it must NOT be gated on link_offsets.
    // The raised offset's bits differ from invert+parsed-offset (e.g. Bellinge
    // G60F61Yo1 hcrest by 1 ULP), which near-crest head cancellation amplifies.
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        auto lt = ctx.links.type[uj];
        if (lt != LinkType::ORIFICE && lt != LinkType::WEIR && lt != LinkType::OUTLET)
            continue;
        int n1 = ctx.links.node1[uj];
        int n2 = ctx.links.node2[uj];
        if (n1 < 0 || n1 >= n_nodes || n2 < 0 || n2 >= n_nodes)
            continue;

        double* off = nullptr;
        if (lt == LinkType::ORIFICE) {
            off = &ctx.links.offset1[uj];
        } else {
            const int wr = ctx.link_subtypes.weir_row(j);
            const int olr = (wr < 0) ? ctx.link_subtypes.outlet_row(j) : -1;
            off =
                (wr >= 0)
                    ? &ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)]
                    : (olr >= 0
                           ? &ctx.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)]
                           : nullptr);
        }
        if (!off)
            continue;

        double inv1 = ctx.nodes.invert_elev[static_cast<std::size_t>(n1)];
        double inv2 = ctx.nodes.invert_elev[static_cast<std::size_t>(n2)];
        // legacy Link.offset2 of a regulator: link_setParams copies the
        // AUTHORED offset1 into it and link_convertOffsets keeps them equal,
        // but NOTHING later touches it — not the validators' silent negative
        // zeroing and not the raise below, which touch offset1 only.
        // link_setOutfallDepth reads offset2 (the un-raised crest) as `z`
        // for a downstream outfall (kept for outfall::legacyOffset:
        // dividers-in-dynamic-wave's outlet Under5, crest 0, raised 0.25 m
        // to its FREE outfall's invert, gave the outfall a 0.25 m depth and
        // ran 2 L/s backwards for the run), and the node crown-elevation
        // pass reads it RAW — an orifice authored with a large negative
        // offset contributes a crown far BELOW its node and never raises
        // the EXTRAN surcharge threshold. Mirroring the post-zeroing value
        // instead lifted ST2337's crown in subcatchments-no-infiltration
        // from legacy's 1.75 ft (conduit 334.1's crown) to 2.0 ft (the
        // zeroed orifice INLET's), so legacy switched that junction to the
        // surcharged dqdh depth update one step before v6 did — bit-exact
        // for 776 report periods, then a permanent 0.1 % flow bias. So:
        // mirror FIRST (authored value), zero SECOND, raise LAST. In ELEV
        // mode *off is already the converted height, clamped non-negative
        // by legacyOffsetHeight, so the mirror matches link_convertOffsets
        // and the zeroing below never fires.
        ctx.links.offset2[uj] = *off;
        // orifice_validate (link.c:1719) / weir_validate (link.c:2188): a
        // negative crest is zeroed SILENTLY. Outlets have no validate-time
        // check; under DEPTH offsets their negative crest was already zeroed
        // at read (handle_outlets, link.c:2594).
        if ((lt == LinkType::ORIFICE || lt == LinkType::WEIR) && *off < 0.0)
            *off = 0.0;
        if (inv1 + *off < inv2) {
            if (ctx.options.routing_model == RoutingModel::DYNWAVE ||
                ctx.options.routing_model == RoutingModel::FV) {
                *off = inv2 - inv1; // legacy link.c:434-435 (bit-exact form)
                // legacy WARN10b: the raised case has its own wording
                ctx.warnings.push_back("  WARNING 10: crest elevation raised to downstream "
                                       "invert for regulator Link " +
                                       ctx.link_names.name_of(j));
            } else {
                ctx.warnings.push_back(
                    format_warning(WARN_REGULATOR_CREST_LOW, ctx.link_names.name_of(j)));
            }
        }
    }

    // Build transect geometry tables for IRREGULAR cross-sections.
    // Each TransectStore entry → TransectData with precomputed area/width/hrad tables.
    {
        perf::ScopedTimer _pt_transects(perf::sec_res_transects);
        int nt = ctx.transects.count();
        ctx.transect_tables.resize(static_cast<std::size_t>(nt));
        // Copy-transform-build extracted to transect::buildFromStore so
        // swmm_link_set_xsect (IRREGULAR) builds bit-identical tables; the
        // parity notes on the legacy transforms live with the helper.
        const int t_us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        const double t_ucf = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(t_us)];
        // The .inp reader checks the transects it reads as legacy does (handle_transects); a
        // transect from elsewhere without channel roughness is refused here.
        const bool read_transects =
            std::any_of(ctx.input_section_ranges.begin(), ctx.input_section_ranges.end(),
                        [](const auto& r) { return r.section == "TRANSECTS"; });
        for (int t = 0; t < nt; ++t) {
            auto ut = static_cast<std::size_t>(t);
            auto& td = ctx.transect_tables[ut];
            if (!transect::buildFromStore(ctx.transects, t, t_ucf, td)) {
                if (!read_transects)
                    ctx.push_row_error(format_error(ERR_TRANSECT_MANNING, td.name), "TRANSECTS",
                                       td.name, 1);
                continue;
            }
        }
        // Resolve IRREGULAR link transect names → indices, then set properties.
        // The name→index map replaces a linear ieq scan per IRREGULAR link.
        // emplace keeps the FIRST index for a duplicated name, which is what
        // the scan returned (it broke at its first hit).
        std::unordered_map<std::string, int, CiHash, CiEqual> transect_by_name;
        transect_by_name.reserve(static_cast<std::size_t>(nt));
        for (int t = 0; t < nt; ++t)
            transect_by_name.emplace(ctx.transects.names[static_cast<std::size_t>(t)], t);

        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.xsect_shape[uj] != XsectShape::IRREGULAR)
                continue;
            // Resolve transect name (stored in pump_curve_name as temp field)
            const auto& tname = ctx.links.pump_curve_name[uj];
            if (!tname.empty()) {
                const auto hit = transect_by_name.find(tname);
                if (hit != transect_by_name.end())
                    ctx.links.xsect_curve[uj] = hit->second;
                else if (ctx.links.xsect_curve[uj] < 0)
                    // Dangling reference: legacy raises fatal ERROR 209 here
                    // (transect_validate). Leaving it silent let the link
                    // degenerate to zero area with no diagnostic — the state a
                    // corrupted save produced. Lenient opens still load for
                    // repair; strict opens must fail loudly.
                    ctx.push_row_error(format_error(ERR_NAME, tname), "XSECTIONS",
                                       ctx.link_names.name_of(j));
            } else if (ctx.links.xsect_curve[uj] < 0) {
                // No name and no resolved index: an IRREGULAR link with no
                // transect at all is as dead as a dangling one.
                ctx.push_row_error(format_error(ERR_NAME, ctx.link_names.name_of(j)), "XSECTIONS",
                                   ctx.link_names.name_of(j));
            }
            int ci = ctx.links.xsect_curve[uj];
            if (ci >= 0 && ci < nt) {
                const auto& td = ctx.transect_tables[static_cast<std::size_t>(ci)];
                ctx.links.xsect_y_full[uj] = td.y_full;
                ctx.links.xsect_a_full[uj] = td.a_full;
                ctx.links.xsect_r_full[uj] = td.r_full;
                ctx.links.xsect_w_max[uj] = td.w_max;
                // The full section-factor params (sFull, physical sMax, aBot,
                // ywMax) — legacy getTransectParams (xsect.c:1339-1358) — are
                // set in the shape-property resolution block below (the
                // XsectShape::IRREGULAR case), which runs after transect-name
                // resolution and owns s_full/s_max/a_bot/yw_max.
            }
        }
    }

    // Per-link named cross-section resolution (CUSTOM shape curves, then
    // STREET) followed by the full-flow xsect parameter loop. This is the
    // region the per-link linear scans and per-link TransectData builds live
    // in — see plan items 1.3 and 1.4.
    const auto _pt_xsect0 = perf::now();

    // Resolve CUSTOM shape curves — these use [CURVES] Shape type entries
    // that define normalized (depth/yFull, width/wMax) relationships.
    {
        int n_tables = static_cast<int>(ctx.tables.tables.size());
        // A CUSTOM table is fully determined by (shape curve, y_full): every
        // link sharing both gets a byte-identical ~1.2 KB TransectData. Build
        // one per distinct pair instead of one per link. Exact double equality
        // is the right test here — identical inputs, identical tabulation.
        std::map<std::pair<int, double>, int> custom_memo;
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.xsect_shape[uj] != XsectShape::CUSTOM)
                continue;

            const auto& cname = ctx.links.pump_curve_name[uj];
            if (cname.empty())
                continue;

            // Find curve by name in tables
            int ci = ctx.find_curve(cname);
            if (ci >= 0 && ci < n_tables) {
                ctx.links.xsect_curve[uj] = ci;

                // Compute full-depth properties from shape curve
                // The curve gives normalized (y/yFull) vs (w/wMax).
                // At y/yFull = 1.0, w/wMax should be 0 (top of shape).
                // Integrate area using trapezoidal rule.
                const auto& tbl = ctx.tables.tables[static_cast<std::size_t>(ci)];
                double y_full = ctx.links.xsect_y_full[uj];
                if (y_full <= 0.0 || tbl.x.size() < 2)
                    continue;

                // Already built for this (curve, y_full)? Point at it and skip
                // the tabulation entirely.
                {
                    const auto memo = custom_memo.find({ci, y_full});
                    if (memo != custom_memo.end()) {
                        const auto& shared =
                            ctx.transect_tables[static_cast<std::size_t>(memo->second)];
                        ctx.links.xsect_a_full[uj] = shared.a_full;
                        ctx.links.xsect_r_full[uj] = shared.r_full;
                        ctx.links.xsect_w_max[uj] = shared.w_max;
                        ctx.links.xsect_curve[uj] = memo->second;
                        continue;
                    }
                }

                transect::TransectData ctd = custom_section_table(cname, tbl, y_full);
                // Update link properties from built table
                ctx.links.xsect_a_full[uj] = ctd.a_full;
                ctx.links.xsect_r_full[uj] = ctd.r_full;
                ctx.links.xsect_w_max[uj] = ctd.w_max;
                // Store table; use negative xsect_curve for CUSTOM
                // (offset into transect_tables by nt + custom_index)
                int custom_idx = static_cast<int>(ctx.transect_tables.size());
                ctx.transect_tables.push_back(std::move(ctd));
                ctx.links.xsect_curve[uj] = custom_idx;
                custom_memo.emplace(std::pair<int, double>{ci, y_full}, custom_idx);
            } else {
                // Dangling reference: legacy resolves the shape curve while
                // reading the row (link.c:229, project_findObject(CURVE,
                // tok[3])) and raises fatal ERROR 209 when it is absent. v6 has
                // to defer the lookup, because [CURVES] may be parsed after
                // [XSECTIONS], but deferring is not the same as forgiving:
                // falling through left the link with no shape table at all, so
                // it ran at zero area with no diagnostic. Mirrors the IRREGULAR
                // transect check above.
                ctx.push_row_error(format_error(ERR_NAME, cname), "XSECTIONS",
                                   ctx.link_names.name_of(j));
            }
        }
    }

    // Resolve POLYGON shape curves — [CURVES] XPOLYGON arc/line boundaries,
    // compiled to a piecewise-Chebyshev section (Phase 4/5). Mirrors the
    // CUSTOM block above: memoized by (curve, scale, open) so every link
    // sharing a curve, a scale AND the same open/closed flag shares one
    // compiled ChebSection, exactly like CUSTOM shares one TransectData per
    // (curve, y_full).
    //
    // promptperf.md Phase C (dedup by geometric identity): `is_open` is part
    // of that identity, not incidental to it — chebsec::compile() bakes it
    // directly into ChebSection::is_open and into a_max/s_max (compile()
    // takes a different branch for each), so two links that reference the
    // SAME curve+scale but set Geom2 differently (one open channel, one
    // closed conduit off the same profile) are NOT the same compiled
    // section. Keying on (curve, scale) alone — the original memoization —
    // let the second link silently inherit the first's is_open, a_max and
    // s_max: a real, exact-bit-equality gap of the kind Phase C's own
    // "near-equal geometries are different geometries" rule exists to catch,
    // just applied to a boolean parameter instead of a numeric one.
    {
        std::map<std::tuple<int, double, bool>, int> polygon_memo;
        const int us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        const double ucf_len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(us)];

        // Every distinct (curve, scale, open) the loop below assigns is built and
        // compiled ahead of it, in parallel; the loop still assigns sections and
        // reports problems link by link.
        std::map<std::tuple<int, double, bool>, PendingSection> polygon_ahead;
        {
            std::vector<PendingSection*> order;
            for (int j = 0; j < n_links; ++j) {
                const auto uj = static_cast<std::size_t>(j);
                int ci = -1;
                if (ctx.links.xsect_shape[uj] != XsectShape::POLYGON ||
                    !polygon_curve_problem(ctx, uj, ci).empty())
                    continue;
                const auto [it, fresh] = polygon_ahead.try_emplace(
                    {ci, polygon_scale_ft(ctx.links.xsect_geom1[uj], ucf_len),
                     ctx.links.xsect_geom2[uj] != 0.0});
                if (!fresh)
                    continue;
                build_polygon_boundary(ctx, uj, ci, it->second);
                order.push_back(&it->second);
            }
            compile_pending(order, ctx.options.num_threads);
        }

        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.xsect_shape[uj] != XsectShape::POLYGON)
                continue;

            // A row whose curve cannot be used is an error naming the link; the
            // link used to keep a zero section silently.
            const auto& cname = ctx.links.pump_curve_name[uj];
            int ci = -1;
            if (const std::string why = polygon_curve_problem(ctx, uj, ci); !why.empty()) {
                ctx.errors.push_back(format_error(ERR_XSECT, ctx.link_names.name_of(j), why));
                continue;
            }

            // Geom1 = scale (raw, display length units — 0/unset means "no
            // scale given", taken as 1.0 rather than collapsing the section
            // to zero size). Geom2 = open-channel flag (0/1).
            const double scale = polygon_scale_ft(ctx.links.xsect_geom1[uj], ucf_len);
            const bool is_open = ctx.links.xsect_geom2[uj] != 0.0;

            const auto memo = polygon_memo.find({ci, scale, is_open});
            if (memo != polygon_memo.end()) {
                const auto& shared = ctx.cheb_sections[static_cast<std::size_t>(memo->second)];
                ctx.links.xsect_y_full[uj] = shared.y_full;
                ctx.links.xsect_a_full[uj] = shared.a_full;
                ctx.links.xsect_r_full[uj] = shared.r_full;
                ctx.links.xsect_w_max[uj] = shared.w_max;
                ctx.links.xsect_cheb_idx[uj] = memo->second;
                continue;
            }

            std::string error;
            const auto ahead = polygon_ahead.find({ci, scale, is_open});
            const int rc = ahead != polygon_ahead.end()
                               ? install_polygon_section(ctx, j, ahead->second, &error)
                               : resolve_polygon_section(ctx, j, &error);
            if (rc != 0) {
                // 1: the reference (caught above, kept for the API path); 2: the
                // curve's boundary or its compile, named with the link and the reason.
                ctx.errors.push_back(rc == 1
                                         ? format_error(ERR_XSECT, ctx.link_names.name_of(j), error)
                                         : format_error(ERR_CURVE_SEQUENCE, cname, error));
                continue;
            }
            polygon_memo.emplace(std::tuple<int, double, bool>{ci, scale, is_open},
                                 ctx.links.xsect_cheb_idx[uj]);
        }
    }

    // Resolve STREET cross-sections — build a transect from each referenced
    // [STREETS] entry (gutter + road crown + backing) and attach it like an
    // IRREGULAR/CUSTOM table. Slopes are %→fraction and lengths display→ft,
    // matching legacy street_readParams.
    {
        // StreetParams derives entirely from the street index (build_street_table),
        // so every link on a street produces the same
        // ~1.2 KB table. N links over S streets used to allocate and tabulate
        // N of them; now it is S. TransectData::name is write-only for these
        // entries — nothing reads it back — so sharing one is safe even when
        // two links spell the street name with different case.
        std::unordered_map<int, int> street_memo;
        // Same treatment as transects: one map instead of a linear ieq scan
        // per STREET link, first index wins on a duplicated name. Also hoists
        // the ctx.streets.count() that the old inner loop re-read every pass.
        std::unordered_map<std::string, int, CiHash, CiEqual> street_by_name;
        {
            const int n_streets = ctx.streets.count();
            street_by_name.reserve(static_cast<std::size_t>(n_streets));
            for (int s = 0; s < n_streets; ++s)
                street_by_name.emplace(ctx.streets.names[static_cast<std::size_t>(s)], s);
        }
        for (int j = 0; j < n_links; ++j) {
            auto uj = static_cast<std::size_t>(j);
            if (ctx.links.xsect_shape[uj] != XsectShape::STREET_XSECT)
                continue;
            const auto& sname = ctx.links.pump_curve_name[uj]; // street name (temp field)
            if (sname.empty())
                continue;

            int si = -1;
            if (const auto hit = street_by_name.find(sname); hit != street_by_name.end())
                si = hit->second;
            if (si < 0) {
                // Legacy link_readXsectParams refuses a street that is not in [STREETS] with
                // ERROR 209 naming it; v6 left the link without a cross-section, silently
                // (benchmarks #10).
                ctx.push_row_error(format_error(ERR_NAME, sname), "XSECTIONS",
                                   ctx.link_names.name_of(j));
                continue;
            }

            if (const auto memo = street_memo.find(si); memo != street_memo.end()) {
                const auto& shared = ctx.transect_tables[static_cast<std::size_t>(memo->second)];
                ctx.links.xsect_curve[uj] = memo->second;
                ctx.links.xsect_y_full[uj] = shared.y_full;
                ctx.links.xsect_a_full[uj] = shared.a_full;
                ctx.links.xsect_r_full[uj] = shared.r_full;
                ctx.links.xsect_w_max[uj] = shared.w_max;
                continue;
            }

            transect::TransectData td;
            td.name = sname;
            build_street_table(ctx, si, td);

            int idx_tbl = static_cast<int>(ctx.transect_tables.size());
            ctx.transect_tables.push_back(std::move(td));
            street_memo.emplace(si, idx_tbl);
            const auto& built = ctx.transect_tables[static_cast<std::size_t>(idx_tbl)];
            ctx.links.xsect_curve[uj] = idx_tbl;
            ctx.links.xsect_y_full[uj] = built.y_full;
            ctx.links.xsect_a_full[uj] = built.a_full;
            ctx.links.xsect_r_full[uj] = built.r_full;
            ctx.links.xsect_w_max[uj] = built.w_max;
        }
    }

    // Use global constants
    using constants::PI;
    using constants::GRAVITY;
    using constants::PHI;

    // Compute full-flow properties from cross-section geometry
    // (matches legacy xsect_setParams in xsect.c)
    // NOTE: Must run for ALL link types that have cross-sections (CONDUIT,
    // ORIFICE, WEIR). Orifice/weir flow equations use xsect_a_full, y_full,
    // and w_max from the [XSECTIONS] section — skipping them leaves a_full=0
    // which causes zero flow for all orifices.
    //
    // Under XSECT_GEOMETRY EXACT, CIRCULAR and FORCE_MAIN conduits also get
    // compiled to a Chebyshev boundary here (resolve_standard_section says
    // why the other shapes LegacyShapeBoundary can rebuild are left on
    // LEGACY), every distinct circle ahead of the loop and in parallel, and
    // every link sharing a diameter/height shares one compiled section, same
    // as the POLYGON and CUSTOM memoization above.
    ExactCircles exact_circles;
    if (ctx.options.xsect_geometry == XsectGeometryMode::EXACT) {
        std::vector<int> all(static_cast<std::size_t>(n_links));
        for (int j = 0; j < n_links; ++j)
            all[static_cast<std::size_t>(j)] = j;
        compile_exact_circles_ahead(ctx, all, exact_circles);
    }

    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        auto lt = ctx.links.type[uj];
        if (lt != LinkType::CONDUIT && lt != LinkType::ORIFICE && lt != LinkType::WEIR)
            continue;

        double y_full = ctx.links.xsect_y_full[uj];
        double w_max = ctx.links.xsect_w_max[uj];
        XsectShape shape = ctx.links.xsect_shape[uj];

        double a_full = 0.0, r_full = 0.0, s_full = 0.0, s_max = 0.0;
        double yw_max = 0.0;

        switch (shape) {
        case XsectShape::CUSTOM: {
            // Properties already set from CUSTOM shape curve above.
            a_full = ctx.links.xsect_a_full[uj];
            r_full = ctx.links.xsect_r_full[uj];
            w_max = ctx.links.xsect_w_max[uj];
            s_full = a_full * std::pow(r_full, 2.0 / 3.0); // xsect.c:684 (no clamp)
            s_max = s_full; // fallback if the shape curve was not resolved
            yw_max = y_full;
            int ci = ctx.links.xsect_curve[uj];
            if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.transect_tables.size()) {
                const XSectParams xs = custom_full_values(ctx, ci, y_full);
                a_full = xs.a_full;
                r_full = xs.r_full;
                w_max = xs.w_max;
                s_full = xs.s_full;
                s_max = xs.s_max;
                yw_max = xs.yw_max;
                ctx.links.xsect_a_bot[uj] = xs.a_bot;
            }
            break;
        }

        case XsectShape::POLYGON: {
            // Properties already set from the compiled ChebSection above.
            // Unlike CUSTOM's normalized curve, ChebSection carries s_full/
            // s_max/yw_max directly — no separate y_full-scaling step needed.
            a_full = ctx.links.xsect_a_full[uj];
            r_full = ctx.links.xsect_r_full[uj];
            w_max = ctx.links.xsect_w_max[uj];
            int ci = ctx.links.xsect_cheb_idx[uj];
            if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.cheb_sections.size()) {
                const auto& cs = ctx.cheb_sections[static_cast<std::size_t>(ci)];
                y_full = cs.y_full;
                a_full = cs.a_full;
                r_full = cs.r_full;
                w_max = cs.w_max;
                s_full = cs.s_full;
                s_max = cs.s_max;
                yw_max = cs.yw_max;
            } else {
                // Not resolved (bad curve name, compile error, etc.) —
                // fallback matches CUSTOM's own unresolved fallback.
                s_full = a_full * std::pow(r_full, 2.0 / 3.0);
                s_max = s_full;
                yw_max = y_full;
            }
            break;
        }

        case XsectShape::IRREGULAR: {
            int ci = ctx.links.xsect_curve[uj];
            if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.transect_tables.size()) {
                const auto& td = ctx.transect_tables[static_cast<std::size_t>(ci)];
                XSectParams xs;
                xs.type = link::translateShape(shape);
                link::applyTabulatedXSectParams(xs, td, y_full, ci);
                y_full = xs.y_full;
                a_full = xs.a_full;
                r_full = xs.r_full;
                w_max = xs.w_max;
                s_full = xs.s_full;
                s_max = xs.s_max;
                yw_max = xs.yw_max;
                ctx.links.xsect_a_bot[uj] = xs.a_bot;
            } else {
                // Fallback if transect not resolved
                a_full = w_max * y_full;
                double p_def = 2.0 * y_full + w_max;
                r_full = (p_def > 0.0) ? a_full / p_def : 0.0;
                s_full = a_full * std::pow(r_full, 2.0 / 3.0);
                s_max = s_full;
                yw_max = y_full;
            }
            break;
        }

        case XsectShape::STREET_XSECT: {
            // Properties already set from street tables above. NB: unlike the
            // IRREGULAR/CUSTOM branches this deliberately leaves xsect_a_bot
            // untouched.
            int ci = ctx.links.xsect_curve[uj];
            if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.transect_tables.size()) {
                const auto& td = ctx.transect_tables[static_cast<std::size_t>(ci)];
                XSectParams xs;
                xs.type = link::translateShape(shape);
                link::applyTabulatedXSectParams(xs, td, y_full, ci);
                y_full = xs.y_full;
                a_full = xs.a_full;
                r_full = xs.r_full;
                w_max = xs.w_max;
                s_full = xs.s_full;
                s_max = xs.s_max;
                yw_max = xs.yw_max;
            } else {
                // Fallback if street not resolved
                a_full = w_max * y_full;
                double p_def = 2.0 * y_full + w_max;
                r_full = (p_def > 0.0) ? a_full / p_def : 0.0;
                s_full = a_full * std::pow(r_full, 2.0 / 3.0);
                s_max = s_full;
                yw_max = y_full;
            }
            break;
        }

        default: {
            SectionFull full;
            const StandardSection found = resolve_standard_section(ctx, j, exact_circles, full);
            if (found == StandardSection::RESOLVED) {
                y_full = full.y_full;
                w_max = full.w_max;
                yw_max = full.yw_max;
                a_full = full.a_full;
                r_full = full.r_full;
                s_full = full.s_full;
                s_max = full.s_max;
            } else {
                if (found == StandardSection::REFUSED) {
                    // setParams has answered "I cannot build a section from
                    // this" — the same verdict legacy's xsect_setParams returns
                    // as FALSE, and legacy refuses the deck on it
                    // (link.c:250, ERROR 119 naming the link). v6 computed
                    // the verdict and then threw it away, falling through to the
                    // rectangular fallback below: a MODBASKETHANDLE with a top
                    // width of 0, which has no geometry at all, ran as a
                    // rectangle. REFUSED is what must be tested, not this branch —
                    // DUMMY reaches it as NO_AREA, because setParams leaves a
                    // dummy's fields to the caller. Legacy prints the line
                    // number with it; v6 has none here, so it adds the
                    // geometry.
                    char geom[128];
                    std::snprintf(geom, sizeof(geom), "(Geom1-4: %.10g %.10g %.10g %.10g)",
                                  ctx.links.xsect_geom1[uj], ctx.links.xsect_geom2[uj],
                                  ctx.links.xsect_geom3[uj], ctx.links.xsect_geom4[uj]);
                    ctx.push_row_error(format_error(ERR_XSECT, ctx.link_names.name_of(j), geom),
                                       "XSECTIONS", ctx.link_names.name_of(j));
                }
                // Invalid geometry — preserve the previous generic fallback.
                a_full = w_max * y_full;
                double p_def = 2.0 * y_full + w_max;
                r_full = (p_def > 0.0) ? a_full / p_def : 0.0;
                s_full = a_full * std::pow(r_full, 2.0 / 3.0);
                s_max = s_full;
                yw_max = y_full;
            }
            break;
        }
        }

        ctx.links.xsect_y_full[uj] = y_full;
        ctx.links.xsect_a_full[uj] = a_full;
        ctx.links.xsect_r_full[uj] = r_full;
        ctx.links.xsect_s_full[uj] = s_full;
        ctx.links.xsect_s_max[uj] = s_max;
        ctx.links.xsect_w_max[uj] = w_max;
        ctx.links.xsect_yw_max[uj] = yw_max;
    }

    if (perf::enabled())
        perf::sec_res_xsect += perf::since(_pt_xsect0);

    // -------------------------------------------------------------------------
    // Conduit slope computation (matches legacy conduit_getSlope in link.c)
    // -------------------------------------------------------------------------
    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);
        if (ctx.links.type[uj] != LinkType::CONDUIT)
            continue;

        // Legacy conduit_validate (link.c:1072-1077): a partly filled circular
        // section raises BOTH invert offsets by the sediment depth yBot before
        // the slope, so every consumer of offset1/offset2 (z1/z2, the outfall
        // z, crown extension, DRY/critical classification) sees the effective
        // invert. The slope itself is unaffected (both ends move equally). The
        // C API (link::filledCircularOffsetBump) and the writers' inverse
        // (convert_internal_to_authored, GeoPackageWriter) rely on the bump
        // being present on EVERY resolved filled conduit, so a lenient-opened
        // conduit with a dangling node or zero length — skipped by the guards
        // below — is bumped on its way out of the loop too. Internal ft.
        auto bump_filled = [&]() {
            if (ctx.links.xsect_shape[uj] == XsectShape::FILLED_CIRCULAR) {
                ctx.links.offset1[uj] += ctx.links.xsect_y_bot[uj];
                ctx.links.offset2[uj] += ctx.links.xsect_y_bot[uj];
            }
        };

        int n1 = ctx.links.node1[uj];
        int n2 = ctx.links.node2[uj];
        if (n1 < 0 || n2 < 0) {
            bump_filled();
            continue;
        }

        const int cr = ctx.link_subtypes.conduit_row(j); // ≥0 (CONDUIT)
        const auto ucr = static_cast<std::size_t>(cr);
        // legacy conduit_getSlope (link.c:1269) measures the drop over
        // conduit_getLength(j) — the flood-plain length for an IRREGULAR
        // section, which is 1/lengthFactor times the authored main-channel
        // number. 337-nodes' transects carry Lfactor 0.93, so every one of
        // its natural channels ran a 7 % steep slope and conveyed 3.6 % too
        // much. The zero-length guard stays on the AUTHORED length, which is
        // what legacy's ERR_LENGTH check reads.
        double length = (cr >= 0) ? ctx.link_subtypes.conduits.length[ucr] : 0.0;
        if (length <= 0.0) {
            bump_filled();
            continue;
        }
        length = conduit_true_length(ctx, j);
        if (length <= 0.0) {
            bump_filled();
            continue;
        }

        // Convert elevation offsets if ELEV_OFFSET mode. Skipped for a
        // GeoPackage, whose offsets are already resolved depths — see the
        // non-conduit pass above for what the double subtraction did.
        if (ctx.options.link_offsets == 1 && !ctx.gpkg_units_internal) { // ELEV_OFFSET
            const std::string& lname = ctx.link_names.name_of(j);
            ctx.links.offset1[uj] =
                legacyOffsetHeight(ctx.links.offset1[uj], ctx.nodes.invert_elev[n1], ctx, lname);
            ctx.links.offset2[uj] =
                legacyOffsetHeight(ctx.links.offset2[uj], ctx.nodes.invert_elev[n2], ctx, lname);
        }

        // FILLED_CIRCULAR sediment bump — after the negative-offset clamp and
        // before the slope, as in legacy; see bump_filled above.
        bump_filled();

        // The drop over the routing length, with the open's warnings; an edit in
        // an opened model gets the same slope through refresh_conduit_slope (#354).
        const double slope = conduit_slope(ctx, j, length, true);

        if (cr >= 0)
            ctx.link_subtypes.conduits.slope[ucr] = slope;

        // Reverse conduit orientation for adverse slopes in DW routing
        // (matching legacy conduit_reverse in link.c). A GeoPackage already
        // stores the model POST-reverse — its adverse conduits were flipped to a
        // positive slope at the original parse, so this never fires for a gpkg
        // load; the reversed `direction` is restored from the persisted column
        // in read_links instead (it is not derivable from the now-positive slope).
        // ==DYNWAVE audit: FV handles adverse slopes natively and does NOT
        // need this reversal — but it is kept so the same .inp preprocesses
        // identically under both models and the virtual-junction pair tables
        // stay orientation-consistent between them.
        if (reverses_adverse_slopes(ctx) && slope < 0.0 &&
            ctx.links.xsect_shape[uj] != XsectShape::DUMMY)
            reverse_conduit(ctx, j);
    }

    // -------------------------------------------------------------------------
    // Conduit flow properties (matches legacy conduit_validate in link.c)
    // -------------------------------------------------------------------------
    for (int j = 0; j < n_links; ++j) {
        recompute_conduit_flow_properties(ctx, j);
    }

    // -------------------------------------------------------------------------
    // Virtual junction validation + derived geometry (after slope computation
    // and adverse-slope reversal so orientation is final)
    // -------------------------------------------------------------------------
    validate_virtual_junctions(ctx);

    // -------------------------------------------------------------------------
    // Inlet references (deferred [INLET_JUNCTIONS] names, street index, custom
    // curves, shape compatibility) then the inlet-junction rules 623/629/633
    // -------------------------------------------------------------------------
    resolve_inlet_references(ctx);
    validate_inlet_junctions(ctx);

    // -------------------------------------------------------------------------
    // Table sequence check (legacy project_validate -> table_validate): every
    // curve and time series must have STRICTLY increasing x. Legacy flags
    // dx <= 0 (a backward OR duplicate abscissa) as ERR_*_SEQUENCE. v6 defines
    // validate_table() but never wired it in, and it additionally applies
    // v6-only empty/NaN/column checks that legacy's table_validate does not, so
    // mirror ONLY legacy's monotonicity test here to avoid rejecting inputs
    // legacy accepts. File-backed tables stream their data (in-memory x is
    // empty) and are skipped; their boundaries are validated on load.
    // -------------------------------------------------------------------------
    for (const auto& tbl : ctx.tables.tables) {
        // XPOLYGON is exempt, and not as a special case: its x/y are boundary
        // COORDINATES tracing a closed chain, not an (independent, dependent)
        // function pair, so the abscissa necessarily decreases and repeats —
        // a 4-arc circle goes (r,0) (0,r) (-r,0) (0,-r). Monotonicity is
        // meaningless here; the chain's real invariants (closed, non
        // self-intersecting, |bulge| <= 1) are enforced by fromArcSpec. This
        // also keeps the "mirror ONLY legacy's monotonicity test" intent
        // above intact, legacy having no XPOLYGON curve type at all.
        if (tbl.type == TableType::CURVE_XPOLYGON)
            continue;
        const bool is_ts = (tbl.type == TableType::TIMESERIES);
        for (std::size_t k = 1; k < tbl.x.size(); ++k) {
            if (tbl.x[k] - tbl.x[k - 1] <= 0.0) {
                ctx.validation_errors.emplace_back(
                    SimulationContext::ValidationStage::TABLES,
                    format_error(is_ts ? ERR_TIMESERIES_SEQUENCE : ERR_CURVE_SEQUENCE, tbl.id));
                break;
            }
        }
    }

    // -------------------------------------------------------------------------
    // Rain-file station conflict (legacy rain.c rainFileConflict): a file-based
    // rain gage whose station ID matches an EARLIER file-based gage's station ID
    // but reads a DIFFERENT file is ambiguous — the shared station cannot pick
    // one file — so legacy rejects the later gage with ERR_RAIN_FILE_CONFLICT
    // (156). v6 normalizes a '*' station to empty; comparing the stored station
    // IDs reproduces legacy's equal-staID test for the common all-'*' case.
    // -------------------------------------------------------------------------
    for (int i = 0; i < ctx.gages.count(); ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.gages.source[ui] != RainSource::FILE_RAIN)
            continue;
        for (int j = 0; j < i; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (ctx.gages.source[uj] != RainSource::FILE_RAIN)
                continue;
            if (ieq(ctx.gages.station_id[ui], ctx.gages.station_id[uj]) &&
                !ieq(ctx.gages.file_path[ui].original, ctx.gages.file_path[uj].original)) {
                ctx.start_errors.push_back(
                    format_error(ERR_RAIN_FILE_CONFLICT, ctx.gage_names.name_of(i)));
                break;
            }
        }
    }

    // -------------------------------------------------------------------------
    // Node fullDepth adjustment from connected link crowns
    // (matches legacy link_validate → node fullDepth adjustment)
    // -------------------------------------------------------------------------
    // Legacy stashes the AUTHORED depth (project.c:244, oldDepth = fullDepth)
    // before validation, then node_validate (node.c:212-215) warns only when the
    // crown raised it AND the authored depth was non-zero. The scope of the
    // adjustment and the gate on the warning are independent: an outfall with
    // no authored depth is still extended, it just does not warn.
    std::vector<double> authored_full_depth(ctx.nodes.full_depth.begin(),
                                            ctx.nodes.full_depth.end());

    // A storage node with no surcharge depth keeps its full depth below a
    // higher crown; it is flagged here for WARNING 14 (issue #6, USEPA #207).
    std::vector<char> crown_above_storage(static_cast<std::size_t>(n_nodes), 0);

    // Extend a node's full depth to a connected link's crown.
    // Legacy link_validate (link.c:446-466): every node EXCEPT a storage node
    // with no surcharge depth. Virtual junctions are a v6 concept and stay
    // excluded — their full depth is exact by construction.
    auto extend_to_crown = [&](int n, double crown) {
        if (n < 0 || n >= n_nodes)
            return;
        auto un = static_cast<std::size_t>(n);
        if (ctx.nodes.is_virtual[un])
            return;
        if (ctx.nodes.type[un] == NodeType::STORAGE && !(ctx.nodes.sur_depth[un] > 0.0)) {
            if (crown > ctx.nodes.full_depth[un])
                crown_above_storage[un] = 1;
            return;
        }
        if (crown <= ctx.nodes.full_depth[un])
            return;
        // The run uses the crown; a save writes the depth as stated.
        if (un < ctx.nodes.full_depth_authored.size())
            ctx.nodes.full_depth_authored[un] = authored_full_depth[un];
        ctx.nodes.full_depth[un] = crown;
    };

    for (int j = 0; j < n_links; ++j) {
        auto uj = static_cast<std::size_t>(j);

        // Legacy skips pumps and bottom orifices outright.
        if (ctx.links.type[uj] == LinkType::PUMP)
            continue;
        if (ctx.links.type[uj] == LinkType::ORIFICE) {
            const int orr = ctx.link_subtypes.orifice_row(j);
            // orifice_type: 0 = BOTTOM, 1 = SIDE (legacy param1)
            if (orr >= 0 &&
                ctx.link_subtypes.orifices.orifice_type[static_cast<std::size_t>(orr)] == 0.0)
                continue;
        }

        double y_full = ctx.links.xsect_y_full[uj];
        // legacy xsect.yFull of a DUMMY section (outlet, DUMMY conduit) is
        // TINY, not 0 (xsect_setParams(DUMMY)); a pump's is 0.
        if (ctx.links.type[uj] == LinkType::OUTLET ||
            (ctx.links.type[uj] == LinkType::CONDUIT &&
             ctx.links.xsect_shape[uj] == XsectShape::DUMMY))
            y_full = constants::TINY;

        // legacy Link.offset1: a conduit's / orifice's offset1, a weir's or
        // outlet's crest (side tables here; already WARNING-10 raised, as
        // legacy's is at this point of link_validate). links.offset1 is 0
        // for a weir / outlet, so 2-weirs-4subs' junction 24-IN kept its
        // 5 ft rim where legacy raised it to the road weir's 7.21 ft crown
        // and it ponded 2.2 ft too early.
        double off1 = ctx.links.offset1[uj];
        if (ctx.links.type[uj] == LinkType::WEIR) {
            const int wr = ctx.link_subtypes.weir_row(j);
            if (wr >= 0)
                off1 = ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)];
        } else if (ctx.links.type[uj] == LinkType::OUTLET) {
            const int olr = ctx.link_subtypes.outlet_row(j);
            if (olr >= 0)
                off1 = ctx.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)];
        }

        // Upstream node: every non-pump, non-bottom-orifice link contributes.
        extend_to_crown(ctx.links.node1[uj], off1 + y_full);

        // Downstream node: conduits only.
        if (ctx.links.type[uj] == LinkType::CONDUIT)
            extend_to_crown(ctx.links.node2[uj], ctx.links.offset2[uj] + y_full);
    }

    const double qcf = ucf::Qcf[static_cast<int>(ctx.options.flow_units)];
    const int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    bool has_2d_surface = false;
#ifdef OPENSWMM_HAS_2D
    has_2d_surface = ctx.twod_io.mesh != nullptr && ctx.twod_io.mesh->n_triangles() >= 1 &&
                     ctx.twod_io.mesh->n_vertices() >= 3;
#endif
    for (int n = 0; n < n_nodes; ++n) {
        auto un = static_cast<std::size_t>(n);
        if (ctx.nodes.full_depth[un] > authored_full_depth[un] && authored_full_depth[un] > 0.0) {
            ctx.warnings.push_back(
                format_warning(WARN_MAX_DEPTH_INCREASED, ctx.node_names.name_of(n)));
        } else if (crown_above_storage[un]) {
            ctx.warnings.push_back(
                format_warning(WARN_LINK_ABOVE_STORAGE, ctx.node_names.name_of(n)));
        }
        // Then legacy node_validate's errors (node.c:231-240), held for validate_project:
        // ERROR 138 for an initial depth above the full and surcharge depths, 140 for a storage
        // unit whose volume at full depth is negative, and for a divider ERROR 136 and 137. A
        // virtual junction's initial depth is seeded from its pool, not authored, so it is not
        // checked; nor is a storage unit's under ALLOW_PONDING in a deck with a 2D surface, which
        // may start ponded above its rim (a 6.0 start legacy cannot read; SWMMEngine keeps that
        // volume, CON-01).
        const auto hold = [&](int code) {
            ctx.validation_errors.emplace_back(SimulationContext::ValidationStage::NODES,
                                               format_error(code, ctx.node_names.name_of(n)));
        };
        const bool ponded_2d_start =
            has_2d_surface && ctx.options.allow_ponding && ctx.nodes.type[un] == NodeType::STORAGE;
        if (ctx.nodes.is_virtual[un] == 0 && !ponded_2d_start &&
            ctx.nodes.init_depth[un] > ctx.nodes.full_depth[un] + ctx.nodes.sur_depth[un])
            hold(ERR_NODE_DEPTH);
        if (ctx.nodes.type[un] == NodeType::STORAGE &&
            node::getVolume(ctx.nodes, n, ctx.nodes.full_depth[un], &ctx.tables, unit_sys,
                            &ctx.node_subtypes) < 0.0)
            hold(ERR_STORAGE_VOLUME);
        const int r =
            ctx.nodes.type[un] == NodeType::DIVIDER ? ctx.node_subtypes.divider_row(n) : -1;
        if (r < 0)
            continue;
        const auto& D = ctx.node_subtypes.dividers;
        const auto ur = static_cast<std::size_t>(r);
        // legacy divider_validate (node.c:1234-1252): the diversion link must exist and touch
        // the divider, else ERROR 136 (a divider without one used to run with an undefined
        // split), unless its name is undefined, which is ERROR 209 at its row. A weir divider
        // whose height or coefficient is not positive, or whose minimum flow is above its full
        // flow, is ERROR 137.
        const int dl = D.link[ur];
        const bool bad_name = dl < 0 && !D.link_name[ur].empty() && D.link_name[ur] != "*";
        if (!bad_name && (dl < 0 || dl >= n_links ||
                          (ctx.links.node1[static_cast<std::size_t>(dl)] != n &&
                           ctx.links.node2[static_cast<std::size_t>(dl)] != n)))
            hold(ERR_DIVIDER_LINK);
        if (D.method[ur] == DividerType::WEIR) {
            const double dh = D.max_depth[ur];
            const double cw = D.cd[ur];
            if (dh <= 0.0 || cw <= 0.0 || D.cutoff[ur] > cw * std::pow(dh, 1.5) / qcf)
                hold(ERR_WEIR_DIVIDER);
        }
    }

    // -------------------------------------------------------------------------
    // Report flag propagation (matches legacy project_validate project.c:260-266)
    // -------------------------------------------------------------------------
    // Propagate rpt_subcatchments / rpt_nodes / rpt_links from SimulationOptions
    // to per-object rpt_flag vectors.  ALL → every object; SOME → named objects;
    // NONE → no objects. A name that matches nothing is WARNING 109 and the run
    // goes on: legacy stops with ERROR 209 (report.c:173), which USEPA #171 /
    // issue #21 asked to soften, and the engine had been dropping it silently.
    {
        auto& opts = ctx.options;

        // Subcatchments
        if (opts.rpt_subcatchments == 1) { // ALL
            std::fill(ctx.subcatches.rpt_flag.begin(), ctx.subcatches.rpt_flag.end(), 1);
        } else if (opts.rpt_subcatchments == 2) { // SOME
            for (const auto& name : opts.rpt_subcatch_names) {
                int idx = ctx.subcatch_names.find(name);
                if (idx >= 0)
                    ctx.subcatches.rpt_flag[static_cast<std::size_t>(idx)] = 1;
                else
                    ctx.warnings.push_back(format_warning(WARN_REPORT_OBJECT_UNDEFINED, name));
            }
        }
        // NONE (0): leave all zeros

        // Nodes
        if (opts.rpt_nodes == 1) { // ALL
            std::fill(ctx.nodes.rpt_flag.begin(), ctx.nodes.rpt_flag.end(), 1);
        } else if (opts.rpt_nodes == 2) { // SOME
            for (const auto& name : opts.rpt_node_names) {
                int idx = ctx.node_names.find(name);
                if (idx >= 0)
                    ctx.nodes.rpt_flag[static_cast<std::size_t>(idx)] = 1;
                else
                    ctx.warnings.push_back(format_warning(WARN_REPORT_OBJECT_UNDEFINED, name));
            }
        }

        // Links
        if (opts.rpt_links == 1) { // ALL
            std::fill(ctx.links.rpt_flag.begin(), ctx.links.rpt_flag.end(), 1);
        } else if (opts.rpt_links == 2) { // SOME
            for (const auto& name : opts.rpt_link_names) {
                int idx = ctx.link_names.find(name);
                if (idx >= 0)
                    ctx.links.rpt_flag[static_cast<std::size_t>(idx)] = 1;
                else
                    ctx.warnings.push_back(format_warning(WARN_REPORT_OBJECT_UNDEFINED, name));
            }
        }
    }

    // -------------------------------------------------------------------------
    // Auto-set "ignore process" flags for absent object classes, matching the
    // legacy project_validate() (project.c:221-222). With no aquifers there is
    // no groundwater to compute; with no snowpacks there is no snowmelt. This
    // couples the process flags to model content so the runtime guards and the
    // report process-model echo behave exactly like the legacy engine.
    // (FLOW_ROUTING NONE => ignore_routing is handled at parse time in
    // OptionsHandler; IGNORE_RAINFALL => no RDII is realized at runtime.)
    // -------------------------------------------------------------------------
    if (ctx.aquifers.count() == 0)
        ctx.options.ignore_groundwater = true; // project.c:222
    // A REMOVAL row's subcatchment never defined is ERROR 209. Its fractions are checked as
    // legacy's snow_validateSnowmelt checks them (ERROR 182 above 1.01 in all,
    // SWMMEngine::validate_project) and no further (owner 2026-12-08): a negative fraction or a
    // transfer with no subcatchment named runs, the transfer moving no snow.
    for (int i = 0; i < ctx.snowpacks.count(); ++i) {
        const std::string& to = ctx.snowpacks.removal_subcatch[i];
        if (!to.empty() && ctx.subcatch_names.find(to) < 0)
            ctx.push_row_error(format_error(ERR_NAME, to), "SNOWPACKS", to, 8);
    }
    if (ctx.snowpacks.count() == 0)
        ctx.options.ignore_snow_melt = true; // project.c:221

    // Hydrology names legacy finds while it reads the row (benchmarks #10): ERROR 209 at the
    // row for an [EVAPORATION] or [TEMPERATURE] series or recovery pattern, an aquifer's
    // evaporation pattern, or an LID drain's curve that is never defined.
    {
        const auto& o = ctx.options;
        if (!o.evap_ts_name.empty() && ctx.find_timeseries(o.evap_ts_name) < 0)
            ctx.push_row_error(format_error(ERR_NAME, o.evap_ts_name), "EVAPORATION",
                               o.evap_ts_name, 1);
        if (!o.evap_recovery_pat.empty() && !ctx.pattern_declared(o.evap_recovery_pat))
            ctx.push_row_error(format_error(ERR_NAME, o.evap_recovery_pat), "EVAPORATION",
                               o.evap_recovery_pat, 1);
        if (!o.temp_ts_name.empty() && ctx.find_timeseries(o.temp_ts_name) < 0)
            ctx.push_row_error(format_error(ERR_NAME, o.temp_ts_name), "TEMPERATURE",
                               o.temp_ts_name, 1);
        for (const auto& pat : ctx.aquifers.upper_evap_pat)
            if (!pat.empty() && !ctx.pattern_declared(pat))
                ctx.push_row_error(format_error(ERR_NAME, pat), "AQUIFERS", pat, 13);
        for (const auto& curve : ctx.lid_controls.drain_curve)
            if (!curve.empty() && ctx.find_curve(curve) < 0)
                ctx.push_row_error(format_error(ERR_NAME, curve), "LID_CONTROLS", curve, 8);
    }

    // Every name is bound now: a row error held for a name defined further down is the row's
    // error when the name is defined, else the 209 raised above for it is (benchmarks #10).
    ctx.report_held_row_errors();
    ctx.declared_patterns.clear();
    ctx.declared_unit_hyds.clear();

    // -------------------------------------------------------------------------
    // Release excess vector capacity accumulated during parsing
    // -------------------------------------------------------------------------
    {
        perf::ScopedTimer _pt(perf::sec_res_shrink);
        ctx.shrink_all_to_fit();
    }

    // Relational refactor (Phase 4): the side-table rows were populated directly
    // by the parse/resolution writers above; this only re-derives the base→row
    // reverse map and sizes it to the final node count (a consistency pass after
    // any in-parse re-types). No build-from-wide.
    ctx.node_subtypes.rebuild_index(ctx.nodes.count());
    lidnode::validate(ctx);
}

namespace {

/// Whether a link other than @p except_j evaluates through @p slot.
bool cheb_slot_referenced(const SimulationContext& ctx, int slot, int except_j) {
    const auto& idx = ctx.links.xsect_cheb_idx;
    for (std::size_t uj = 0; uj < idx.size(); ++uj)
        if (idx[uj] == slot && static_cast<int>(uj) != except_j)
            return true;
    return false;
}

} // namespace

int take_cheb_slot(SimulationContext& ctx, int j, bool reuse_own) {
    const int own = ctx.links.xsect_cheb_idx[static_cast<std::size_t>(j)];
    if (reuse_own && own >= 0 && !cheb_slot_referenced(ctx, own, j))
        return own;
    if (!ctx.cheb_free_slots.empty()) {
        const int slot = ctx.cheb_free_slots.back();
        ctx.cheb_free_slots.pop_back();
        return slot;
    }
    // ctx.cheb_sections is a std::deque, so the pointers the batch groups and
    // every FvGeometry::xs hold into it stay valid across this growth.
    ctx.cheb_sections.emplace_back();
    ctx.cheb_boundaries.emplace_back();
    return static_cast<int>(ctx.cheb_sections.size()) - 1;
}

void release_cheb_slot(SimulationContext& ctx, int slot) {
    if (slot < 0 || static_cast<std::size_t>(slot) >= ctx.cheb_sections.size())
        return;
    if (cheb_slot_referenced(ctx, slot, -1))
        return;
    if (std::find(ctx.cheb_free_slots.begin(), ctx.cheb_free_slots.end(), slot) ==
        ctx.cheb_free_slots.end())
        ctx.cheb_free_slots.push_back(slot);
}

namespace {

/// Clears the section of every link in @p links and returns to the free list each slot no link
/// uses any more, in one pass over the links: release_cheb_slot per link scans them all for each,
/// 2.9 s to switch 100,000 circles to LEGACY.
void release_link_slots(SimulationContext& ctx, const std::vector<int>& links) {
    auto& idx = ctx.links.xsect_cheb_idx;
    std::vector<int> old;
    for (const int j : links) {
        int& slot = idx[static_cast<std::size_t>(j)];
        if (slot >= 0)
            old.push_back(slot);
        slot = -1;
    }
    const std::size_t n = ctx.cheb_sections.size();
    std::vector<char> keep(n, 0); // still referenced, or already free
    for (const int s : idx)
        if (s >= 0 && static_cast<std::size_t>(s) < n)
            keep[static_cast<std::size_t>(s)] = 1;
    for (const int s : ctx.cheb_free_slots)
        if (s >= 0 && static_cast<std::size_t>(s) < n)
            keep[static_cast<std::size_t>(s)] = 1;
    for (const int s : old)
        if (static_cast<std::size_t>(s) < n && !keep[static_cast<std::size_t>(s)]) {
            keep[static_cast<std::size_t>(s)] = 1;
            ctx.cheb_free_slots.push_back(s);
        }
}

/// One CIRCULAR or FORCE_MAIN link's section recomputed on an opened model: it leaves the circle
/// it had, its section is computed as the deck open computes it, and its full values and the
/// conduit's flow scalars are written. False, with the link's full values untouched, when it is not
/// such a link or its Geom1-4 describe no section.
bool reresolve_circle_link(SimulationContext& ctx, int j, ExactCircles& cache) {
    if (!is_exact_circle_link(ctx, j))
        return false;
    const auto uj = static_cast<std::size_t>(j);
    const int old_slot = ctx.links.xsect_cheb_idx[uj];
    ctx.links.xsect_cheb_idx[uj] = -1;
    release_cheb_slot(ctx, old_slot);
    SectionFull full;
    if (resolve_standard_section(ctx, j, cache, full) != StandardSection::RESOLVED)
        return false;
    ctx.links.xsect_y_full[uj] = full.y_full;
    ctx.links.xsect_a_full[uj] = full.a_full;
    ctx.links.xsect_r_full[uj] = full.r_full;
    ctx.links.xsect_s_full[uj] = full.s_full;
    ctx.links.xsect_s_max[uj] = full.s_max;
    ctx.links.xsect_w_max[uj] = full.w_max;
    ctx.links.xsect_yw_max[uj] = full.yw_max;
    recompute_conduit_flow_properties(ctx, j);
    return true;
}

} // namespace

int resolve_circle_link(SimulationContext& ctx, int j) {
    ExactCircles cache;
    return reresolve_circle_link(ctx, j, cache) ? 0 : 1;
}

int resolve_custom_link(SimulationContext& ctx, int j) {
    const auto uj = static_cast<std::size_t>(j);
    const auto& cname = ctx.links.pump_curve_name[uj];
    const int ci = cname.empty() ? -1 : ctx.find_curve(cname);
    const double y_full = ctx.links.xsect_y_full[uj];
    if (ci < 0 || ci >= ctx.n_tables() || !(y_full > 0.0))
        return 1;
    const auto& tbl = ctx.tables.tables[static_cast<std::size_t>(ci)];
    if (tbl.x.size() < 2)
        return 1;
    // Push-back only: tables other links point at stay where they are.
    const int ti = static_cast<int>(ctx.transect_tables.size());
    ctx.transect_tables.push_back(custom_section_table(cname, tbl, y_full));
    const XSectParams xs = custom_full_values(ctx, ti, y_full);
    ctx.links.xsect_curve[uj] = ti;
    ctx.links.xsect_a_full[uj] = xs.a_full;
    ctx.links.xsect_r_full[uj] = xs.r_full;
    ctx.links.xsect_w_max[uj] = xs.w_max;
    ctx.links.xsect_s_full[uj] = xs.s_full;
    ctx.links.xsect_s_max[uj] = xs.s_max;
    ctx.links.xsect_yw_max[uj] = xs.yw_max;
    ctx.links.xsect_a_bot[uj] = xs.a_bot;
    recompute_conduit_flow_properties(ctx, j);
    return 0;
}

void refresh_tabulated_link(SimulationContext& ctx, int j) {
    const auto uj = static_cast<std::size_t>(j);
    const int ti = ctx.links.xsect_curve[uj];
    if (ti < 0 || static_cast<std::size_t>(ti) >= ctx.transect_tables.size())
        return;
    // The deck open's shape pass: CUSTOM keeps its own full depth, IRREGULAR and
    // STREET take theirs from the table, and a STREET link's a_bot is left alone.
    const XsectShape shape = ctx.links.xsect_shape[uj];
    XSectParams xs;
    xs.type = link::translateShape(shape);
    link::applyTabulatedXSectParams(xs, ctx.transect_tables[static_cast<std::size_t>(ti)],
                                    ctx.links.xsect_y_full[uj], ti);
    ctx.links.xsect_y_full[uj] = xs.y_full;
    ctx.links.xsect_a_full[uj] = xs.a_full;
    ctx.links.xsect_r_full[uj] = xs.r_full;
    ctx.links.xsect_w_max[uj] = xs.w_max;
    ctx.links.xsect_s_full[uj] = xs.s_full;
    ctx.links.xsect_s_max[uj] = xs.s_max;
    ctx.links.xsect_yw_max[uj] = xs.yw_max;
    if (shape != XsectShape::STREET_XSECT)
        ctx.links.xsect_a_bot[uj] = xs.a_bot;
    recompute_conduit_flow_properties(ctx, j);
}

namespace {

/// rebuild_*_sections for links of @p shape drawn from @p source with name @p name.
int rebuild_sections_from(SimulationContext& ctx, XsectShape shape, int source,
                          const std::string& name) {
    if (ctx.state != EngineState::OPENED)
        return 0;
    const int t_us = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const double t_ucf = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(t_us)];
    std::vector<int> rebuilt, kept;
    int n = 0;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.xsect_shape[uj] != shape || !ieq(ctx.links.pump_curve_name[uj], name))
            continue;
        const int ti = ctx.links.xsect_curve[uj];
        if (ti < 0 || static_cast<std::size_t>(ti) >= ctx.transect_tables.size())
            continue;
        auto& slot = ctx.transect_tables[static_cast<std::size_t>(ti)];
        // A CUSTOM table is built at its link's full depth; a link whose section was
        // never built still holds the curve's table index here, not a table.
        if (shape == XsectShape::CUSTOM &&
            (!(slot.y_full > 0.0) || slot.y_full != ctx.links.xsect_y_full[uj]))
            continue;
        if (std::find(kept.begin(), kept.end(), ti) != kept.end())
            continue;
        if (std::find(rebuilt.begin(), rebuilt.end(), ti) == rebuilt.end()) {
            transect::TransectData td;
            bool built = true;
            if (shape == XsectShape::CUSTOM) {
                const auto& tbl = ctx.tables.tables[static_cast<std::size_t>(source)];
                built = tbl.type == TableType::CURVE_SHAPE && tbl.x.size() >= 2;
                if (built)
                    td = custom_section_table(slot.name, tbl, slot.y_full);
            } else if (shape == XsectShape::STREET_XSECT) {
                td.name = slot.name;
                build_street_table(ctx, source, td);
            } else {
                built = transect::buildFromStore(ctx.transects, source, t_ucf, td);
            }
            if (!built || !(td.y_full > 0.0) || !(td.a_full > 0.0)) {
                kept.push_back(ti);
                continue;
            }
            slot = std::move(td);
            rebuilt.push_back(ti);
        }
        refresh_tabulated_link(ctx, j);
        ++n;
    }
    return n;
}

} // namespace

int rebuild_shape_curve_sections(SimulationContext& ctx, int source) {
    if (source < 0 || source >= ctx.n_tables())
        return 0;
    // Only the curve itself: a time series may have the same name.
    const auto& name = ctx.tables.tables[static_cast<std::size_t>(source)].id;
    if (ctx.find_curve(name) != source)
        return 0;
    return rebuild_sections_from(ctx, XsectShape::CUSTOM, source, name);
}

int rebuild_street_sections(SimulationContext& ctx, int source) {
    if (source < 0 || source >= ctx.streets.count())
        return 0;
    return rebuild_sections_from(ctx, XsectShape::STREET_XSECT, source,
                                 ctx.streets.names[static_cast<std::size_t>(source)]);
}

int rebuild_transect_sections(SimulationContext& ctx, int source) {
    if (source < 0 || source >= ctx.transects.count())
        return 0;
    return rebuild_sections_from(ctx, XsectShape::IRREGULAR, source,
                                 ctx.transects.names[static_cast<std::size_t>(source)]);
}

void apply_xsect_geometry(SimulationContext& ctx, XsectGeometryMode mode) {
    if (mode == ctx.options.xsect_geometry)
        return;
    ctx.options.xsect_geometry = mode;
    std::vector<int> circles;
    for (int j = 0; j < ctx.n_links(); ++j)
        if (is_exact_circle_link(ctx, j))
            circles.push_back(j);
    release_link_slots(ctx, circles);
    ExactCircles cache;
    if (mode == XsectGeometryMode::EXACT)
        compile_exact_circles_ahead(ctx, circles, cache);
    for (const int j : circles)
        reresolve_circle_link(ctx, j, cache);
}

int resolve_polygon_section(SimulationContext& ctx, int j, std::string* error) {
    const auto uj = static_cast<std::size_t>(j);
    int ci = -1;
    if (const std::string why = polygon_curve_problem(ctx, uj, ci); !why.empty()) {
        if (error)
            *error = why;
        return 1;
    }
    PendingSection ps;
    build_polygon_boundary(ctx, uj, ci, ps);
    compile_pending({&ps}, 1);
    return install_polygon_section(ctx, j, ps, error);
}

} /* namespace openswmm::input */
