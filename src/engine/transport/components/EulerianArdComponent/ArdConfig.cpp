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
 * @file      ArdConfig.cpp
 * @brief     transport.ard component apply hook — phase E3 body (dispersion
 *        subset of model.ard).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../../../core/UnitConversion.hpp"
#include "ArdConfig.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "../../../core/ErrorCodes.hpp"
#include "../../../core/FileIO.hpp" // issue #7: UTF-8 paths on Windows
#include "../../../core/SimulationContext.hpp"
#include "../../../input/InputParseUtils.hpp"
#include "../../../plugins/ComponentRowErrors.hpp"
#include "../../../plugins/ProcessComponentRegistry.hpp"

namespace openswmm::transport {

namespace {

constexpr const char* kArdId = "org.hydrocouple.openswmm.transport.ard";

/**
 * @brief Split ARD configuration row on spaces/tabs without quote or comment interpretation.
 * @param[in] line Already stripped configuration text.
 * @return Owning nonempty token strings; allocation can throw, no model mutation.
 */
std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> toks;
    std::string cur;
    for (const char ch : line) {
        if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) {
                toks.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty())
        toks.push_back(cur);
    return toks;
}

/**
 * @brief Uppercase a copied ARD keyword through unsigned-byte C locale conversion.
 * @param[in] s Owned byte string copy.
 * @return Uppercase text, caller input unchanged; allocation may throw, no model/clock change.
 */
std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

/**
 * @brief Parse a double; false if the token is not fully numeric.
 *
 * @details Parse one complete numeric token; hexadecimal is refused, as on every other reader
 * (input::parse_double_strict, benchmarks #10).
 * @param[in] tok Nonempty numeric text, full consumption required.
 * @param[out] out Parsed scalar; unchanged when the token is not a number. No unit conversion.
 * @return True for complete parse, including NaN/inf. Caller branches apply sign policy, not
 * generic finite validation.
 */
bool parse_value(const std::string& tok, double& out) {
    return !tok.empty() && input::parse_double_strict(tok, out);
}

/// Legacy's error @p code naming @p tok in [@p section]: v6's words @p what after the tag
/// (input::token_error; benchmarks #10 P9b slice d4).
std::string tokErr(int code, const std::string& tok, const std::string& section,
                   const std::string& what) {
    return input::token_error(code, tok, "[" + section + "] " + what);
}

/// ERROR 203 (too few items) in [@p section]: the row's form after the tag.
std::string itemsErr(const std::string& section, const std::string& form) {
    return input::token_error(ERR_ITEMS, "", "[" + section + "] expects " + form);
}

/**
 * @brief Legacy's error @p code naming @p tok for boundary or source row @p row of [@p section]:
 *     with the .ard file and the row's line when it has one (owner D-1, benchmarks #10 P9b
 *     slice d4); a v6 text (@p code 0) keeps its words after the section tag.
 */
std::string rowError(const SimulationContext& ctx, const ArdTransportRow& row, const char* section,
                     int code, const std::string& tok, const std::string& what) {
    std::string err =
        code != 0 ? tokErr(code, tok, section, what) : "[" + std::string(section) + "] " + what;
    const auto& file = ctx.ard_config.config_file;
    if (row.line > 0 && !file.empty())
        err = input::file_row_error(std::move(err), section, file, row.line);
    return err;
}

/**
 * @brief Replace ARD component configuration and apply shared scalar scheme/limiter options.
 * @param[in,out] ctx Final native link names/subtypes and quality options; resets ard_config
 * defaults, installs dispersion/raw boundary/source rows, may mutate ctx.options.fv
 * scheme/limiter and append warnings.
 * @param[in] config TRANSPORT_OPTIONS, CONDUIT_DISPERSION, TRANSPORT_BOUNDARIES and
 * TRANSPORT_SOURCES sections plus source_path for relative diagnostic-output path resolution;
 * read synchronously.
 * @param[in,out] errors Appends syntax/name/range diagnostics in file order (legacy's code where a
 * token is at fault, the .ard file and line in the text); newly added errors reset ard_config,
 * but shared fv scheme/limiter options already applied by an accepted row are not restored.
 * @note Parses OFF/FISCHER/display-length²/s dispersion, positive display TARGET_DX, scalar
 * scheme/ limiter and detail path. Boundaries need nonnegative constant or named series,
 * distributed sources permit signed extraction; species/series binding deferred. STORAGE_MIXING
 * refused. Numeric parser does not reject NaN/inf generally, sign comparisons alone qualify many
 * fields. Duplicate conduit rows error; repeated options last-win. Successful configured but
 * bypassed content warns. No file open, mesh/state seeding, water/clock advance.
 * Allocation/filesystem conversion can leave partial config/shared options; exclusive setup, no
 * transactional rollback.
 */
void applyArdSections(SimulationContext& ctx, const components::ComponentConfigSections& config,
                      std::vector<std::string>& errors) {
    // Reset wholesale so a reopened model never inherits stale rows.
    ctx.ard_config = ArdConfigData{};
    ctx.ard_config.config_file = config.name;

    const std::size_t errors_before = errors.size();

    // Each row's error is placed at its row, legacy's code where a token is at fault; they are
    // appended in file order before the check below (benchmarks #10 P9b slice d4). A row's value
    // is read before its extra tokens, and nothing is assigned until the row has passed both.
    components::RowErrors rows(config, nullptr);

    for (const auto& sec : config.sections) {
        const std::string& tag = sec.first;
        const auto si = static_cast<std::size_t>(&sec - config.sections.data());
        rows.section(tag, si < config.lines.size() ? &config.lines[si] : nullptr);

        if (tag == "TRANSPORT_OPTIONS") {
            for (const auto& line : sec.second) {
                rows.row(sec.second, line);
                const auto toks = tokenize(line);
                if (toks.empty())
                    continue;
                if (toks.size() < 2) {
                    rows.push(itemsErr(tag, "<key> <value>"));
                    continue;
                }
                const std::string key = upper(toks[0]);
                if (key == "DISPERSION") {
                    const std::string val = upper(toks[1]);
                    ArdDispersionMode mode = ArdDispersionMode::VALUE;
                    double d = 0.0;
                    if (val == "OFF") {
                        mode = ArdDispersionMode::OFF;
                    } else if (val == "FISCHER") {
                        mode = ArdDispersionMode::FISCHER;
                    } else if (!parse_value(toks[1], d) || d < 0.0) {
                        rows.push(tokErr(ERR_NUMBER, toks[1], tag,
                                         "DISPERSION (OFF, FISCHER or a non-negative coefficient, "
                                         "display units, len²/s)"));
                        continue;
                    }
                    if (toks.size() != 2) {
                        rows.push("[TRANSPORT_OPTIONS] DISPERSION expects exactly "
                                  "one argument (OFF | FISCHER | value): '" +
                                  line + "'.");
                        continue;
                    }
                    ctx.ard_config.dispersion_mode = mode;
                    if (mode == ArdDispersionMode::VALUE)
                        ctx.ard_config.dispersion_value = d;
                } else if (key == "SCALAR_SCHEME") {
                    // E5a: aliases of the internal FV transport config
                    // (plan §4). model.ard wins over [OPTIONS] FV_* — the
                    // component applies after the options parse.
                    const std::string v = upper(toks[1]);
                    fv::ScalarScheme scheme = fv::ScalarScheme::UPWIND;
                    if (v == "UPWIND")
                        scheme = fv::ScalarScheme::UPWIND;
                    else if (v == "MUSCL")
                        scheme = fv::ScalarScheme::MUSCL;
                    else if (v == "QUICKEST_ULTIMATE")
                        scheme = fv::ScalarScheme::QUICKEST_ULTIMATE;
                    else {
                        rows.push(tokErr(ERR_KEYWORD, toks[1], tag,
                                         "SCALAR_SCHEME (UPWIND|MUSCL|QUICKEST_ULTIMATE)"));
                        continue;
                    }
                    if (toks.size() != 2) {
                        rows.push("[TRANSPORT_OPTIONS] SCALAR_SCHEME expects "
                                  "UPWIND | MUSCL | QUICKEST_ULTIMATE.");
                        continue;
                    }
                    ctx.ard_config.sets_scalar_scheme = true; // IO3c
                    ctx.options.fv.scalar_scheme = scheme;
                } else if (key == "LIMITER") {
                    const std::string v = upper(toks[1]);
                    fv::Limiter limiter = fv::Limiter::MINMOD;
                    if (v == "MINMOD")
                        limiter = fv::Limiter::MINMOD;
                    else if (v == "VANLEER")
                        limiter = fv::Limiter::VANLEER;
                    else if (v == "SUPERBEE")
                        limiter = fv::Limiter::SUPERBEE;
                    else {
                        rows.push(
                            tokErr(ERR_KEYWORD, toks[1], tag, "LIMITER (MINMOD|VANLEER|SUPERBEE)"));
                        continue;
                    }
                    if (toks.size() != 2) {
                        rows.push("[TRANSPORT_OPTIONS] LIMITER expects MINMOD | "
                                  "VANLEER | SUPERBEE.");
                        continue;
                    }
                    ctx.ard_config.sets_limiter = true; // IO3c
                    ctx.options.fv.limiter = limiter;
                } else if (key == "TARGET_DX") {
                    // E5b: the plan §8 open item resolved — transport-mesh
                    // cell length under non-FV hydraulics (display units).
                    // Under FLOW_ROUTING FV the engine warns and ignores it
                    // (the solver mesh governs).
                    double v = 0.0;
                    if (!parse_value(toks[1], v) || !(v > 0.0)) {
                        rows.push(tokErr(ERR_NUMBER, toks[1], tag,
                                         "TARGET_DX (a positive cell length, display length "
                                         "units)"));
                        continue;
                    }
                    if (toks.size() != 2) {
                        rows.push("[TRANSPORT_OPTIONS] TARGET_DX expects a "
                                  "positive cell length (display length units).");
                        continue;
                    }
                    ctx.ard_config.target_dx = v;
                } else if (key == "DETAILED_OUTPUT") {
                    if (toks.size() != 2) {
                        rows.push("[TRANSPORT_OPTIONS] DETAILED_OUTPUT expects "
                                  "one path argument.");
                        continue;
                    }
                    // Relative paths resolve against the CONFIG file's own
                    // directory (component-file locality, like the config
                    // itself resolves against the .inp).
                    namespace fsys = std::filesystem;
                    // utf8_path/path_utf8, not fsys::path(std::string)/.string():
                    // the token and the config's own path are UTF-8, and the
                    // narrow forms decode/encode in the ANSI code page (#7).
                    fsys::path p = openswmm::io::utf8_path(toks[1]);
                    if (p.is_relative()) {
                        const fsys::path base =
                            openswmm::io::utf8_path(config.source_path).parent_path();
                        if (!base.empty())
                            p = base / p;
                    }
                    ctx.ard_config.detailed_output_path = openswmm::io::path_utf8(p);
                } else {
                    rows.push(tokErr(ERR_KEYWORD, toks[0], tag,
                                     "key (DISPERSION|SCALAR_SCHEME|LIMITER|TARGET_DX|"
                                     "DETAILED_OUTPUT)"));
                }
            }
        } else if (tag == "CONDUIT_DISPERSION") {
            for (const auto& line : sec.second) {
                rows.row(sec.second, line);
                const auto toks = tokenize(line);
                if (toks.size() < 2) {
                    rows.push(itemsErr(tag, "<conduit> <value>"));
                    continue;
                }
                const int link = ctx.link_names.find(toks[0]);
                if (link < 0) {
                    rows.push(tokErr(ERR_NAME, toks[0], tag, "conduit"));
                    continue;
                }
                if (ctx.link_subtypes.conduit_row(link) < 0) {
                    rows.push("[CONDUIT_DISPERSION] link '" + toks[0] +
                              "' is not a conduit — dispersion applies to conduits "
                              "only (structures are zero-volume passthrough).");
                    continue;
                }
                double d = 0.0;
                if (!parse_value(toks[1], d) || d < 0.0) {
                    rows.push(tokErr(ERR_NUMBER, toks[1], tag,
                                     toks[0] + " (a non-negative coefficient, display units, "
                                               "len²/s)"));
                    continue;
                }
                if (toks.size() != 2) {
                    rows.push("[CONDUIT_DISPERSION] expects '<conduit_name> "
                              "<value>': '" +
                              line + "'.");
                    continue;
                }
                bool dup = false;
                for (const int prev : ctx.ard_config.conduit_disp_link)
                    if (prev == link) {
                        dup = true;
                        break;
                    }
                if (dup) {
                    rows.push("[CONDUIT_DISPERSION] duplicate row for conduit '" + toks[0] + "'.");
                    continue;
                }
                ctx.ard_config.conduit_disp_link.push_back(link);
                ctx.ard_config.conduit_disp_value.push_back(d);
            }
        } else if (tag == "TRANSPORT_BOUNDARIES" || tag == "TRANSPORT_SOURCES") {
            // E5a. Rows are stored RAW — species are resolved after every
            // component has applied (order-independence w.r.t. the reactions
            // component; see resolveArdTransportRows). Syntax and numerics
            // are validated here, where the row text is at hand; each row
            // keeps its line for the names' errors at the open.
            const bool is_bc = (tag == "TRANSPORT_BOUNDARIES");
            for (const auto& line : sec.second) {
                rows.row(sec.second, line);
                const auto toks = tokenize(line);
                if (toks.size() < 4) {
                    rows.push(itemsErr(tag, "<" + std::string(is_bc ? "node" : "conduit") +
                                                "> <species> VALUE <v> | TIMESERIES <name>"));
                    continue;
                }
                ArdTransportRow row;
                row.element = toks[0];
                row.species = toks[1];
                row.line = rows.line();
                const std::string mode = upper(toks[2]);
                if (mode == "VALUE") {
                    double v = 0.0;
                    // P1.4: a boundary CONCENTRATION below zero is
                    // meaningless and stays refused; a source RATE below
                    // zero is extraction (D-NS1) and is accepted here, then
                    // warned once in resolveArdTransportRows.
                    if (!parse_value(toks[3], v) || (is_bc && v < 0.0)) {
                        rows.push(tokErr(ERR_NUMBER, toks[3], tag,
                                         is_bc ? "VALUE (a non-negative concentration)"
                                               : "VALUE (a mass rate)"));
                        continue;
                    }
                    row.value = v;
                } else if (mode == "TIMESERIES") {
                    row.is_ts = true;
                    row.ts_name = toks[3];
                } else {
                    rows.push(tokErr(ERR_KEYWORD, toks[2], tag, "mode (VALUE|TIMESERIES)"));
                    continue;
                }
                if (toks.size() != 4) {
                    rows.push("[" + tag + "] expects '<" + std::string(is_bc ? "node" : "conduit") +
                              "> <species> VALUE <v> | TIMESERIES <name>': '" + line + "'.");
                    continue;
                }
                (is_bc ? ctx.ard_config.boundary_rows : ctx.ard_config.source_rows)
                    .push_back(std::move(row));
            }
        } else if (tag == "STORAGE_MIXING") {
            rows.push_at({}, 0,
                         "[STORAGE_MIXING] arrives with plan phase E2b (Eulerian ARD "
                         "plan) — not yet implemented.");
        } else {
            rows.push_at({}, 0,
                         "model.ard: unknown section [" + tag +
                             "] (E5a recognizes: [TRANSPORT_OPTIONS] "
                             "[CONDUIT_DISPERSION] [TRANSPORT_BOUNDARIES] "
                             "[TRANSPORT_SOURCES]).");
        }
    }

    rows.flush(errors);
    if (errors.size() != errors_before) {
        ctx.ard_config = ArdConfigData{}; // never half-apply
        return;
    }
    ctx.ard_config.configured = true;

    // Silent-bypass enumeration (R4 validation lesson): every configuration
    // under which this file parses but its content reaches nothing warns at
    // open, naming the remedy. E5b: TARGET_DX and DETAILED_OUTPUT count as
    // engine content too (any_engine_content).
    if (ctx.ard_config.any_engine_content()) {
        if (ctx.options.ignore_quality) {
            ctx.warnings.push_back("A transport.ard component is configured but IGNORE_QUALITY "
                                   "is YES — the quality stage does not run, so none of its "
                                   "dispersion/boundary/source configuration applies this "
                                   "simulation.");
        } else if (ctx.options.quality_solver != QualitySolverKind::EULERIAN_ARD) {
            // X1: "the LEGACY engine" became "the selected engine" when
            // LAGRANGIAN joined the enum — the old wording would have
            // misnamed the engine on a LARD deck.
            ctx.warnings.push_back("A transport.ard component is configured but QUALITY_SOLVER "
                                   "is not EULERIAN_ARD — its dispersion/boundary/source "
                                   "configuration is inert under the selected engine. Set "
                                   "[OPTIONS] QUALITY_SOLVER EULERIAN_ARD to activate it.");
        } else if (ctx.n_pollutants() == 0 && ctx.ard_config.any_dispersion()) {
            // E4/R6: MSX species now transport (and disperse) under the ARD
            // engine, so an MSX-only model is no longer a bypass. The
            // reactions component may apply before OR after this hook, so
            // test the [PROCESS_COMPONENTS] registrations, which are
            // order-independent, rather than ctx.reactions.
            bool has_reactions_component = false;
            for (const auto& spec : ctx.process_component_specs)
                if (spec.id == "org.hydrocouple.openswmm.reactions")
                    has_reactions_component = true;
            if (!has_reactions_component)
                ctx.warnings.push_back("A transport.ard component configures dispersion but the "
                                       "model has no [POLLUTANTS] and no reactions component — "
                                       "there are no transported species, so nothing disperses "
                                       "this simulation.");
        }
    }
}

} // namespace

/**
 * @brief Warn when FV_DISPERSION is set while EULERIAN_ARD reads its own component coefficients.
 * @param[in,out] ctx Stable shared dispersion/quality options and writable warning list.
 * @note Nonzero key plus ARD solver appends each call, no once-latch or IGNORE_QUALITY guard.
 * Does not change dispersion/state/clock; diagnostic allocation can throw, exclusive setup
 * warning phase.
 */
void warnIfFvDispersionKeyIgnored(SimulationContext& ctx) {
    if (ctx.options.fv.dispersion == 0.0)
        return;
    if (ctx.options.quality_solver != QualitySolverKind::EULERIAN_ARD)
        return;
    ctx.warnings.push_back("[OPTIONS] FV_DISPERSION is set but does not configure the Eulerian "
                           "ARD engine — it reads dispersion from the transport.ard component "
                           "(model.ard: [TRANSPORT_OPTIONS] DISPERSION OFF|FISCHER|<value> and "
                           "[CONDUIT_DISPERSION] rows). No dispersion is applied from this key. "
                           "Unifying the FV_*/ARD_* option surface arrives with plan phase E5.");
}

/**
 * @brief Test whether resolved ARD boundary rows need shared external carrier assembly.
 * @param[in] ctx Stable selected quality solver, ignore flag and resolved boundary-node array.
 * @return True for EULERIAN_ARD with quality enabled and nonempty bc_node, independent of
 * pollutant count/configured/resolved flag. No mutation/allocation or implicit binding.
 */
bool ardBoundariesNeedExternalVolumes(const SimulationContext& ctx) {
    return ctx.options.quality_solver == QualitySolverKind::EULERIAN_ARD &&
           !ctx.options.ignore_quality && !ctx.ard_config.bc_node.empty();
}

/**
 * @brief Resolve deferred MSX boundary/source rows to native element/species/time-series arrays.
 * @param[in,out] ctx Final native node/conduit names and reaction species/series registry;
 * clears dense BC/source arrays, binds accepted unique element/species tuples and sets
 * transport_rows_resolved true at normal return, even with appended errors.
 * @param[in,out] errors Appends unknown element/species/series (legacy ERROR 209) or duplicate
 * errors in file order, at each row's .ard file and line when it has one; preserves prior
 * entries.
 * @note Unconfigured/no rows marks resolved and returns. Pollutant target refused; native
 * WALL species refused under EULERIAN_ARD. Sources require conduits; constant source
 * mass/s divided by kLitersPerFt3 into native concentration*ft3/s, signed extraction warns.
 * Original raw row units retained for serialization. No mesh build/runtime state
 * seeding/water/clock change; allocation can leave partial arrays and unresolved flag. Exclusive
 * configuration barrier and later error check required.
 */
void resolveArdTransportRows(SimulationContext& ctx, std::vector<std::string>& errors) {
    auto& cfg = ctx.ard_config;
    cfg.bc_node.clear();
    cfg.bc_msx.clear();
    cfg.bc_value.clear();
    cfg.bc_ts.clear();
    cfg.src_link.clear();
    cfg.src_msx.clear();
    cfg.src_value.clear();
    cfg.src_ts.clear();
    cfg.transport_rows_resolved = false;
    if (!cfg.configured || !cfg.any_transport_rows()) {
        cfg.transport_rows_resolved = true;
        return;
    }

    // Each error with its row's line: boundaries resolve before sources, the errors are given
    // in file order (rows the API added, line 0, last). A name no object has is legacy's ERROR
    // 209 naming it, at the row's section, file and line (benchmarks #10 P9b slice d4).
    std::vector<std::pair<int, std::string>> found;
    const auto fail = [&](const ArdTransportRow& row, const char* sec, int code,
                          const std::string& tok, const std::string& what) {
        found.emplace_back(row.line > 0 ? row.line : INT_MAX,
                           rowError(ctx, row, sec, code, tok, what));
    };

    // Species must be MSX: pollutants keep their full legacy loading
    // surface ([INFLOWS] CONCEN/MASS, DWF, RDII, washoff) and allowing them
    // here would create a silent double-count question E5a refuses to have.
    const auto resolve_species = [&](const ArdTransportRow& row, const char* sec) -> int {
        const int s = ctx.reactions.find_species(row.species);
        if (s >= 0 && ctx.options.quality_solver == QualitySolverKind::EULERIAN_ARD &&
            ctx.reactions.species_is_wall[static_cast<std::size_t>(s)]) {
            fail(row, sec, 0, {},
                 "'" + row.element + "': '" + row.species +
                     "' is a WALL species. It is attached, not carried by water, so transport "
                     "boundaries/sources apply to BULK species only.");
            return -1;
        }
        if (s >= 0)
            return s;
        if (ctx.species_registry.find(row.species) >= 0) {
            fail(row, sec, 0, {},
                 "'" + row.element + "': '" + row.species +
                     "' is a pollutant — pollutant loading uses "
                     "the legacy pathways ([INFLOWS], DWF, washoff); transport "
                     "boundaries/sources apply to MSX species only (E5a).");
        } else {
            fail(row, sec, ERR_NAME, row.species,
                 "species (declare it in the reactions component's [REACTION_SPECIES])");
        }
        return -1;
    };
    const auto resolve_ts = [&](const ArdTransportRow& row, const char* sec) -> int {
        const int t = ctx.tables.find_by_kind(row.ts_name, true);
        if (t < 0)
            fail(row, sec, ERR_NAME, row.ts_name, "TIMESERIES (a [TIMESERIES])");
        return t;
    };

    for (const auto& row : cfg.boundary_rows) {
        const int nd = ctx.node_names.find(row.element);
        if (nd < 0) {
            fail(row, "TRANSPORT_BOUNDARIES", ERR_NAME, row.element, "node");
            continue;
        }
        const int s = resolve_species(row, "TRANSPORT_BOUNDARIES");
        if (s < 0)
            continue;
        int ts = -1;
        if (row.is_ts && (ts = resolve_ts(row, "TRANSPORT_BOUNDARIES")) < 0)
            continue;
        bool dup = false;
        for (std::size_t i = 0; i < cfg.bc_node.size(); ++i)
            if (cfg.bc_node[i] == nd && cfg.bc_msx[i] == s) {
                fail(row, "TRANSPORT_BOUNDARIES", 0, {},
                     "duplicate row for node '" + row.element + "' species '" + row.species + "'.");
                dup = true;
                break;
            }
        if (dup)
            continue;
        cfg.bc_node.push_back(nd);
        cfg.bc_msx.push_back(s);
        cfg.bc_value.push_back(row.value);
        cfg.bc_ts.push_back(row.is_ts ? ts : -1);
    }

    for (const auto& row : cfg.source_rows) {
        const int link = ctx.link_names.find(row.element);
        if (link < 0) {
            fail(row, "TRANSPORT_SOURCES", ERR_NAME, row.element, "conduit");
            continue;
        }
        if (ctx.link_subtypes.conduit_row(link) < 0) {
            fail(row, "TRANSPORT_SOURCES", 0, {},
                 "'" + row.element +
                     "' is not a conduit — distributed sources apply to "
                     "conduits.");
            continue;
        }
        const int s = resolve_species(row, "TRANSPORT_SOURCES");
        if (s < 0)
            continue;
        int ts = -1;
        if (row.is_ts && (ts = resolve_ts(row, "TRANSPORT_SOURCES")) < 0)
            continue;
        bool dup = false;
        for (std::size_t i = 0; i < cfg.src_link.size(); ++i)
            if (cfg.src_link[i] == link && cfg.src_msx[i] == s) {
                fail(row, "TRANSPORT_SOURCES", 0, {},
                     "duplicate row for conduit '" + row.element + "' species '" + row.species +
                         "'.");
                dup = true;
                break;
            }
        if (dup)
            continue;
        // P1.4 / D-NS1: a negative rate is legal — it means extraction — but
        // it is unusual enough to say so once at parse time, matching the
        // node seam's warning for negative [INFLOWS] quality baselines.
        // Only configured VALUE rows are scanned; a TIMESERIES that dips
        // negative at runtime is covered by the clamp warning instead
        // (X6 §2.6's recorded caveat, same reasoning).
        if (!row.is_ts && row.value < 0.0)
            ctx.warnings.push_back("[TRANSPORT_SOURCES] '" + row.element + "' species '" +
                                   row.species +
                                   "': negative rate is treated as EXTRACTION "
                                   "(D-NS1). Removal is clamped to the mass the conduit's "
                                   "cells actually hold.");
        cfg.src_link.push_back(link);
        cfg.src_msx.push_back(s);
        // VALUE rates arrive in species mass units per second; internal MSX
        // store mass is conc(mass/L)·ft³, so divide by L/ft³ once here.
        // TIMESERIES values get the same conversion at evaluation time.
        cfg.src_value.push_back(row.value / ucf::FT3_TO_L_EXACT);
        cfg.src_ts.push_back(row.is_ts ? ts : -1);
    }

    std::stable_sort(found.begin(), found.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& f : found)
        errors.push_back(std::move(f.second));

    // Resolution ran; fatality of any errors pushed above is the caller's
    // decision (the strict-vs-lenient open path).
    cfg.transport_rows_resolved = true;
}

namespace {

/**
 * @brief Shortest decimal that reads back EXACTLY (fmt_degc's convention).
 *
 * @details Format stored ARD scalar with round-trip significant digits.
 * @param[in] v Scalar in stored display/declared units, no conversion.
 * @return Owning g-format text15..17 digits using current C locale; no finite validation/model
 * mutation, string allocation can throw.
 */
std::string fmt_num(double v) {
    char buf[64];
    for (int prec = 15; prec <= 17; ++prec) {
        std::snprintf(buf, sizeof(buf), "%.*g", prec, v);
        if (std::strtod(buf, nullptr) == v)
            break;
    }
    return buf;
}

/**
 * @brief IO3c: render model.ard from the live config. Boundary/source rows come from the RAW
 * copies (element/species/value exactly as parsed — no unit conversion ever touched them; the
 * resolved arrays are derived, not authoritative). SCALAR_SCHEME and LIMITER are ALIASES of
 * [OPTIONS] FV_SCALAR_SCHEME / FV_LIMITER — but the INP writer emits the FV_* block only under
 * FLOW_ROUTING FV, so on a non-FV deck THIS file is the only carrier of that state across a
 * save. The provenance flags (sets_scalar_scheme/sets_limiter) say whether the file spelled the
 * alias: if so it re-renders with the CURRENT live value (API/GUI edits persist); if not, no
 * alias is invented (lesson 196). DETAILED_OUTPUT canonicalises to the absolute path resolved at
 * apply (the original relative spelling is not retained).
 *
 * @details Serialize configured ARD options and raw boundary/source definitions.
 * @param[in] ctx Stable internally consistent ARD arrays, native link names and valid shared fv
 * enum values.
 * @return Owning nonempty applicable sections or empty when unconfigured/default-empty.
 * Display-unit coefficients and target length preserved, sources use original declared mass/s,
 * detail path emitted verbatim. Invalid conduit IDs skipped; names/paths not quoted or escaped.
 * @note Does not serialize resolved native arrays, read series, open files or mutate
 * state/clock. String allocations may throw; parallel override arrays and enum ranges are caller
 * preconditions.
 */
std::string saveArdConfig(const SimulationContext& ctx) {
    const auto& cfg = ctx.ard_config;
    if (!cfg.configured)
        return {};
    std::string out;
    std::string opts;
    if (cfg.sets_scalar_scheme) {
        static const char* const kScalar[] = {"UPWIND", "MUSCL", "QUICKEST_ULTIMATE"};
        opts += std::string("SCALAR_SCHEME ") +
                kScalar[static_cast<int>(ctx.options.fv.scalar_scheme)] + "\n";
    }
    if (cfg.sets_limiter) {
        static const char* const kLim[] = {"MINMOD", "VANLEER", "SUPERBEE"};
        opts += std::string("LIMITER ") + kLim[static_cast<int>(ctx.options.fv.limiter)] + "\n";
    }
    if (cfg.dispersion_mode == ArdDispersionMode::FISCHER)
        opts += "DISPERSION FISCHER\n";
    else if (cfg.dispersion_mode == ArdDispersionMode::VALUE)
        opts += "DISPERSION " + fmt_num(cfg.dispersion_value) + "\n";
    if (cfg.target_dx > 0.0)
        opts += "TARGET_DX " + fmt_num(cfg.target_dx) + "\n";
    if (!cfg.detailed_output_path.empty())
        opts += "DETAILED_OUTPUT " + cfg.detailed_output_path + "\n";
    if (!opts.empty())
        out += "[TRANSPORT_OPTIONS]\n" + opts + "\n";
    if (!cfg.conduit_disp_link.empty()) {
        out += "[CONDUIT_DISPERSION]\n";
        for (std::size_t i = 0; i < cfg.conduit_disp_link.size(); ++i) {
            const int lk = cfg.conduit_disp_link[i];
            if (lk < 0 || lk >= ctx.n_links())
                continue;
            out += ctx.link_names.name_of(lk);
            out += ' ';
            out += fmt_num(cfg.conduit_disp_value[i]);
            out += "\n";
        }
        out += "\n";
    }
    const auto rows = [&out](const char* tag, const std::vector<ArdTransportRow>& rs) {
        if (rs.empty())
            return;
        out += std::string("[") + tag + "]\n";
        for (const auto& r : rs) {
            out += r.element;
            out += ' ';
            out += r.species;
            out += ' ';
            if (r.is_ts)
                out += "TIMESERIES " + r.ts_name;
            else
                out += "VALUE " + fmt_num(r.value);
            out += "\n";
        }
        out += "\n";
    };
    rows("TRANSPORT_BOUNDARIES", cfg.boundary_rows);
    rows("TRANSPORT_SOURCES", cfg.source_rows);
    return out;
}

} // namespace

/**
 * @brief Register built-in ARD parser/serializer callbacks in process singleton.
 * @note Installs org.hydrocouple.openswmm.transport.ard; duplicate policy is registry-owned. No
 * context configuration, mesh/state seeding or clock mutation. Registration may allocate/throw;
 * serialize startup before lookup.
 */
void registerArdComponent() {
    components::ProcessComponentRegistry::instance().register_component(
        kArdId,
        "Eulerian ARD transport engine configuration (E3: dispersion; "
        "boundaries/sources arrive with E5)",
        [](SimulationContext& ctx, const ProcessComponentSpec& /*spec*/,
           const components::ComponentConfigSections& config,
           std::vector<std::string>& errors) { applyArdSections(ctx, config, errors); },
        [](const SimulationContext& ctx, const ProcessComponentSpec& /*spec*/) -> std::string {
            return saveArdConfig(ctx);
        });
}

} // namespace openswmm::transport
