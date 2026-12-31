/**
 * @file      GeoPackageWriter.cpp
 * @brief     Writes a SimulationContext to GeoPackage (all SWMM input sections).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "GeoPackageWriter.hpp"
#include "ModelSupplement.hpp"
#include "../../core/Constants.hpp"
#include "ExternalContentWriter.hpp"
#include "GeoPackageSchema.hpp"
#include "GpkgUtils.hpp"
#include "GpkgGeometry.hpp"
#include "PartitionSync.hpp"
#include "ScenarioDirty.hpp"
#include "ScenarioHistory.hpp"
#include <version.h>

#include "core/NodeCoupling2D.hpp"
#include "core/SimulationContext.hpp"
#include "core/UnitConversion.hpp"
#include "data/StorageGeometry.hpp"
#include "input/PostParseResolver.hpp"
#include "data/NodeData.hpp"
#include "data/LinkData.hpp"
#include "data/SubcatchData.hpp"
#include "data/GageData.hpp"
#include "data/TableData.hpp"
#include "data/PollutantData.hpp"
#include "data/InflowData.hpp"

// 2D model definition (plain define-free data structs; reached at runtime
// through ctx.twod_io — null in non-2D engine builds).
#include "2d/data/AuthoredValues2D.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/data/BoundaryData.hpp"
#include "2d/data/PendingRows2D.hpp"
#include "2d/data/Serialize2D.hpp"
#include "2d/data/Report2DVars.hpp"
#include "core/FvOptionRows.hpp"
#ifdef OPENSWMM_HAS_2D
#include "2d/subsurface/SubsurfaceSections.hpp"
#include "2d/gw/GwTransportData.hpp"
#include "core/InpWriter.hpp"
#include "transport/components/ReactionModule/ReactionsWriter.hpp"
#endif

#include <cmath>
#include <cstdio>
#include <string>

#include "data/HydrologyData.hpp"
#include "core/DateTime.hpp"

namespace openswmm::gpkg {

namespace {
// OADates for years >= 1910 are > 3650; no relative storm exceeds 10 years.
static constexpr double kAbsoluteTsThreshold = 3650.0;

// Format a time series x value for storage in the GeoPackage.
// Stored as the RAW OADate at full double precision (the canonical "store
// internal" form). By save time PostParseResolver has already absolutized every
// series (x>=366), and on read it applies NO offset to absolute series, so the
// value round-trips bit-for-bit. The prior relative-hours/date-string forms lost
// precision to the start_date subtraction (catastrophic cancellation at ~36000),
// the 6-dp start_date, and HH:MM truncation — breaking byte-exact .out parity.
/**
 * @brief Encode a stored time-series timestamp without date-offset arithmetic.
 *
 * The unnamed second double (historical startDate) is ignored. Caller has already absolutized
 * series; no finite validation or locale-independent formatting is imposed.
 *
 * @param[in] x Raw stored OADate, formatted with %.17g.
 * @return Owned numeric timestamp string at full double precision.
 */
static std::string format_ts_timestamp(double x, double /*startDate*/) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.17g", x);
    return buf;
}
} // anonymous namespace

// ============================================================================
// Helper: enum to string conversions
// ============================================================================

/**
 * @brief Translate an internal node enum to a persisted named token.
 *
 * @param[in] t Internal enum value; unknown ordinals use JUNCTION fallback.
 * @return Static NUL-terminated canonical label; never free or modify.
 */
static const char* node_type_str(NodeType t) {
    switch (t) {
    case NodeType::JUNCTION:
        return "JUNCTION";
    case NodeType::OUTFALL:
        return "OUTFALL";
    case NodeType::DIVIDER:
        return "DIVIDER";
    case NodeType::STORAGE:
        return "STORAGE";
    }
    return "JUNCTION";
}

/**
 * @brief Translate an internal link enum to a persisted named token.
 *
 * @param[in] t Internal enum value; unknown ordinals use CONDUIT fallback.
 * @return Static NUL-terminated canonical label; never free or modify.
 */
static const char* link_type_str(LinkType t) {
    switch (t) {
    case LinkType::CONDUIT:
        return "CONDUIT";
    case LinkType::PUMP:
        return "PUMP";
    case LinkType::ORIFICE:
        return "ORIFICE";
    case LinkType::WEIR:
        return "WEIR";
    case LinkType::OUTLET:
        return "OUTLET";
    }
    return "CONDUIT";
}

// Phase 7: subtype discriminator code -> NAMED string (mirrors LinksHandler
// parse mapping). Round-tripped by the reader's *_from_str() below.
/**
 * @brief Translate the numeric orifice orientation discriminator.
 *
 * @param[in] t Stored orientation scalar; threshold comparison is used without enum validation.
 * @return Static SIDE for t>=0.5, otherwise BOTTOM (including NaN).
 */
static const char* orifice_orientation_str(double t) { // OrificeData.orifice_type
    return (t >= 0.5) ? "SIDE" : "BOTTOM";             // 1.0=SIDE, 0.0=BOTTOM
}
/**
 * @brief Translate the stored numeric weir discriminator.
 *
 * @param[in] t Finite scalar with t+0.5 representable as int; converted by truncation after
 *     adding0.5.
 * @return Static named token for a known rounded code, otherwise TRANSVERSE; never free.
 */
static const char* weir_type_str(double t) { // WeirData.weir_type
    switch (static_cast<int>(t + 0.5)) {
    case 0:
        return "TRANSVERSE";
    case 1:
        return "SIDEFLOW";
    case 2:
        return "V-NOTCH";
    case 3:
        return "TRAPEZOIDAL";
    case 4:
        return "ROADWAY";
    }
    return "TRANSVERSE";
}
/**
 * @brief Translate the stored numeric outlet rating discriminator.
 *
 * @param[in] t Finite scalar with t+0.5 representable as int; converted by truncation after
 *     adding0.5.
 * @return Static named token for a known rounded code, otherwise FUNCTIONAL/HEAD; never free.
 */
static const char* outlet_rating_str(double t) { // OutletData.outlet_type
    switch (static_cast<int>(t + 0.5)) {
    case 0:
        return "FUNCTIONAL/HEAD";
    case 1:
        return "FUNCTIONAL/DEPTH";
    case 2:
        return "TABULAR/HEAD";
    case 3:
        return "TABULAR/DEPTH";
    }
    return "FUNCTIONAL/HEAD";
}

/**
 * @brief Translate an internal outfall boundary enum to a persisted named token.
 *
 * @param[in] t Internal enum value; unknown ordinals use FREE fallback.
 * @return Static NUL-terminated canonical label; never free or modify.
 */
static const char* outfall_type_str(OutfallType t) {
    switch (t) {
    case OutfallType::FREE:
        return "FREE";
    case OutfallType::NORMAL:
        return "NORMAL";
    case OutfallType::FIXED:
        return "FIXED";
    case OutfallType::TIDAL:
        return "TIDAL";
    case OutfallType::TIMESERIES:
        return "TIMESERIES";
    }
    return "FREE";
}

/**
 * @brief Translate an internal divider enum to a persisted named token.
 *
 * @param[in] t Internal enum value; unknown ordinals use CUTOFF fallback.
 * @return Static NUL-terminated canonical label; never free or modify.
 */
static const char* divider_type_str(DividerType t) {
    switch (t) {
    case DividerType::CUTOFF:
        return "CUTOFF";
    case DividerType::OVERFLOW_DIV:
        return "OVERFLOW";
    case DividerType::TABULAR:
        return "TABULAR";
    case DividerType::WEIR:
        return "WEIR";
    }
    return "CUTOFF";
}

/**
 * @brief Translate an internal cross-section enum to a persisted named token.
 *
 * @param[in] s Internal enum value; unknown ordinals use CIRCULAR fallback.
 * @return Static NUL-terminated canonical label; never free or modify.
 */
static const char* xsect_shape_str(XsectShape s) {
    switch (s) {
    case XsectShape::CIRCULAR:
        return "CIRCULAR";
    case XsectShape::FILLED_CIRCULAR:
        return "FILLED_CIRCULAR";
    case XsectShape::RECT_CLOSED:
        return "RECT_CLOSED";
    case XsectShape::RECT_OPEN:
        return "RECT_OPEN";
    case XsectShape::TRAPEZOIDAL:
        return "TRAPEZOIDAL";
    case XsectShape::TRIANGULAR:
        return "TRIANGULAR";
    case XsectShape::PARABOLIC:
        return "PARABOLIC";
    case XsectShape::POWER:
        return "POWER";
    case XsectShape::MODBASKETHANDLE:
        return "MODBASKETHANDLE";
    case XsectShape::EGGSHAPED:
        return "EGGSHAPED";
    case XsectShape::HORSESHOE:
        return "HORSESHOE";
    case XsectShape::GOTHIC:
        return "GOTHIC";
    case XsectShape::CATENARY:
        return "CATENARY";
    case XsectShape::SEMIELLIPTICAL:
        return "SEMIELLIPTICAL";
    case XsectShape::BASKETHANDLE:
        return "BASKETHANDLE";
    case XsectShape::SEMICIRCULAR:
        return "SEMICIRCULAR";
    case XsectShape::RECT_TRIANG:
        return "RECT_TRIANG";
    case XsectShape::RECT_ROUND:
        return "RECT_ROUND";
    case XsectShape::HORIZ_ELLIPSE:
        return "HORIZ_ELLIPSE";
    case XsectShape::VERT_ELLIPSE:
        return "VERT_ELLIPSE";
    case XsectShape::ARCH:
        return "ARCH";
    case XsectShape::IRREGULAR:
        return "IRREGULAR";
    case XsectShape::CUSTOM:
        return "CUSTOM";
    case XsectShape::FORCE_MAIN:
        return "FORCE_MAIN";
    case XsectShape::STREET_XSECT:
        return "STREET";
    case XsectShape::DUMMY:
        return "DUMMY";
    case XsectShape::POLYGON:
        return "POLYGON";
    }
    return "CIRCULAR";
}

// ============================================================================
// Safe access helpers (avoid out-of-bounds on undersized SoA arrays)
// ============================================================================

/**
 * @brief Copy an existing vector element or a caller-selected fallback.
 *
 * @param[in] v Borrowed vector, including vector<bool>.
 * @param[in] i Element index; >=size selects def.
 * @param[in] def Fallback value passed by value, returned when absent.
 * @return Independent value copy; copying T may allocate/throw.
 */
template <typename T> static T safe_get(const std::vector<T>& v, size_t i, T def = {}) {
    return i < v.size() ? v[i] : def;
}

/**
 * @brief Read a double column with a zero default for an absent row.
 *
 * @param[in] v Borrowed numeric column.
 * @param[in] i Zero-based index; >=size returns zero.
 * @return Stored value unchanged, otherwise0; no finite/unit validation.
 */
static double safe_dbl(const std::vector<double>& v, size_t i) {
    return i < v.size() ? v[i] : 0.0;
}

/**
 * @brief Read an integer column with an unresolved-index default.
 *
 * @param[in] v Borrowed integer column.
 * @param[in] i Zero-based index; >=size returns -1.
 * @return Stored integer unchanged, otherwise -1.
 */
static int safe_int(const std::vector<int>& v, size_t i) {
    return i < v.size() ? v[i] : -1;
}

// ============================================================================
// Write sections
// ============================================================================

/**
 * @brief Insert supported model/report/map options as key/value rows.
 *
 * Writes enum ordinals, YES/NO flags, OADate dates and timestep seconds; double-valued solver
 * options use17 significant digits, map extents use std::to_string precision. Report lists are
 * comma joined. Does not persist arbitrary ext_options or every subsystem option.
 * Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so this void
 * helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_options(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    auto stmt = prepare(db, "INSERT INTO options (simulation_id, key, value) VALUES (?, ?, ?)");
    const auto& opts = ctx.options;

    auto insert = [&](const std::string& key, const std::string& val) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, key);
        bind_text(stmt.get(), 3, val);
        checked_model_step(db, stmt.get());
    };
    // Double-valued options at FULL precision — std::to_string emits only 6 dp,
    // which rounds dates/steps/tolerances (e.g. START_DATE 36161.0416666… →
    // 36161.041667, a ~0.026 s shift) and breaks byte-exact .out round-trip.
    auto insert_d = [&](const std::string& key, double val) {
        char b[32];
        std::snprintf(b, sizeof(b), "%.17g", val);
        insert(key, b);
    };

    insert("FLOW_UNITS", std::to_string(static_cast<int>(opts.flow_units)));
    insert("INFILTRATION", std::to_string(static_cast<int>(opts.infiltration)));
    insert("ROUTING_MODEL", std::to_string(static_cast<int>(opts.routing_model)));
    insert("LINK_OFFSETS", std::to_string(opts.link_offsets));
    insert("FORCE_MAIN_EQN", std::to_string(opts.force_main_eqn));
    insert("ALLOW_PONDING", opts.allow_ponding ? "YES" : "NO");
    insert("IGNORE_RAINFALL", opts.ignore_rainfall ? "YES" : "NO");
    insert("IGNORE_SNOWMELT", opts.ignore_snow_melt ? "YES" : "NO");
    // Key spelling matches INP / C API / GUI (was the shorter "IGNORE_GW").
    insert("IGNORE_GROUNDWATER", opts.ignore_groundwater ? "YES" : "NO");
    insert("IGNORE_ROUTING", opts.ignore_routing ? "YES" : "NO");
    insert("IGNORE_QUALITY", opts.ignore_quality ? "YES" : "NO");
    insert("IGNORE_2D", opts.ignore_2d ? "YES" : "NO");
    insert_d("WET_STEP", opts.wet_step);
    insert_d("DRY_STEP", opts.dry_step);
    insert_d("ROUTING_STEP", opts.routing_step);
    insert_d("REPORT_STEP", opts.report_step);
    insert_d("START_DATE", opts.start_date);
    insert_d("END_DATE", opts.end_date);
    insert_d("TOTAL_DURATION_MS", opts.total_duration_ms);
    insert_d("REPORT_START", opts.report_start);
    insert("SWEEP_START", std::to_string(opts.sweep_start));
    insert("SWEEP_END", std::to_string(opts.sweep_end));
    insert("NODE_CONTINUITY", std::to_string(static_cast<int>(opts.node_continuity)));
    insert("ANDERSON_ACCEL", std::to_string(opts.anderson_accel ? 1 : 0));
    insert("SURCHARGE_METHOD", std::to_string(opts.surcharge_method));
    insert("RUNOFF_ODE_SOLVER", std::to_string(static_cast<int>(opts.runoff_ode_solver)));
    insert("UNSTEADY_FRICTION", std::to_string(opts.unsteady_friction)); // issue #156
    insert_d("UF_K3", opts.uf_k3);
    insert("FV_PRESSURE_CLOSURE", std::to_string(opts.fv.pressure_closure)); // issue #156
    // Every other finite volume option, as the tokens the [OPTIONS] parser
    // reads (the reader hands them to it). The pressure closure keeps the
    // numeric row above, which files already in use carry.
    for (const auto& [key, value] : fvOptionRows(opts))
        if (key != "FV_PRESSURE_CLOSURE")
            insert(key, value);
    insert("REPORT_SIGNED_HEADS", std::to_string(opts.report_signed_heads)); // issue #156
    insert_d("TPA_CELERITY", opts.tpa_celerity);                             // issue #156
    if (opts.surcharge_method == 2) {
        insert_d("DPS_CELERITY", opts.dps_target_celerity);
        insert_d("DPS_ALPHA", opts.dps_alpha);
        insert_d("DPS_DECAY_TIME", opts.dps_decay_time);
    }
    insert("INERTIAL_DAMPING", std::to_string(opts.inertial_damping));
    insert("NORMAL_FLOW_LIMITED", std::to_string(opts.normal_flow_ltd));
    insert("MAX_TRIALS", std::to_string(opts.max_trials));
    insert_d("HEAD_TOLERANCE", opts.head_tol);
    insert_d("VARIABLE_STEP", opts.variable_step);
    insert_d("MINIMUM_STEP", opts.min_routing_step);
    insert_d("LENGTHENING_STEP", opts.lengthening_step);
    insert_d("MIN_SLOPE", opts.min_slope);
    insert_d("MIN_SURFAREA", opts.min_surf_area);
    insert_d("SYS_FLOW_TOL", opts.sys_flow_tol);
    insert_d("LAT_FLOW_TOL", opts.lat_flow_tol);
    insert("THREADS", std::to_string(opts.num_threads));
    // Written only when set, so a model that does not use them keeps its rows and its hash.
    if (opts.record_modulated_controls)
        insert("RECORD_MODULATED_CONTROLS", "YES");
    if (opts.modulated_control_tolerance != 0.001)
        insert_d("MODULATED_CONTROL_TOLERANCE", opts.modulated_control_tolerance);
    insert_d("DRY_DAYS", opts.dry_days);
    insert("IGNORE_RDII", opts.ignore_rdii ? "YES" : "NO");

    // Report settings
    insert("RPT_DISABLED", opts.rpt_disabled ? "YES" : "NO");
    insert("RPT_INPUT", opts.rpt_input ? "YES" : "NO");
    insert("RPT_CONTINUITY", opts.rpt_continuity ? "YES" : "NO");
    insert("RPT_FLOWSTATS", opts.rpt_flowstats ? "YES" : "NO");
    insert("RPT_CONTROLS", opts.rpt_controls ? "YES" : "NO");
    insert("RPT_AVERAGES", opts.rpt_averages ? "YES" : "NO");
    insert("RPT_LINK_STEPS", opts.rpt_link_steps ? "YES" : "NO");
    insert("RPT_STATS_COUNT",
           opts.rpt_stats_count > 0 ? std::to_string(opts.rpt_stats_count) : std::string("ALL"));
    // Only what is asked for, so a model that asks for none is stored as before.
    for (const auto& [family, asked] : opts.rpt_series) {
        std::string names;
        for (const auto& n : asked)
            names += (names.empty() ? "" : ",") + n;
        insert("RPT_SERIES_" + family, names.empty() ? "ALL" : names);
    }
    if (opts.rpt_subcatchments == 0)
        insert("RPT_SUBCATCHMENTS", "NONE");
    else if (opts.rpt_subcatchments == 1)
        insert("RPT_SUBCATCHMENTS", "ALL");
    else {
        std::string names;
        for (const auto& n : opts.rpt_subcatch_names) {
            if (!names.empty())
                names += ',';
            names += n;
        }
        insert("RPT_SUBCATCHMENTS", names);
    }
    if (opts.rpt_nodes == 0)
        insert("RPT_NODES", "NONE");
    else if (opts.rpt_nodes == 1)
        insert("RPT_NODES", "ALL");
    else {
        std::string names;
        for (const auto& n : opts.rpt_node_names) {
            if (!names.empty())
                names += ',';
            names += n;
        }
        insert("RPT_NODES", names);
    }
    if (opts.rpt_links == 0)
        insert("RPT_LINKS", "NONE");
    else if (opts.rpt_links == 1)
        insert("RPT_LINKS", "ALL");
    else {
        std::string names;
        for (const auto& n : opts.rpt_link_names) {
            if (!names.empty())
                names += ',';
            names += n;
        }
        insert("RPT_LINKS", names);
    }

    if (!ctx.spatial.crs.empty())
        insert("CRS", ctx.spatial.crs);
    if (!ctx.spatial.map_units.empty())
        insert("MAP_UNITS", ctx.spatial.map_units);
    if (ctx.spatial.map_x2 != 0.0 || ctx.spatial.map_y2 != 0.0) {
        insert("MAP_X1", std::to_string(ctx.spatial.map_x1));
        insert("MAP_Y1", std::to_string(ctx.spatial.map_y1));
        insert("MAP_X2", std::to_string(ctx.spatial.map_x2));
        insert("MAP_Y2", std::to_string(ctx.spatial.map_y2));
    }
}

/**
 * @brief Insert base nodes and relational storage/outfall/divider child records.
 *
 * Base hydraulic lengths/areas remain internal ft/ft2, while storage geometry/exfil parameters
 * retain their stored authored conventions. Missing safe-access base rows default0/JUNCTION; absent
 * geometry becomes NULL. Subtype rows and name references must be aligned; fixed/table outfall
 * param is copied as stored, route target converts valid index to name. Preparation/allocation can
 * throw; SQLite bind and step status are otherwise ignored, so this void helper cannot attest that
 * every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] srs_id GeoPackage spatial-reference integer embedded in geometry headers; coordinates
 *     are not reprojected.
 */
static void write_nodes(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id,
                        int srs_id) {
    // Relational node schema: base nodes row + one per-type child row sourced
    // from the node_subtypes side-tables. Child FK -> nodes(simulation_id,
    // node_id); the base row is inserted first each iteration so the FK resolves.
    auto stmt =
        prepare(db, "INSERT INTO nodes (simulation_id, node_id, node_type, geom, "
                    "invert_elev, max_depth, init_depth, surcharge_depth, ponded_area, tag, "
                    "is_virtual, rim_depth, is_inlet, storage_area) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    auto st_stmt =
        prepare(db, "INSERT INTO storages (simulation_id, node_id, curve_name, shape, a, b, c, "
                    "p1, p2, p3, seep_rate, evap_frac, exfil_suction, exfil_ksat, exfil_imd) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    auto of_stmt = prepare(db, "INSERT INTO outfalls (simulation_id, node_id, outfall_type, param, "
                               "has_flap_gate, route_to) VALUES (?,?,?,?,?,?)");
    auto dv_stmt =
        prepare(db, "INSERT INTO dividers (simulation_id, node_id, divider_type, cutoff, cd, "
                    "max_depth, curve_name, divider_link) VALUES (?,?,?,?,?,?,?,?)");

    auto bind_name = [](sqlite3_stmt* s, int col, const std::string& v) {
        if (!v.empty())
            bind_text(s, col, v);
        else
            bind_null(s, col);
    };

    int n = ctx.node_names.size();
    for (int i = 0; i < n; ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());

        const auto& name = ctx.node_names.name_of(i);
        NodeType ntype = safe_get(ctx.nodes.type, (size_t)i, NodeType::JUNCTION);

        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, name);
        bind_text(stmt.get(), 3, node_type_str(ntype));

        // Geometry
        if (i < (int)ctx.spatial.node_x.size() && i < (int)ctx.spatial.node_y.size()) {
            auto geom = encode_point(ctx.spatial.node_x[i], ctx.spatial.node_y[i], srs_id);
            bind_blob(stmt.get(), 4, geom.data(), static_cast<int>(geom.size()));
        } else {
            bind_null(stmt.get(), 4);
        }

        bind_double(stmt.get(), 5, safe_dbl(ctx.nodes.invert_elev, i));
        // The depth the model states, not the crown the open raised it to.
        const auto ui = static_cast<std::size_t>(i);
        const bool raised = ui < ctx.nodes.full_depth_authored.size() &&
                            !std::isnan(ctx.nodes.full_depth_authored[ui]);
        bind_double(stmt.get(), 6,
                    raised ? ctx.nodes.full_depth_authored[ui] : safe_dbl(ctx.nodes.full_depth, i));
        bind_double(stmt.get(), 7, safe_dbl(ctx.nodes.init_depth, i));
        bind_double(stmt.get(), 8, safe_dbl(ctx.nodes.sur_depth, i));
        double ponded_area = safe_dbl(ctx.nodes.ponded_area, i);
        if (const auto* kept = ctx.twod_io.authored; kept && ui < kept->ponded_area.size())
            ponded_area = kept->ponded_area[ui].of(ponded_area);
        bind_double(stmt.get(), 9, ponded_area);
        bind_double(stmt.get(), 14, safe_dbl(ctx.nodes.storage_area, i));

        const auto utag = static_cast<std::size_t>(i);
        if (utag < ctx.nodes.tags.size() && !ctx.nodes.tags[utag].empty())
            bind_text(stmt.get(), 10, ctx.nodes.tags[utag]);
        else
            bind_null(stmt.get(), 10);

        // Virtual-junction flag + its rendering-only rim depth. node_type says
        // JUNCTION for both kinds, so without these two the round-trip loses
        // the virtual junction entirely.
        bind_int(stmt.get(), 11,
                 (utag < ctx.nodes.is_virtual.size() && ctx.nodes.is_virtual[utag]) ? 1 : 0);
        bind_double(stmt.get(), 12, safe_dbl(ctx.nodes.rim_depth, i));
        bind_int(stmt.get(), 13,
                 (utag < ctx.nodes.is_inlet.size() && ctx.nodes.is_inlet[utag]) ? 1 : 0);

        checked_model_step(db, stmt.get());

        // --- per-subtype child row ---
        if (ntype == NodeType::STORAGE) {
            const int r = ctx.node_subtypes.storage_row(i);
            const auto& S = ctx.node_subtypes.storages;
            const auto ur = static_cast<size_t>(r);
            sqlite3_reset(st_stmt.get());
            sqlite3_clear_bindings(st_stmt.get());
            bind_text(st_stmt.get(), 1, sim_id);
            bind_text(st_stmt.get(), 2, name);
            bind_name(st_stmt.get(), 3, r >= 0 ? S.curve_name[ur] : std::string{});
            bind_text(st_stmt.get(), 4,
                      storage_shape_keyword(r >= 0 ? S.shape[ur] : StorageShape::FUNCTIONAL));
            bind_double(st_stmt.get(), 5, r >= 0 ? S.a[ur] : 0.0);
            bind_double(st_stmt.get(), 6, r >= 0 ? S.b[ur] : 0.0);
            bind_double(st_stmt.get(), 7, r >= 0 ? S.c[ur] : 0.0);
            bind_double(st_stmt.get(), 8, r >= 0 ? S.p1[ur] : 0.0);
            bind_double(st_stmt.get(), 9, r >= 0 ? S.p2[ur] : 0.0);
            bind_double(st_stmt.get(), 10, r >= 0 ? S.p3[ur] : 0.0);
            bind_double(st_stmt.get(), 11, r >= 0 ? S.seep_rate[ur] : 0.0);
            bind_double(st_stmt.get(), 12, r >= 0 ? S.evap_frac[ur] : 0.0);
            bind_double(st_stmt.get(), 13, r >= 0 ? S.exfil_suction[ur] : 0.0);
            bind_double(st_stmt.get(), 14, r >= 0 ? S.exfil_ksat[ur] : 0.0);
            bind_double(st_stmt.get(), 15, r >= 0 ? S.exfil_imd[ur] : 0.0);
            checked_model_step(db, st_stmt.get());
        } else if (ntype == NodeType::OUTFALL) {
            const int r = ctx.node_subtypes.outfall_row(i);
            const auto& O = ctx.node_subtypes.outfalls;
            const auto ur = static_cast<size_t>(r);
            sqlite3_reset(of_stmt.get());
            sqlite3_clear_bindings(of_stmt.get());
            bind_text(of_stmt.get(), 1, sim_id);
            bind_text(of_stmt.get(), 2, name);
            bind_text(of_stmt.get(), 3,
                      outfall_type_str(r >= 0 ? O.bc_type[ur] : OutfallType::FREE));
            // A stage table is a position in the model's list, which another list order moves:
            // its name is kept instead (write_model_supplement).
            const bool table = r >= 0 && (O.bc_type[ur] == OutfallType::TIDAL ||
                                          O.bc_type[ur] == OutfallType::TIMESERIES);
            bind_double(of_stmt.get(), 4, table ? -1.0 : r >= 0 ? O.param[ur] : 0.0);
            bind_int(of_stmt.get(), 5, (r >= 0 && O.has_flap_gate[ur]) ? 1 : 0);
            const int rt = (r >= 0) ? O.route_to[ur] : -1; // subcatch index -> name
            bind_name(of_stmt.get(), 6,
                      (rt >= 0 && rt < ctx.subcatch_names.size()) ? ctx.subcatch_names.name_of(rt)
                                                                  : std::string{});
            checked_model_step(db, of_stmt.get());
        } else if (ntype == NodeType::DIVIDER) {
            const int r = ctx.node_subtypes.divider_row(i);
            const auto& D = ctx.node_subtypes.dividers;
            const auto ur = static_cast<size_t>(r);
            sqlite3_reset(dv_stmt.get());
            sqlite3_clear_bindings(dv_stmt.get());
            bind_text(dv_stmt.get(), 1, sim_id);
            bind_text(dv_stmt.get(), 2, name);
            bind_text(dv_stmt.get(), 3,
                      divider_type_str(r >= 0 ? D.method[ur] : DividerType::CUTOFF));
            bind_double(dv_stmt.get(), 4, r >= 0 ? D.cutoff[ur] : 0.0);
            bind_double(dv_stmt.get(), 5, r >= 0 ? D.cd[ur] : 0.0);
            bind_double(dv_stmt.get(), 6, r >= 0 ? D.max_depth[ur] : 0.0);
            bind_name(dv_stmt.get(), 7, r >= 0 ? D.curve_name[ur] : std::string{});
            bind_name(dv_stmt.get(), 8, r >= 0 ? D.link_name[ur] : std::string{});
            checked_model_step(db, dv_stmt.get());
        }
    }
}

/**
 * @brief Insert base links, spatial lines and one relational subtype child row.
 *
 * Hydraulic lengths/offsets/flows persist native ft/cfs; raw xsect_geom1..4 remain authored display
 * values. FILLED_CIRCULAR offsets have sediment depth subtracted before persistence. Lines
 * concatenate from-node, intermediate vertices and to-node in stored orientation; paired X/Y
 * vectors must align. Retains direction, named section/curve and tags; subtype-specific fields are
 * not display-converted here. Preparation/allocation can throw; SQLite bind and step status are
 * otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] srs_id GeoPackage spatial-reference integer embedded in geometry headers; coordinates
 *     are not reprojected.
 */
/**
 * @brief Insert each storage node's footprint as a MULTIPOLYGON row.
 *
 * A footprint needs three vertices to mark an area: the one-vertex row the EPA SWMM 5.2.4 GUI
 * writes for a storage drawn without one is not a polygon, and is left out.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns the
 *     transaction and prior-row cleanup.
 * @param[in] ctx Borrowed coherent model.
 * @param[in] sim_id Owning simulation key copied into inserted rows.
 * @param[in] srs_id GeoPackage spatial-reference integer embedded in geometry headers.
 */
static void write_storage_polygons(sqlite3* db, const SimulationContext& ctx,
                                   const std::string& sim_id, int srs_id) {
    auto stmt =
        prepare(db, "INSERT INTO storage_polygons (simulation_id, node_id, geom) VALUES (?,?,?)");
    const auto& sx = ctx.spatial.storage_polygon_x;
    const auto& sy = ctx.spatial.storage_polygon_y;
    for (int i = 0; i < ctx.n_nodes(); ++i) {
        const auto u = static_cast<std::size_t>(i);
        if (u >= sx.size() || sx[u].size() < 3 || ctx.nodes.type[u] != NodeType::STORAGE)
            continue;
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.node_names.name_of(i));
        auto geom = encode_multipolygon(sx[u], sy[u], srs_id);
        bind_blob(stmt.get(), 3, geom.data(), static_cast<int>(geom.size()));
        checked_model_step(db, stmt.get());
    }
}

static void write_links(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id,
                        int srs_id) {
    // write_model persists canonical context values without display conversion;
    // fields are written here as-is, except pump startup/shutoff depths: the
    // engine converts those from authored units to internal feet when it
    // resolves the model, after any reader, so they are stored as authored, as
    // the .inp writer emits them. Stored as feet they grew ×3.28 per save/open
    // cycle of an SI model (model_supplement version 1).
    // Phase 7: slim base row + one 1:1 child row per link type.
    auto stmt =
        prepare(db, "INSERT INTO links (simulation_id, link_id, link_type, geom, "
                    "from_node, to_node, offset1, offset2, q0, q_limit, direction, "
                    "xsect_shape, xsect_geom1, xsect_geom2, xsect_geom3, xsect_geom4, xsect_curve, "
                    "has_flap_gate, tag) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    auto st_conduit =
        prepare(db, "INSERT INTO conduits (simulation_id, link_id, roughness, length, "
                    "xsect_barrels, xsect_culvert, loss_inlet, loss_outlet, loss_avg, seep_rate) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?)");
    auto st_pump = prepare(db, "INSERT INTO pumps (simulation_id, link_id, pump_curve, init_state, "
                               "startup_depth, shutoff_depth) VALUES (?,?,?,?,?,?)");
    auto st_orifice = prepare(
        db, "INSERT INTO orifices (simulation_id, link_id, orientation, discharge_coeff, orate) "
            "VALUES (?,?,?,?,?)");
    auto st_weir =
        prepare(db, "INSERT INTO weirs (simulation_id, link_id, weir_type, discharge_coeff, "
                    "crest_height, end_contractions) VALUES (?,?,?,?,?,?)");
    auto st_outlet =
        prepare(db, "INSERT INTO outlets (simulation_id, link_id, rating_type, rating_curve, "
                    "q_coeff, q_expon, crest_height) VALUES (?,?,?,?,?,?,?)");

    int n = ctx.link_names.size();
    for (int i = 0; i < n; ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());

        const auto& name = ctx.link_names.name_of(i);
        LinkType ltype = safe_get(ctx.links.type, (size_t)i, LinkType::CONDUIT);

        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, name);
        bind_text(stmt.get(), 3, link_type_str(ltype));

        // Geometry: build linestring from node1 -> vertices -> node2
        int n1 = safe_int(ctx.links.node1, i);
        int n2 = safe_int(ctx.links.node2, i);
        std::string from_name =
            (n1 >= 0 && n1 < ctx.node_names.size()) ? ctx.node_names.name_of(n1) : "";
        std::string to_name =
            (n2 >= 0 && n2 < ctx.node_names.size()) ? ctx.node_names.name_of(n2) : "";

        std::vector<double> xs, ys;
        if (n1 >= 0 && n1 < (int)ctx.spatial.node_x.size()) {
            xs.push_back(ctx.spatial.node_x[n1]);
            ys.push_back(ctx.spatial.node_y[n1]);
        }
        if (i < (int)ctx.spatial.link_vertices_x.size()) {
            const auto& vx = ctx.spatial.link_vertices_x[i];
            const auto& vy = ctx.spatial.link_vertices_y[i];
            for (size_t v = 0; v < vx.size(); ++v) {
                xs.push_back(vx[v]);
                ys.push_back(vy[v]);
            }
        }
        if (n2 >= 0 && n2 < (int)ctx.spatial.node_x.size()) {
            xs.push_back(ctx.spatial.node_x[n2]);
            ys.push_back(ctx.spatial.node_y[n2]);
        }

        if (xs.size() >= 2) {
            auto geom = encode_linestring(xs, ys, srs_id);
            bind_blob(stmt.get(), 4, geom.data(), static_cast<int>(geom.size()));
        } else {
            bind_null(stmt.get(), 4);
        }

        bind_text(stmt.get(), 5, from_name);
        bind_text(stmt.get(), 6, to_name);
        // Persist the AUTHORED offsets: resolve_cross_references raises both
        // offsets of a FILLED_CIRCULAR conduit by the sediment depth yBot
        // (legacy link.c:1072-1077); undo it here (internal ft, as written).
        double off1 = safe_dbl(ctx.links.offset1, i);
        double off2 = safe_dbl(ctx.links.offset2, i);
        if (ctx.links.type[i] == LinkType::CONDUIT &&
            ctx.links.xsect_shape[i] == XsectShape::FILLED_CIRCULAR) {
            off1 -= safe_dbl(ctx.links.xsect_y_bot, i);
            off2 -= safe_dbl(ctx.links.xsect_y_bot, i);
        }
        bind_double(stmt.get(), 7, off1);
        bind_double(stmt.get(), 8, off2);

        bind_double(stmt.get(), 9, safe_dbl(ctx.links.q0, i));
        bind_double(stmt.get(), 10, safe_dbl(ctx.links.q_limit, i));
        // Flow direction (+1/-1). Adverse-slope DW conduits are stored already
        // reversed (positive slope), so direction can't be re-derived on read.
        bind_int(stmt.get(), 11, safe_get(ctx.links.direction, (size_t)i, 1));

        // Cross-section (shared by conduit/orifice/weir) — persist the RAW
        // [XSECTIONS] geom1-4 (display units, preserved by the parser), NOT the
        // derived y_full/w_max/a_full/y_bot, which init re-derives identically.
        bind_text(
            stmt.get(), 12,
            xsect_shape_str(safe_get(ctx.links.xsect_shape, (size_t)i, XsectShape::CIRCULAR)));
        bind_double(stmt.get(), 13, safe_dbl(ctx.links.xsect_geom1, i));
        bind_double(stmt.get(), 14, safe_dbl(ctx.links.xsect_geom2, i));
        bind_double(stmt.get(), 15, safe_dbl(ctx.links.xsect_geom3, i));
        bind_double(stmt.get(), 16, safe_dbl(ctx.links.xsect_geom4, i));
        // xsect named reference (col 17): IRREGULAR/STREET/CUSTOM/POLYGON reference
        // a transect/street/shape-curve/XPOLYGON curve by NAME, kept in pump_curve_name.
        {
            const XsectShape wshp =
                safe_get(ctx.links.xsect_shape, (size_t)i, XsectShape::CIRCULAR);
            std::string xname;
            if ((wshp == XsectShape::IRREGULAR || wshp == XsectShape::STREET_XSECT ||
                 wshp == XsectShape::CUSTOM || wshp == XsectShape::POLYGON) &&
                i < (int)ctx.links.pump_curve_name.size())
                xname = ctx.links.pump_curve_name[i];
            if (!xname.empty())
                bind_text(stmt.get(), 17, xname);
            else
                bind_null(stmt.get(), 17);
        }
        bind_int(stmt.get(), 18, safe_get(ctx.links.has_flap_gate, (size_t)i, uint8_t{0}) ? 1 : 0);
        const auto utag = static_cast<std::size_t>(i);
        if (utag < ctx.links.tags.size() && !ctx.links.tags[utag].empty())
            bind_text(stmt.get(), 19, ctx.links.tags[utag]);
        else
            bind_null(stmt.get(), 19);
        checked_model_step(db, stmt.get());

        // ---- per-type child row, sourced from the relational side-tables ----
        const int cr = ctx.link_subtypes.conduit_row(i);
        const int pr = ctx.link_subtypes.pump_row(i);
        const int orr = ctx.link_subtypes.orifice_row(i);
        const int wr = ctx.link_subtypes.weir_row(i);
        const int olr = ctx.link_subtypes.outlet_row(i);
        if (cr >= 0) {
            const auto& CD = ctx.link_subtypes.conduits;
            const auto u = (size_t)cr;
            sqlite3_reset(st_conduit.get());
            sqlite3_clear_bindings(st_conduit.get());
            bind_text(st_conduit.get(), 1, sim_id);
            bind_text(st_conduit.get(), 2, name);
            bind_double(st_conduit.get(), 3, CD.roughness[u]);
            bind_double(st_conduit.get(), 4, CD.length[u]);
            bind_int(st_conduit.get(), 5, CD.barrels[u]);
            bind_int(st_conduit.get(), 6, CD.culvert_code[u]);
            bind_double(st_conduit.get(), 7, CD.loss_inlet[u]);
            bind_double(st_conduit.get(), 8, CD.loss_outlet[u]);
            bind_double(st_conduit.get(), 9, CD.loss_avg[u]);
            bind_double(st_conduit.get(), 10, CD.seep_rate[u]);
            checked_model_step(db, st_conduit.get());
        } else if (pr >= 0) {
            const auto& PD = ctx.link_subtypes.pumps;
            const auto u = (size_t)pr;
            sqlite3_reset(st_pump.get());
            sqlite3_clear_bindings(st_pump.get());
            bind_text(st_pump.get(), 1, sim_id);
            bind_text(st_pump.get(), 2, name);
            std::string pcname =
                i < (int)ctx.links.pump_curve_name.size() ? ctx.links.pump_curve_name[i] : "";
            if (!pcname.empty())
                bind_text(st_pump.get(), 3, pcname);
            else
                bind_null(st_pump.get(), 3);
            bind_double(st_pump.get(), 4, PD.init_state[u] ? 1.0 : 0.0);
            const double len = ucf::Ucf[ucf::LENGTH][static_cast<std::size_t>(
                ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units)))];
            bind_double(st_pump.get(), 5,
                        PD.startup[u] > 0.0 ? PD.startup[u] * len : PD.startup[u]);
            bind_double(st_pump.get(), 6,
                        PD.shutoff[u] > 0.0 ? PD.shutoff[u] * len : PD.shutoff[u]);
            checked_model_step(db, st_pump.get());
        } else if (orr >= 0) {
            const auto& ORF = ctx.link_subtypes.orifices;
            const auto u = (size_t)orr;
            sqlite3_reset(st_orifice.get());
            sqlite3_clear_bindings(st_orifice.get());
            bind_text(st_orifice.get(), 1, sim_id);
            bind_text(st_orifice.get(), 2, name);
            bind_text(st_orifice.get(), 3, orifice_orientation_str(ORF.orifice_type[u]));
            bind_double(st_orifice.get(), 4, ORF.cd[u]);
            bind_double(st_orifice.get(), 5, ORF.orate[u]);
            checked_model_step(db, st_orifice.get());
        } else if (wr >= 0) {
            const auto& WD = ctx.link_subtypes.weirs;
            const auto u = (size_t)wr;
            sqlite3_reset(st_weir.get());
            sqlite3_clear_bindings(st_weir.get());
            bind_text(st_weir.get(), 1, sim_id);
            bind_text(st_weir.get(), 2, name);
            bind_text(st_weir.get(), 3, weir_type_str(WD.weir_type[u]));
            bind_double(st_weir.get(), 4, WD.cd[u]);
            bind_double(st_weir.get(), 5, WD.crest_height[u]);
            bind_int(st_weir.get(), 6, static_cast<int>(WD.end_contractions[u] + 0.5));
            checked_model_step(db, st_weir.get());
        } else if (olr >= 0) {
            const auto& OUT = ctx.link_subtypes.outlets;
            const auto u = (size_t)olr;
            sqlite3_reset(st_outlet.get());
            sqlite3_clear_bindings(st_outlet.get());
            bind_text(st_outlet.get(), 1, sim_id);
            bind_text(st_outlet.get(), 2, name);
            bind_text(st_outlet.get(), 3, outlet_rating_str(OUT.outlet_type[u]));
            // TABULAR rating curve NAME is kept in pump_curve_name (base).
            std::string rname = (static_cast<int>(OUT.outlet_type[u] + 0.5) >= 2 &&
                                 i < (int)ctx.links.pump_curve_name.size())
                                    ? ctx.links.pump_curve_name[i]
                                    : "";
            if (!rname.empty())
                bind_text(st_outlet.get(), 4, rname);
            else
                bind_null(st_outlet.get(), 4);
            bind_double(st_outlet.get(), 5, OUT.coeff[u]);
            bind_double(st_outlet.get(), 6, OUT.expon[u]);
            bind_double(st_outlet.get(), 7, OUT.crest_height[u]);
            checked_model_step(db, st_outlet.get());
        }
    }
}

/**
 * @brief Insert subcatchment geometry, drainage references and raw parameter columns.
 *
 * Polygon X/Y rings must align. Stored area/infiltration/depression parameters retain authoring
 * units, resolved width is feet and slopes/imperviousness/routing values are stored fractions.
 * Invalid outlet/gage indices bind NULL; optional tags/geometry bind NULL. Does not resolve pending
 * outlet names or validate polygon topology. Preparation/allocation can throw; SQLite bind and step
 * status are otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] srs_id GeoPackage spatial-reference integer embedded in geometry headers; coordinates
 *     are not reprojected.
 */
static void write_subcatchments(sqlite3* db, const SimulationContext& ctx,
                                const std::string& sim_id, int srs_id) {
    auto stmt = prepare(db, "INSERT INTO subcatchments (simulation_id, subcatch_id, geom, "
                            "outlet_node, outlet_subcatch, rain_gage, "
                            "area, width, slope, curb_length, frac_imperv, "
                            "n_imperv, n_perv, ds_imperv, ds_perv, pct_zero_imperv, "
                            "subarea_routing, pct_routed, "
                            "infil_model, infil_p1, infil_p2, infil_p3, infil_p4, infil_p5, tag, "
                            "rain_scale_factor, snow_scale_factor) "
                            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");

    int n = ctx.subcatch_names.size();
    for (int i = 0; i < n; ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());

        const auto& name = ctx.subcatch_names.name_of(i);
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, name);

        // Geometry
        if (i < (int)ctx.spatial.subcatch_polygon_x.size() &&
            !ctx.spatial.subcatch_polygon_x[i].empty()) {
            auto geom = encode_multipolygon(ctx.spatial.subcatch_polygon_x[i],
                                            ctx.spatial.subcatch_polygon_y[i], srs_id);
            bind_blob(stmt.get(), 3, geom.data(), static_cast<int>(geom.size()));
        } else {
            bind_null(stmt.get(), 3);
        }

        // Outlet
        int out_node = safe_int(ctx.subcatches.outlet_node, i);
        int out_sub = safe_int(ctx.subcatches.outlet_subcatch, i);
        const auto ui = static_cast<std::size_t>(i);
        if (out_node >= 0 && out_node < ctx.node_names.size())
            bind_text(stmt.get(), 4, ctx.node_names.name_of(out_node));
        else if (out_sub < 0 && ui < ctx.subcatches.outlet_name.size() &&
                 ctx.subcatches.outlet_name[ui] == "*")
            bind_text(stmt.get(), 4, "*"); // runoff to 2D cells, [2D_SUBCATCHMENT_CELL_MAP]
        else
            bind_null(stmt.get(), 4);
        if (out_sub >= 0 && out_sub < ctx.subcatch_names.size())
            bind_text(stmt.get(), 5, ctx.subcatch_names.name_of(out_sub));
        else
            bind_null(stmt.get(), 5);

        // Rain gage
        // An undefined gage keeps its name, as the .inp writer keeps it.
        int gage_idx = safe_int(ctx.subcatches.gage, i);
        if (gage_idx >= 0 && gage_idx < ctx.gage_names.size())
            bind_text(stmt.get(), 6, ctx.gage_names.name_of(gage_idx));
        else if (ui < ctx.subcatches.gage_name.size() && !ctx.subcatches.gage_name[ui].empty())
            bind_text(stmt.get(), 6, ctx.subcatches.gage_name[ui]);
        else
            bind_null(stmt.get(), 6);

        bind_double(stmt.get(), 7, safe_dbl(ctx.subcatches.area, i));
        bind_double(stmt.get(), 8, safe_dbl(ctx.subcatches.width, i));
        bind_double(stmt.get(), 9, safe_dbl(ctx.subcatches.slope, i));
        bind_double(stmt.get(), 10, safe_dbl(ctx.subcatches.curb_length, i));
        bind_double(stmt.get(), 11, safe_dbl(ctx.subcatches.frac_imperv, i));
        bind_double(stmt.get(), 12, safe_dbl(ctx.subcatches.n_imperv, i));
        bind_double(stmt.get(), 13, safe_dbl(ctx.subcatches.n_perv, i));
        bind_double(stmt.get(), 14, safe_dbl(ctx.subcatches.ds_imperv, i));
        bind_double(stmt.get(), 15, safe_dbl(ctx.subcatches.ds_perv, i));
        bind_double(stmt.get(), 16, safe_dbl(ctx.subcatches.frac_imperv_no_store, i));
        bind_int(stmt.get(), 17, safe_get(ctx.subcatches.subarea_routing, (size_t)i, 0));
        bind_double(stmt.get(), 18, safe_dbl(ctx.subcatches.pct_routed, i));
        bind_int(stmt.get(), 19, safe_get(ctx.subcatches.infil_model, (size_t)i, 0));
        bind_double(stmt.get(), 20, safe_dbl(ctx.subcatches.infil_p1, i));
        bind_double(stmt.get(), 21, safe_dbl(ctx.subcatches.infil_p2, i));
        bind_double(stmt.get(), 22, safe_dbl(ctx.subcatches.infil_p3, i));
        bind_double(stmt.get(), 23, safe_dbl(ctx.subcatches.infil_p4, i));
        bind_double(stmt.get(), 24, safe_dbl(ctx.subcatches.infil_p5, i));

        const auto utag = static_cast<std::size_t>(i);
        if (utag < ctx.subcatches.tags.size() && !ctx.subcatches.tags[utag].empty())
            bind_text(stmt.get(), 25, ctx.subcatches.tags[utag]);
        else
            bind_null(stmt.get(), 25);

        // Precipitation scale factors (default 1.0 in the SoA).
        bind_double(stmt.get(), 26, safe_dbl(ctx.subcatches.rain_scale_factor, i));
        bind_double(stmt.get(), 27, safe_dbl(ctx.subcatches.snow_scale_factor, i));

        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert rain-gage point features and recording/source metadata.
 *
 * Persists interval seconds, raw snow factor and source ordinal; source_name uses a valid table
 * index or NULL. Coordinates stay map units and paired gage X/Y must align. External
 * content/path/filter extensions are written by other model-save stages. Preparation/allocation can
 * throw; SQLite bind and step status are otherwise ignored, so this void helper cannot attest that
 * every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] srs_id GeoPackage spatial-reference integer embedded in geometry headers; coordinates
 *     are not reprojected.
 */
static void write_rain_gages(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id,
                             int srs_id) {
    auto stmt = prepare(db, "INSERT INTO rain_gages (simulation_id, gage_id, geom, "
                            "rain_type, rain_interval, snow_catch, data_source, source_name, "
                            "station_id, rain_units) "
                            "VALUES (?,?,?,?,?,?,?,?,?,?)");

    int n = ctx.gage_names.size();
    for (int i = 0; i < n; ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());

        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.gage_names.name_of(i));

        if (i < (int)ctx.spatial.gage_x.size()) {
            auto geom = encode_point(ctx.spatial.gage_x[i], ctx.spatial.gage_y[i], srs_id);
            bind_blob(stmt.get(), 3, geom.data(), static_cast<int>(geom.size()));
        } else {
            bind_null(stmt.get(), 3);
        }

        bind_int(stmt.get(), 4, safe_get(ctx.gages.rain_type, (size_t)i, 0));
        bind_int(stmt.get(), 5, safe_get(ctx.gages.interval_sec, (size_t)i, 3600));
        bind_double(stmt.get(), 6, safe_dbl(ctx.gages.snow_factor, i));
        bind_int(stmt.get(), 7,
                 static_cast<int>(safe_get(ctx.gages.source, (size_t)i, RainSource::TIMESERIES)));

        // An undefined series keeps its name, as the .inp writer keeps it.
        const auto u = static_cast<std::size_t>(i);
        int ts = safe_int(ctx.gages.ts_index, i);
        if (ts >= 0 && ts < ctx.n_tables())
            bind_text(stmt.get(), 8, ctx.tables[ts].id);
        else if (u < ctx.gages.ts_name.size() && !ctx.gages.ts_name[u].empty())
            bind_text(stmt.get(), 8, ctx.gages.ts_name[u]);
        else
            bind_null(stmt.get(), 8);

        // A rain file's station and units; empty station reads every row.
        if (u < ctx.gages.station_id.size() && !ctx.gages.station_id[u].empty())
            bind_text(stmt.get(), 9, ctx.gages.station_id[u]);
        else
            bind_null(stmt.get(), 9);
        bind_text(stmt.get(), 10, safe_get(ctx.gages.rain_units, u, 0) == 1 ? "MM" : "IN");

        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert link endpoint and subcatchment routing name relationships.
 *
 * Missing link endpoints use empty strings and node_links.direction is currently always1,
 * independent of stored links.direction. Subcatch routing prefers valid node, then catchment,
 * otherwise empty NODE target. No graph validation, geometry modification or model-reference
 * repair. Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so
 * this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_topology(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    // node_links
    auto stmt = prepare(
        db,
        "INSERT INTO node_links (simulation_id, link_id, from_node, to_node, link_type, direction) "
        "VALUES (?,?,?,?,?,?)");

    int n_links = ctx.link_names.size();
    for (int i = 0; i < n_links; ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());

        int n1 = safe_int(ctx.links.node1, i);
        int n2 = safe_int(ctx.links.node2, i);
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.link_names.name_of(i));
        bind_text(stmt.get(), 3,
                  (n1 >= 0 && n1 < ctx.node_names.size()) ? ctx.node_names.name_of(n1) : "");
        bind_text(stmt.get(), 4,
                  (n2 >= 0 && n2 < ctx.node_names.size()) ? ctx.node_names.name_of(n2) : "");
        bind_text(stmt.get(), 5,
                  link_type_str(safe_get(ctx.links.type, (size_t)i, LinkType::CONDUIT)));
        bind_int(stmt.get(), 6, 1);
        checked_model_step(db, stmt.get());
    }

    // subcatch_routing
    auto stmt2 = prepare(
        db,
        "INSERT INTO subcatch_routing (simulation_id, subcatch_id, outlet_type, outlet_node, outlet_subcatch) "
        "VALUES (?,?,?,?,?)");

    int n_sub = ctx.subcatch_names.size();
    for (int i = 0; i < n_sub; ++i) {
        sqlite3_reset(stmt2.get());
        sqlite3_clear_bindings(stmt2.get());

        int out_node = safe_int(ctx.subcatches.outlet_node, i);
        int out_sub = safe_int(ctx.subcatches.outlet_subcatch, i);

        bind_text(stmt2.get(), 1, sim_id);
        bind_text(stmt2.get(), 2, ctx.subcatch_names.name_of(i));

        if (out_node >= 0 && out_node < ctx.node_names.size()) {
            bind_text(stmt2.get(), 3, "NODE");
            bind_text(stmt2.get(), 4, ctx.node_names.name_of(out_node));
            bind_null(stmt2.get(), 5);
        } else if (out_sub >= 0 && out_sub < ctx.subcatch_names.size()) {
            bind_text(stmt2.get(), 3, "SUBCATCHMENT");
            bind_null(stmt2.get(), 4);
            bind_text(stmt2.get(), 5, ctx.subcatch_names.name_of(out_sub));
        } else {
            bind_text(stmt2.get(), 3, "NODE");
            bind_text(stmt2.get(), 4, "");
            bind_null(stmt2.get(), 5);
        }
        checked_model_step(db, stmt2.get());
    }
}

/**
 * @brief Insert non-timeseries table samples with ordinal and numeric type text.
 *
 * Requires every x row to have matching y; writes values in each curve's retained units without
 * interpolation or validation. Empty curves produce no rows, so no standalone empty definition is
 * inserted. Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so
 * this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_curves(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    auto stmt = prepare(
        db, "INSERT INTO curves (simulation_id, curve_id, curve_type, x_value, y_value, ordinal, "
            "bulge) VALUES (?,?,?,?,?,?,?)");

    int n = ctx.n_tables();
    for (int i = 0; i < n; ++i) {
        const auto& tbl = ctx.tables[i];
        if (tbl.type == TableType::TIMESERIES)
            continue;

        const auto& name = tbl.id;
        std::string ctype = std::to_string(static_cast<int>(tbl.type));

        for (int j = 0; j < (int)tbl.x.size(); ++j) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, name);
            bind_text(stmt.get(), 3, ctype);
            bind_double(stmt.get(), 4, tbl.x[j]);
            bind_double(stmt.get(), 5, tbl.y[j]);
            bind_int(stmt.get(), 6, j);
            // Only an XPOLYGON curve carries bulges; a short vector means
            // straight segments, as the [CURVES] reader fills it.
            bind_double(stmt.get(), 7,
                        static_cast<std::size_t>(j) < tbl.bulge.size() ? tbl.bulge[j] : 0.0);
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert time-series samples with raw numeric timestamp text and row ordinal.
 *
 * Requires aligned x/y vectors. Timestamp is full-precision stored OADate with no subtraction or
 * date formatting; values retain constituent units. Empty series produce no rows; file
 * provenance/content is handled separately. Preparation/allocation can throw; SQLite bind and step
 * status are otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_timeseries(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    auto stmt = prepare(
        db, "INSERT INTO input_timeseries (simulation_id, series_id, timestamp, value, ordinal, "
            "is_relative, rel_anchor) VALUES (?,?,?,?,?,?,?)");

    int n = ctx.n_tables();
    for (int i = 0; i < n; ++i) {
        const auto& tbl = ctx.tables[i];
        if (tbl.type != TableType::TIMESERIES)
            continue;

        // A FILE-backed series is embedded from its file by
        // writeTimeseriesSlots(); writing cached rows here as well stored the
        // series twice, in two timestamp encodings.
        if (!tbl.file_path.empty())
            continue;

        const auto& name = tbl.id;

        for (int j = 0; j < (int)tbl.x.size(); ++j) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, name);
            bind_text(stmt.get(), 3, format_ts_timestamp(tbl.x[j], ctx.options.start_date));
            bind_double(stmt.get(), 4, tbl.y[j]);
            bind_int(stmt.get(), 5, j);
            // Leading rows authored as elapsed time keep that form on reload.
            bind_int(stmt.get(), 6, j < tbl.n_relative ? 1 : 0);
            bind_double(stmt.get(), 7, tbl.rel_anchor);
            checked_model_step(db, stmt.get());
        }
    }
}

// ============================================================================
// Climate write functions
// ============================================================================

/**
 * @brief Encode a borrowed numeric span as comma-separated text.
 *
 * No unit conversion, escaping or round-trip precision guarantee; allocation may throw.
 *
 * @param[in] arr Readable n-double array; NULL permitted only when n<=0.
 * @param[in] n Number of entries; <=0 yields empty text.
 * @return Owned comma-separated std::to_string values (normally six fractional decimals).
 */
static std::string join_doubles(const double* arr, int n) {
    // %.17g round-trips every double; std::to_string kept six decimals (1.23456789e-05 -> 0.000012).
    std::string out;
    char buf[32];
    for (int i = 0; i < n; ++i) {
        if (i > 0)
            out += ',';
        std::snprintf(buf, sizeof buf, "%.17g", arr[i]);
        out += buf;
    }
    return out;
}

/**
 * @brief Insert evaporation source metadata and twelve monthly/pan values.
 *
 * Unknown source ordinal defaults CONSTANT. Values retain project evaporation units and names
 * remain unresolved authoring references; comma-array formatting keeps full double precision. No
 * climate-file loading or rate computation. Preparation/allocation can throw; SQLite bind and step
 * status are otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_evaporation(sqlite3* db, const SimulationContext& ctx,
                              const std::string& sim_id) {
    auto stmt = prepare(db, "INSERT INTO evaporation (simulation_id, evap_type, evap_values, "
                            "ts_name, pan_coeff, recovery_pat, dry_only) VALUES (?,?,?,?,?,?,?)");

    static const char* evap_names[] = {"CONSTANT", "MONTHLY", "TIMESERIES", "TEMPERATURE", "FILE"};
    const auto& opts = ctx.options;
    int et = opts.evap_type;
    if (et < 0 || et > 4)
        et = 0;

    bind_text(stmt.get(), 1, sim_id);
    bind_text(stmt.get(), 2, evap_names[et]);
    bind_text(stmt.get(), 3, join_doubles(opts.evap_values, 12));

    if (!opts.evap_ts_name.empty())
        bind_text(stmt.get(), 4, opts.evap_ts_name);
    else
        bind_null(stmt.get(), 4);

    bind_text(stmt.get(), 5, join_doubles(opts.pan_coeff, 12));

    if (!opts.evap_recovery_pat.empty())
        bind_text(stmt.get(), 6, opts.evap_recovery_pat);
    else
        bind_null(stmt.get(), 6);

    bind_int(stmt.get(), 7, opts.evap_dry_only ? 1 : 0);
    checked_model_step(db, stmt.get());
}

/**
 * @brief Insert temperature/wind/snow climate settings and depletion curves.
 *
 * Copies authored temperature/elevation conventions, OADate start filter, DTLong minutes and unit
 * flag. Monthly wind/ADC arrays use comma text with std::to_string precision. Does not serialize
 * every heat/humidity/UEB setting here; other canonical-section stages carry additional
 * configuration. Preparation/allocation can throw; SQLite bind and step status are otherwise
 * ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_climate_settings(sqlite3* db, const SimulationContext& ctx,
                                   const std::string& sim_id, const std::string& container) {
    auto stmt =
        prepare(db, "INSERT INTO climate_settings (simulation_id, temp_source, temp_ts_name, "
                    "temp_file, temp_file_start, wind_type, wind_speed, snow_divt, snow_ati_wt, "
                    "snow_nrg_ratio, snow_lat, snow_min_melt, snow_max_melt, "
                    "adc_imperv, adc_perv, snow_elev, snow_dtlong, temp_units, "
                    "snow_lat_revision) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    const auto& opts = ctx.options;

    static const char* src_names[] = {"NONE", "TIMESERIES", "FILE"};
    int ts = opts.temp_source;
    if (ts < 0 || ts > 2)
        ts = 0;

    bind_text(stmt.get(), 1, sim_id);
    bind_text(stmt.get(), 2, src_names[ts]);

    if (!opts.temp_ts_name.empty())
        bind_text(stmt.get(), 3, opts.temp_ts_name);
    else
        bind_null(stmt.get(), 3);

    // A climate file the container holds a copy of is named by its file name alone.
    if (!opts.temp_file.empty()) {
        const std::string stored = external_inputs::storedToken(
            "temperature/FILE", opts.temp_file, io::parentDir(ctx.inp_file_path), container);
        bind_text(stmt.get(), 4, stored.empty() ? opts.temp_file.str() : stored);
    } else
        bind_null(stmt.get(), 4);

    bind_double(stmt.get(), 5, opts.temp_file_start);

    bind_text(stmt.get(), 6, opts.wind_type == 1 ? "FILE" : "MONTHLY");
    bind_text(stmt.get(), 7, join_doubles(opts.wind_speed, 12));
    bind_double(stmt.get(), 8, opts.snow_divt);
    bind_double(stmt.get(), 9, opts.snow_ati_wt);
    bind_double(stmt.get(), 10, opts.snow_nrg_ratio);
    bind_double(stmt.get(), 11, opts.snow_lat);
    bind_double(stmt.get(), 12, opts.snow_min_melt);
    bind_double(stmt.get(), 13, opts.snow_max_melt);
    bind_text(stmt.get(), 14, join_doubles(opts.adc_imperv, 10));
    bind_text(stmt.get(), 15, join_doubles(opts.adc_perv, 10));
    bind_double(stmt.get(), 16, opts.snow_elev);
    bind_double(stmt.get(), 17, opts.snow_dtlong);
    bind_int(stmt.get(), 18, opts.temp_units);
    // snow_lat is the model's latitude, 40 when unset as in SWMM 5; rows without this
    // revision stored an unset latitude as 0.
    bind_int(stmt.get(), 19, 1);
    checked_model_step(db, stmt.get());
}

/**
 * @brief Insert available conventional snowpack surface/removal parameter rows.
 *
 * Each named pack emits available seven-value surfaces and six-value REMOVAL plus optional target
 * name; unused removal p7=0. Copies authored units, skips absent per-pack columns. Does not write
 * runtime snow state or UEB/mesh-snow configuration here. Preparation/allocation can throw; SQLite
 * bind and step status are otherwise ignored, so this void helper cannot attest that every row was
 * inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_snowpacks(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    auto stmt = prepare(db, "INSERT INTO snowpacks (simulation_id, snowpack_id, surface_type, "
                            "p1, p2, p3, p4, p5, p6, p7, removal_subcatch) "
                            "VALUES (?,?,?,?,?,?,?,?,?,?,?)");

    for (size_t j = 0; j < ctx.snowpacks.names.size(); ++j) {
        const auto& name = ctx.snowpacks.names[j];

        // Helper to write one surface row (7-param surfaces)
        auto write_surface7 = [&](const char* stype, const std::array<double, 7>& p) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, name);
            bind_text(stmt.get(), 3, stype);
            for (int k = 0; k < 7; ++k)
                bind_double(stmt.get(), 4 + k, p[static_cast<size_t>(k)]);
            bind_null(stmt.get(), 11);
            checked_model_step(db, stmt.get());
        };

        if (j < ctx.snowpacks.plowable.size())
            write_surface7("PLOWABLE", ctx.snowpacks.plowable[j]);
        if (j < ctx.snowpacks.impervious.size())
            write_surface7("IMPERVIOUS", ctx.snowpacks.impervious[j]);
        if (j < ctx.snowpacks.pervious.size())
            write_surface7("PERVIOUS", ctx.snowpacks.pervious[j]);

        // REMOVAL: 6 params + optional subcatchment
        if (j < ctx.snowpacks.removal.size()) {
            const auto& r = ctx.snowpacks.removal[j];
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, name);
            bind_text(stmt.get(), 3, "REMOVAL");
            for (int k = 0; k < 6; ++k)
                bind_double(stmt.get(), 4 + k, r[static_cast<size_t>(k)]);
            bind_double(stmt.get(), 10, 0.0); // p7 unused
            if (j < ctx.snowpacks.removal_subcatch.size() &&
                !ctx.snowpacks.removal_subcatch[j].empty())
                bind_text(stmt.get(), 11, ctx.snowpacks.removal_subcatch[j]);
            else
                bind_null(stmt.get(), 11);
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert monthly climate adjustments and per-subcatchment pattern references.
 *
 * Always emits four twelve-value arrays in retained authored offset/factor units. Nonnegative
 * pattern indices are currently resolved through ctx.tables[index].id, so caller must supply
 * in-range table-compatible indices even though adjustment assignments conceptually name time
 * patterns. Does not repair that mapping or validate monthly values. Preparation/allocation can
 * throw; SQLite bind and step status are otherwise ignored, so this void helper cannot attest that
 * every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_adjustments(sqlite3* db, const SimulationContext& ctx,
                              const std::string& sim_id) {
    // Monthly adjustments
    {
        auto stmt = prepare(db, "INSERT INTO adjustments (simulation_id, adjust_type, adj_values) "
                                "VALUES (?,?,?)");

        auto write_row = [&](const char* atype, const double* arr) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, atype);
            bind_text(stmt.get(), 3, join_doubles(arr, 12));
            checked_model_step(db, stmt.get());
        };

        write_row("TEMP", ctx.adjust_temp);
        write_row("EVAP", ctx.adjust_evap);
        write_row("RAIN", ctx.adjust_rain);
        write_row("CONDUCT", ctx.adjust_hydcon);
    }

    // Subcatchment pattern adjustments
    {
        auto stmt = prepare(db, "INSERT INTO subcatch_adjustments (simulation_id, subcatch_id, "
                                "adjust_type, pattern_id) VALUES (?,?,?,?)");

        auto write_pat = [&](const char* atype, const std::vector<int>& pats) {
            for (size_t i = 0; i < pats.size(); ++i) {
                if (pats[i] < 0)
                    continue;
                sqlite3_reset(stmt.get());
                sqlite3_clear_bindings(stmt.get());
                bind_text(stmt.get(), 1, sim_id);
                bind_text(stmt.get(), 2, ctx.subcatch_names.name_of(static_cast<int>(i)));
                bind_text(stmt.get(), 3, atype);
                bind_text(stmt.get(), 4, ctx.patterns.names.at(static_cast<std::size_t>(pats[i])));
                checked_model_step(db, stmt.get());
            }
        };

        write_pat("N-PERV", ctx.subcatch_n_perv_pattern);
        write_pat("DSTORE", ctx.subcatch_d_store_pattern);
        write_pat("INFIL", ctx.subcatch_infil_pattern);
    }
}

/**
 * @brief Insert pollutant definitions and name-based co-pollutant references.
 *
 * Concentrations retain declared mg/L/ug/L/counts units; decay converts internal1/second back to
 * file1/day. Invalid co-index binds NULL. Missing base columns use documented safe defaults; no
 * concentration/state matrix serialization here. Preparation/allocation can throw; SQLite bind and
 * step status are otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_pollutants(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    // ii_conc/dwf_conc/init_conc (iteration 4): the previously-dropped
    // Crdii/Cdwf/Cinit fields now round-trip.
    auto stmt = prepare(
        db, "INSERT INTO pollutants (simulation_id, pollutant_id, units, rain_conc, gw_conc, "
            "decay_coeff, snow_only, co_pollutant, co_fraction, ii_conc, dwf_conc, init_conc, "
            "inflow_conc) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)");

    int n = ctx.pollutant_names.size();
    for (int i = 0; i < n; ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.pollutant_names.name_of(i));
        bind_int(stmt.get(), 3,
                 static_cast<int>(safe_get(ctx.pollutants.units, (size_t)i, MassUnits::MG_PER_L)));
        bind_double(stmt.get(), 4, safe_dbl(ctx.pollutants.c_rain, i));
        bind_double(stmt.get(), 5, safe_dbl(ctx.pollutants.c_gw, i));
        // Kdecay column carries file units (1/day), like the INP column
        // (KD1); internal storage is 1/sec.
        bind_double(stmt.get(), 6, safe_dbl(ctx.pollutants.k_decay, i) * constants::SEC_PER_DAY);
        bind_int(stmt.get(), 7, safe_get(ctx.pollutants.snow_only, (size_t)i, false) ? 1 : 0);
        int co = safe_int(ctx.pollutants.co_pollut, i);
        if (co >= 0 && co < ctx.pollutant_names.size())
            bind_text(stmt.get(), 8, ctx.pollutant_names.name_of(co));
        else
            bind_null(stmt.get(), 8);
        bind_double(stmt.get(), 9, safe_dbl(ctx.pollutants.co_frac, i));
        bind_double(stmt.get(), 10, safe_dbl(ctx.pollutants.c_rdii, i));
        bind_double(stmt.get(), 11, safe_dbl(ctx.pollutants.c_dwf, i));
        bind_double(stmt.get(), 12, safe_dbl(ctx.pollutants.init_conc, i));
        bind_double(stmt.get(), 13, safe_dbl(ctx.pollutants.c_inflow, i));
        checked_model_step(db, stmt.get());
    }
}

// Iteration 4 — quality tables: landuses / buildup / washoff / coverages /
// loadings (previously .gpkg-lossy; see the matching handlers in
// QualityHandler.cpp for the .inp-side conventions).

/**
 * @brief Insert named land-use sweep parameters and retained comments.
 *
 * No-op without registered land uses. Interval/last-swept retain authored day units and removal
 * value is copied without fraction/percent normalization; missing columns default zero and empty
 * comments bind NULL. Preparation/allocation can throw; SQLite bind and step status are otherwise
 * ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_landuses(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    if (ctx.n_landuses() <= 0)
        return;
    auto stmt = prepare(db, "INSERT INTO landuses (simulation_id, landuse_id, sweep_interval, "
                            "sweep_removal, last_swept, comment) VALUES (?,?,?,?,?,?)");
    for (int j = 0; j < ctx.n_landuses(); ++j) {
        auto u = static_cast<size_t>(j);
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.landuse_names.name_of(j));
        bind_double(stmt.get(), 3, safe_dbl(ctx.landuses.sweep_interval, u));
        bind_double(stmt.get(), 4, safe_dbl(ctx.landuses.sweep_removal, u));
        bind_double(stmt.get(), 5, safe_dbl(ctx.landuses.last_swept, u));
        const std::string comment =
            (u < ctx.landuses.comments.size()) ? ctx.landuses.comments[u] : std::string{};
        if (comment.empty())
            bind_null(stmt.get(), 6);
        else
            bind_text(stmt.get(), 6, comment);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert non-NONE pollutant buildup and washoff parameter matrix entries.
 *
 * Uses configured land-use/pollutant strides, which must match name registries. Copies
 * function-specific coefficients, numeric EXT table slot and normalizer token directly; unsupported
 * nonzero type codes write NONE. MSX deferred/compiled surface data is handled elsewhere, not this
 * pollutant loop. Preparation/allocation can throw; SQLite bind and step status are otherwise
 * ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_buildup_washoff(sqlite3* db, const SimulationContext& ctx,
                                  const std::string& sim_id) {
    if (ctx.buildup.n_landuses > 0 && ctx.buildup.n_pollutants > 0) {
        static const char* buNames[] = {"NONE", "POW", "EXP", "SAT", "EXT"};
        auto stmt =
            prepare(db, "INSERT INTO buildup (simulation_id, landuse_id, pollutant_id, "
                        "func_type, coeff1, coeff2, coeff3, normalizer) VALUES (?,?,?,?,?,?,?,?)");
        for (int lu = 0; lu < ctx.buildup.n_landuses; ++lu) {
            for (int p = 0; p < ctx.buildup.n_pollutants; ++p) {
                auto idx = static_cast<size_t>(lu * ctx.buildup.n_pollutants + p);
                const int ft = safe_int(ctx.buildup.func_type, idx);
                if (ft == 0)
                    continue;
                sqlite3_reset(stmt.get());
                sqlite3_clear_bindings(stmt.get());
                bind_text(stmt.get(), 1, sim_id);
                bind_text(stmt.get(), 2, ctx.landuse_names.name_of(lu));
                bind_text(stmt.get(), 3, ctx.pollutant_names.name_of(p));
                bind_text(stmt.get(), 4, (ft >= 0 && ft <= 4) ? buNames[ft] : "NONE");
                bind_double(stmt.get(), 5, safe_dbl(ctx.buildup.coeff1, idx));
                bind_double(stmt.get(), 6, safe_dbl(ctx.buildup.coeff2, idx));
                bind_double(stmt.get(), 7, safe_dbl(ctx.buildup.coeff3, idx));
                bind_text(stmt.get(), 8,
                          safe_int(ctx.buildup.normalizer, idx) == 0 ? "AREA" : "CURB");
                checked_model_step(db, stmt.get());
            }
        }
    }
    if (ctx.washoff.n_landuses > 0 && ctx.washoff.n_pollutants > 0) {
        static const char* woNames[] = {"NONE", "EXP", "RC", "EMC"};
        auto stmt = prepare(
            db, "INSERT INTO washoff (simulation_id, landuse_id, pollutant_id, "
                "func_type, coeff, expon, sweep_effic, bmp_effic) VALUES (?,?,?,?,?,?,?,?)");
        for (int lu = 0; lu < ctx.washoff.n_landuses; ++lu) {
            for (int p = 0; p < ctx.washoff.n_pollutants; ++p) {
                auto idx = static_cast<size_t>(lu * ctx.washoff.n_pollutants + p);
                const int ft = safe_int(ctx.washoff.func_type, idx);
                if (ft == 0)
                    continue;
                sqlite3_reset(stmt.get());
                sqlite3_clear_bindings(stmt.get());
                bind_text(stmt.get(), 1, sim_id);
                bind_text(stmt.get(), 2, ctx.landuse_names.name_of(lu));
                bind_text(stmt.get(), 3, ctx.pollutant_names.name_of(p));
                bind_text(stmt.get(), 4, (ft >= 0 && ft <= 3) ? woNames[ft] : "NONE");
                bind_double(stmt.get(), 5, safe_dbl(ctx.washoff.coeff, idx));
                bind_double(stmt.get(), 6, safe_dbl(ctx.washoff.expon, idx));
                bind_double(stmt.get(), 7, safe_dbl(ctx.washoff.sweep_effic, idx));
                bind_double(stmt.get(), 8, safe_dbl(ctx.washoff.bmp_effic, idx));
                checked_model_step(db, stmt.get());
            }
        }
    }
}

/**
 * @brief Insert nonzero land-use coverage percentages and sweep clocks.
 *
 * Requires positive coverage stride/catchment count and compatible land-use names. Stops a row when
 * the coverage matrix ends; zero percent is omitted. Retains raw percent and last-swept values
 * without sum/range validation. Preparation/allocation can throw; SQLite bind and step status are
 * otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_subcatch_coverages(sqlite3* db, const SimulationContext& ctx,
                                     const std::string& sim_id) {
    const int nLu = ctx.subcatches.coverage_n_landuses;
    if (nLu <= 0 || ctx.n_subcatches() <= 0)
        return;
    auto stmt = prepare(db, "INSERT INTO subcatch_coverages (simulation_id, subcatch_id, "
                            "landuse_id, percent, last_swept) VALUES (?,?,?,?,?)");
    for (int s = 0; s < ctx.n_subcatches(); ++s) {
        for (int lu = 0; lu < nLu; ++lu) {
            auto idx = static_cast<size_t>(s) * static_cast<size_t>(nLu) + static_cast<size_t>(lu);
            if (idx >= ctx.subcatches.coverage.size())
                break;
            const double pct = ctx.subcatches.coverage[idx];
            if (pct == 0.0)
                continue;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, ctx.subcatch_names.name_of(s));
            bind_text(stmt.get(), 3, ctx.landuse_names.name_of(lu));
            bind_double(stmt.get(), 4, pct);
            bind_double(stmt.get(), 5, safe_dbl(ctx.subcatches.sweep_last_swept, idx));
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert nonzero initial pollutant surface buildup by catchment/name.
 *
 * Uses min(configured quality stride,registry pollutants) and stops at available init_loading
 * length. Values are authored mass per unit area; does not substitute current runoff concentration
 * or runtime buildup. Preparation/allocation can throw; SQLite bind and step status are otherwise
 * ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_subcatch_loadings(sqlite3* db, const SimulationContext& ctx,
                                    const std::string& sim_id) {
    const int np = ctx.subcatches.conc_n_pollutants;
    if (np <= 0 || ctx.n_subcatches() <= 0 || ctx.n_pollutants() <= 0)
        return;
    auto stmt = prepare(db, "INSERT INTO subcatch_loadings (simulation_id, subcatch_id, "
                            "pollutant_id, init_buildup) VALUES (?,?,?,?)");
    for (int s = 0; s < ctx.n_subcatches(); ++s) {
        for (int p = 0; p < np && p < ctx.n_pollutants(); ++p) {
            auto idx = static_cast<size_t>(s) * static_cast<size_t>(np) + static_cast<size_t>(p);
            if (idx >= ctx.subcatches.init_loading.size())
                break;
            const double w = ctx.subcatches.init_loading[idx];
            if (w == 0.0)
                continue;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, ctx.subcatch_names.name_of(s));
            bind_text(stmt.get(), 3, ctx.pollutant_names.name_of(p));
            bind_double(stmt.get(), 4, w);
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert every available named pattern multiplier with type and ordinal.
 *
 * Stops at missing type/factor outer columns; names, factors and type must otherwise align.
 * Multipliers retain raw dimensionless values and input order; an empty factor list writes no
 * definition. Preparation/allocation can throw; SQLite bind and step status are otherwise ignored,
 * so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_patterns(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    auto stmt = prepare(
        db, "INSERT INTO patterns (simulation_id, pattern_id, pattern_type, ordinal, factor) "
            "VALUES (?,?,?,?,?)");

    int n = ctx.patterns.count();
    for (int i = 0; i < n; ++i) {
        if (i >= (int)ctx.patterns.types.size())
            break;
        if (i >= (int)ctx.patterns.factors.size())
            break;

        const auto& factors = ctx.patterns.factors[i];
        for (int j = 0; j < (int)factors.size(); ++j) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, ctx.patterns.names[i]);
            bind_int(stmt.get(), 3, ctx.patterns.types[i]);
            bind_int(stmt.get(), 4, j);
            bind_double(stmt.get(), 5, factors[j]);
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert conventional LID type and available fixed-width layer parameter rows.
 *
 * Copies raw authoring units, padding unused p slots with zeros. NODE layer
 * stacks/treatment/retention records are written by write_lid_nodes; removal lists are not emitted
 * by this routine. Requires type/names alignment. Preparation/allocation can throw; SQLite bind and
 * step status are otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_lid_controls(sqlite3* db, const SimulationContext& ctx,
                               const std::string& sim_id) {
    auto stmt = prepare(db, "INSERT INTO lid_controls (simulation_id, lid_id, layer_type, "
                            "p1, p2, p3, p4, p5, p6, p7) VALUES (?,?,?,?,?,?,?,?,?,?)");

    for (int j = 0; j < ctx.lid_controls.count(); ++j) {
        auto uj = static_cast<size_t>(j);
        const auto& name = ctx.lid_controls.names[uj];

        // Write type row (layer_type = the LID type code e.g. "BC")
        auto write_row = [&](const char* layer, const double* p, int np) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, name);
            bind_text(stmt.get(), 3, layer);
            for (int k = 0; k < 7; ++k)
                bind_double(stmt.get(), 4 + k, (k < np) ? p[k] : 0.0);
            checked_model_step(db, stmt.get());
        };

        // Type code
        double zero = 0.0;
        write_row(ctx.lid_controls.lid_type[uj].c_str(), &zero, 0);

        if (uj < ctx.lid_controls.surface.size())
            write_row("SURFACE", ctx.lid_controls.surface[uj].data(), 5);
        if (uj < ctx.lid_controls.soil.size())
            write_row("SOIL", ctx.lid_controls.soil[uj].data(), 7);
        if (uj < ctx.lid_controls.pavement.size())
            write_row("PAVEMENT", ctx.lid_controls.pavement[uj].data(), 7);
        if (uj < ctx.lid_controls.storage.size())
            write_row("STORAGE", ctx.lid_controls.storage[uj].data(), 5);
        if (uj < ctx.lid_controls.drain.size())
            write_row("DRAIN", ctx.lid_controls.drain[uj].data(), 6);
        if (uj < ctx.lid_controls.drainmat.size())
            write_row("DRAINMAT", ctx.lid_controls.drainmat[uj].data(), 3);
    }
}

// [2D_NODE_COUPLING] rows: node, type token, authored KEY=VALUE text. Node
// data, written whether or not a mesh is loaded. Older files lacking the
// table gain it through create_schema().
/**
 * @brief Replace this simulation's complete sparse node-to-2D coupling table.
 *
 * Deletes existing rows then inserts valid node-name/type/formatted KEY=VALUE authoring. Checks
 * every step and throws runtime_error on failure; caller transaction supplies rollback. Requires
 * valid referenced node/parameter rows and formatValue finite/int-representability constraints;
 * independent of mesh presence. Preparation/checked step/allocation failures throw; no local
 * transaction or rollback is started.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_node_coupling_2d(sqlite3* db, const SimulationContext& ctx,
                                   const std::string& sim) {
    auto del = prepare(db, "DELETE FROM node_2d_coupling WHERE simulation_id=?");
    bind_text(del.get(), 1, sim);
    if (sqlite3_step(del.get()) != SQLITE_DONE)
        throw std::runtime_error("Cannot replace 2D node coupling rows");
    const auto& rows = ctx.node_coupling_2d;
    auto stmt = prepare(db, "INSERT INTO node_2d_coupling "
                            "(simulation_id, node_id, coupling_type, params) VALUES (?,?,?,?)");
    for (int r = 0; r < rows.count(); ++r) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim);
        bind_text(stmt.get(), 2, ctx.node_names.name_of(rows.node[static_cast<std::size_t>(r)]));
        bind_text(stmt.get(), 3, nodecoupling2d::typeToken(rows.type[static_cast<std::size_t>(r)]));
        bind_text(stmt.get(), 4, nodecoupling2d::formatParams(ctx, r));
        if (sqlite3_step(stmt.get()) != SQLITE_DONE)
            throw std::runtime_error("Cannot write 2D node coupling row");
    }
}

/**
 * @brief Replace NODE LID layers, Richards materials/options, treatment and network anchors.
 *
 * Deletes all six related simulation tables before writing. Preserves authored layer/flow/material
 * units and one-based layer keys, converts removal fraction to percent, skips invalid optional
 * retention materials. Requires all control/node/link references and nested stores aligned; checks
 * step failures and throws runtime_error. Does not serialize current retained water/quality state.
 * Preparation/checked step/allocation failures throw; no local transaction or rollback is started.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_lid_nodes(sqlite3* db, const SimulationContext& ctx, const std::string& sim) {
    // Replace this simulation's complete stack, including deleted rows.
    for (const char* table :
         {"lid_richards_materials", "lid_richards_options", "lid_layer_treatment",
          "lid_node_outlets", "lid_nodes", "lid_node_layers"}) {
        auto del = prepare(db, std::string("DELETE FROM ") + table + " WHERE simulation_id=?");
        bind_text(del.get(), 1, sim);
        if (sqlite3_step(del.get()) != SQLITE_DONE)
            throw std::runtime_error("Cannot replace LID node data");
    }

    auto layer = prepare(db, "INSERT INTO lid_node_layers VALUES (?,?,?,?,?,?,?,?,?,?,?)");
    for (int i = 0; i < static_cast<int>(ctx.lid_controls.node_layers.size()); ++i) {
        int ordinal = 0;
        for (const auto& row : ctx.lid_controls.node_layers[i]) {
            sqlite3_reset(layer.get());
            sqlite3_clear_bindings(layer.get());
            bind_text(layer.get(), 1, sim);
            bind_text(layer.get(), 2, ctx.lid_names.name_of(i));
            bind_int(layer.get(), 3, ordinal++);
            bind_int(layer.get(), 4, static_cast<int>(row.kind));
            for (int k = 0; k < 7; ++k)
                bind_double(layer.get(), 5 + k, row.params[k]);
            if (sqlite3_step(layer.get()) != SQLITE_DONE)
                throw std::runtime_error("Cannot write LID node layer");
        }
    }
    auto ro = prepare(db, "INSERT INTO lid_richards_options VALUES (?,?,?,?,?,?)");
    auto rm = prepare(db, "INSERT INTO lid_richards_materials VALUES (?,?,?,?,?,?,?,?)");
    for (int c = 0; c < static_cast<int>(ctx.lid_controls.node_layers.size()); ++c) {
        const auto& stack = ctx.lid_controls.node_layers[c];
        if (stack.empty())
            continue;
        const auto& o = stack.front().flow;
        if (o.enabled) {
            sqlite3_reset(ro.get());
            sqlite3_clear_bindings(ro.get());
            bind_text(ro.get(), 1, sim);
            bind_text(ro.get(), 2, ctx.lid_names.name_of(c));
            bind_int(ro.get(), 3, o.cells_per_layer);
            bind_double(ro.get(), 4, o.atol);
            bind_double(ro.get(), 5, o.rtol);
            bind_double(ro.get(), 6, o.max_step);
            if (sqlite3_step(ro.get()) != SQLITE_DONE)
                throw std::runtime_error("Cannot write LID Richards options");
        }
        for (std::size_t i = 0; i < stack.size(); ++i)
            if (stack[i].kind == LidNodeLayerKind::Media ||
                stack[i].kind == LidNodeLayerKind::Aggregate) {
                const auto& p = stack[i].retention;
                if (!richards::valid(p, stack[i].params[1]))
                    continue;
                sqlite3_reset(rm.get());
                sqlite3_clear_bindings(rm.get());
                bind_text(rm.get(), 1, sim);
                bind_text(rm.get(), 2, ctx.lid_names.name_of(c));
                bind_int(rm.get(), 3, i + 1);
                bind_double(rm.get(), 4, p.theta_r);
                bind_double(rm.get(), 5, p.alpha);
                bind_double(rm.get(), 6, p.n);
                bind_double(rm.get(), 7, p.l);
                bind_double(rm.get(), 8, p.specific_storage);
                if (sqlite3_step(rm.get()) != SQLITE_DONE)
                    throw std::runtime_error("Cannot write LID Richards material");
            }
    }
    auto treatment = prepare(db, "INSERT INTO lid_layer_treatment VALUES (?,?,?,?,?,?,?)");
    for (int c = 0; c < static_cast<int>(ctx.lid_controls.node_layers.size()); ++c) {
        int layer = 0;
        for (const auto& row : ctx.lid_controls.node_layers[c]) {
            ++layer;
            for (const auto& rule : row.treatment) {
                sqlite3_reset(treatment.get());
                sqlite3_clear_bindings(treatment.get());
                bind_text(treatment.get(), 1, sim);
                bind_text(treatment.get(), 2, ctx.lid_names.name_of(c));
                bind_int(treatment.get(), 3, layer);
                bind_text(treatment.get(), 4, rule.pollutant);
                bind_double(treatment.get(), 5, rule.removal * 100);
                bind_double(treatment.get(), 6, rule.decay);
                bind_text(treatment.get(), 7, rule.expression);
                if (sqlite3_step(treatment.get()) != SQLITE_DONE)
                    throw std::runtime_error("Cannot write LID treatment");
            }
        }
    }
    auto node = prepare(
        db,
        "INSERT INTO lid_nodes (simulation_id,node_id,lid_id,initial_saturation,bottom_mode) VALUES (?,?,?,?,?)");
    const auto& st = ctx.node_subtypes.storages;
    for (int r = 0; r < st.count(); ++r)
        if (st.lid[r].control >= 0) {
            sqlite3_reset(node.get());
            sqlite3_clear_bindings(node.get());
            bind_text(node.get(), 1, sim);
            bind_text(node.get(), 2, ctx.node_names.name_of(st.node_idx[r]));
            bind_text(node.get(), 3, ctx.lid_names.name_of(st.lid[r].control));
            bind_double(node.get(), 4, st.lid[r].initial_saturation);
            bind_int(node.get(), 5, static_cast<int>(st.lid[r].bottom));
            if (sqlite3_step(node.get()) != SQLITE_DONE)
                throw std::runtime_error("Cannot write LID node assignment");
        }
    auto outlet = prepare(db, "INSERT INTO lid_node_outlets VALUES (?,?,?,?)");
    for (const auto& a : ctx.lid_node_outlets) {
        sqlite3_reset(outlet.get());
        sqlite3_clear_bindings(outlet.get());
        bind_text(outlet.get(), 1, sim);
        bind_text(outlet.get(), 2, ctx.link_names.name_of(a.link));
        bind_int(outlet.get(), 3, a.layer);
        bind_int(outlet.get(), 4, a.top);
        if (sqlite3_step(outlet.get()) != SQLITE_DONE)
            throw std::runtime_error("Cannot write LID outlet anchor");
    }
}

/**
 * @brief Name a file the model writes as the .inp writer names it.
 *
 * A resolved path is named relative to the .gpkg's folder, so the reopened model keeps writing
 * the same file; a token that was never resolved is kept as written.
 *
 * @param[in] slot Authored token and resolved path.
 * @param[in] folder The .gpkg's folder; empty keeps the token.
 * @param[in] absolute The model asks for absolute paths (WRITE_ABSOLUTE_PATHS).
 * @return Token to store.
 */
static std::string output_token(const FilePathPair& slot, const std::string& folder,
                                bool absolute) {
    if (absolute)
        return !slot.absolute.empty() ? slot.absolute : slot.original;
    if (folder.empty() || (slot.absolute.empty() && !io::isAbsolutePath(slot.original)))
        return slot.original.empty() ? slot.absolute : slot.original;
    return io::makeRelative(!slot.absolute.empty() ? slot.absolute : slot.original, folder).path;
}

/**
 * @brief Insert conventional catchment LID deployments and optional report/drain references.
 *
 * Copies authored area/width/saturation/routing values and replicate count; negative
 * subcatch/control references use *, but nonnegative subcatch keys must be valid. A report file
 * is named relative to the .gpkg's folder (output_token). Does not serialize water-balance/runtime
 * unit state.
 * Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so this void
 * helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] folder The .gpkg's folder, which report file names are relative to.
 */
static void write_lid_usage(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id,
                            const std::string& folder) {
    auto stmt = prepare(db, "INSERT INTO lid_usage (simulation_id, subcatch_id, lid_id, number, "
                            "area, width, init_sat, from_imperv, to_perv, rpt_file, drain_to, "
                            "from_perv) VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");

    // [REPORT] LID_REPORT is an option, stored here because its file is written beside the model
    // as the units' own report files are. Only when asked for, so other models are stored as before.
    if (!ctx.options.rpt_lid_report.empty()) {
        auto option =
            prepare(db, "INSERT INTO options (simulation_id, key, value) VALUES (?, ?, ?)");
        bind_text(option.get(), 1, sim_id);
        bind_text(option.get(), 2, "RPT_LID_REPORT");
        bind_text(
            option.get(), 3,
            output_token(ctx.options.rpt_lid_report, folder, ctx.options.write_absolute_paths));
        checked_model_step(db, option.get());
    }

    for (int j = 0; j < ctx.lid_usage.count(); ++j) {
        auto uj = static_cast<size_t>(j);
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());

        bind_text(stmt.get(), 1, sim_id);

        int sc = ctx.lid_usage.subcatch_index[uj];
        bind_text(stmt.get(), 2, (sc >= 0) ? ctx.subcatch_names.name_of(sc) : std::string("*"));

        int li = ctx.lid_usage.lid_index[uj];
        bind_text(stmt.get(), 3,
                  (li >= 0 && li < ctx.lid_names.size()) ? ctx.lid_names.name_of(li)
                                                         : std::string("*"));

        bind_int(stmt.get(), 4, ctx.lid_usage.number[uj]);
        bind_double(stmt.get(), 5, ctx.lid_usage.area[uj]);
        bind_double(stmt.get(), 6, ctx.lid_usage.width[uj]);
        bind_double(stmt.get(), 7, ctx.lid_usage.init_sat[uj]);
        bind_double(stmt.get(), 8, ctx.lid_usage.from_imperv[uj]);
        bind_int(stmt.get(), 9, ctx.lid_usage.to_perv[uj]);

        if (uj < ctx.lid_usage.rpt_file.size() && !ctx.lid_usage.rpt_file[uj].empty())
            bind_text(
                stmt.get(), 10,
                output_token(ctx.lid_usage.rpt_file[uj], folder, ctx.options.write_absolute_paths));
        else
            bind_null(stmt.get(), 10);

        if (uj < ctx.lid_usage.drain_to.size() && !ctx.lid_usage.drain_to[uj].empty())
            bind_text(stmt.get(), 11, ctx.lid_usage.drain_to[uj]);
        else
            bind_null(stmt.get(), 11);

        bind_double(stmt.get(), 12,
                    (uj < ctx.lid_usage.from_perv.size()) ? ctx.lid_usage.from_perv[uj] : 0.0);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert RDII assignments, hydrograph gages/RTK and exponential-decay parameters.
 *
 * Retains project sewer-area/rain-depth units, peak-time hours and response/month conventions;
 * month must be -1 or0..11 and RTK response0..2. Invalid decay response rows skip. Missing assigned
 * nodes use *; gage assignment name columns must align. Does not compute inflows or write runtime
 * abstraction state. Preparation/allocation can throw; SQLite bind and step status are otherwise
 * ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_rdii(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    // RDII assignments
    if (ctx.rdii_assigns.count() > 0) {
        auto stmt = prepare(
            db, "INSERT INTO rdii_assignments (simulation_id, node_name, uh_name, sewer_area) "
                "VALUES (?,?,?,?)");
        for (int j = 0; j < ctx.rdii_assigns.count(); ++j) {
            auto uj = static_cast<size_t>(j);
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2,
                      (ctx.rdii_assigns.node_idx[uj] >= 0 &&
                       ctx.rdii_assigns.node_idx[uj] < ctx.node_names.size())
                          ? ctx.node_names.name_of(ctx.rdii_assigns.node_idx[uj])
                          : std::string("*"));
            bind_text(stmt.get(), 3, ctx.rdii_assigns.uh_name[uj]);
            sqlite3_bind_double(stmt.get(), 4, ctx.rdii_assigns.sewer_area[uj]);
            checked_model_step(db, stmt.get());
        }
    }

    // Unit hydrograph gage assignments
    if (!ctx.unit_hyds.gage_assignments.empty()) {
        auto stmt = prepare(db, "INSERT INTO unit_hydrographs (simulation_id, uh_name, gage_name) "
                                "VALUES (?,?,?)");
        for (size_t i = 0; i < ctx.unit_hyds.gage_assignments.size(); ++i) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, ctx.unit_hyds.gage_assignments[i]);
            bind_text(stmt.get(), 3, ctx.unit_hyds.gage_names[i]);
            checked_model_step(db, stmt.get());
        }
    }

    // Unit hydrograph parameter entries
    if (ctx.unit_hyds.count() > 0) {
        auto stmt =
            prepare(db, "INSERT INTO unit_hydrographs (simulation_id, uh_name, month, response, "
                        "r, t, k, dmax, drecov, dinit) VALUES (?,?,?,?,?,?,?,?,?,?)");
        static const char* months[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                                       "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
        static const char* responses[] = {"SHORT", "MEDIUM", "LONG"};
        for (const auto& e : ctx.unit_hyds.entries) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, e.name);
            bind_text(stmt.get(), 3, (e.month < 0) ? "ALL" : months[e.month]);
            bind_text(stmt.get(), 4, responses[e.response]);
            sqlite3_bind_double(stmt.get(), 5, e.r);
            sqlite3_bind_double(stmt.get(), 6, e.t);
            sqlite3_bind_double(stmt.get(), 7, e.k);
            sqlite3_bind_double(stmt.get(), 8, e.dmax);
            sqlite3_bind_double(stmt.get(), 9, e.drecov);
            sqlite3_bind_double(stmt.get(), 10, e.dinit);
            checked_model_step(db, stmt.get());
        }
    }

    // RDII exponential-decay parameters
    if (ctx.rdii_decay.count() > 0) {
        auto stmt = prepare(db, "INSERT INTO rdii_decay (simulation_id, uh_name, response, "
                                "k_dep, k_0, k_T, T_ref, theta_rec, T_freeze, "
                                "snow_on, snow_T, snow_ddf) "
                                "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
        static const char* responses[] = {"SHORT", "MEDIUM", "LONG"};
        for (const auto& e : ctx.rdii_decay.entries) {
            if (e.response < 0 || e.response > 2)
                continue;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, e.uh_name);
            bind_text(stmt.get(), 3, responses[e.response]);
            sqlite3_bind_double(stmt.get(), 4, e.k_dep);
            sqlite3_bind_double(stmt.get(), 5, e.k_0);
            sqlite3_bind_double(stmt.get(), 6, e.k_T);
            sqlite3_bind_double(stmt.get(), 7, e.T_ref);
            sqlite3_bind_double(stmt.get(), 8, e.theta_rec);
            sqlite3_bind_double(stmt.get(), 9, e.T_freeze);
            sqlite3_bind_int(stmt.get(), 10, e.snow_on ? 1 : 0);
            sqlite3_bind_double(stmt.get(), 11, e.snow_T);
            sqlite3_bind_double(stmt.get(), 12, e.snow_ddf);
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert nonempty authored node/pollutant treatment expressions.
 *
 * No-op when no text exists. Checks expression-vector bounds and uses * for missing registry slots;
 * retains source expression text without compilation, dependency checks or runtime removal values.
 * Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so this void
 * helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_treatment(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    if (!ctx.treatment.hasAny())
        return;
    auto stmt =
        prepare(db, "INSERT INTO treatment (simulation_id, node_id, pollutant_id, expression) "
                    "VALUES (?,?,?,?)");

    int np = ctx.treatment.n_pollutants;
    for (int n = 0; n < ctx.treatment.n_nodes; ++n) {
        for (int p = 0; p < np; ++p) {
            auto idx = static_cast<size_t>(n * np + p);
            if (idx >= ctx.treatment.expressions.size())
                continue;
            if (ctx.treatment.expressions[idx].empty())
                continue;

            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2,
                      (n >= 0 && n < ctx.node_names.size()) ? ctx.node_names.name_of(n)
                                                            : std::string("*"));
            bind_text(stmt.get(), 3,
                      (p >= 0 && p < ctx.pollutant_names.size()) ? ctx.pollutant_names.name_of(p)
                                                                 : std::string("*"));
            bind_text(stmt.get(), 4, ctx.treatment.expressions[idx]);
            checked_model_step(db, stmt.get());
        }
    }
}

/**
 * @brief Insert resolved-node external inflow rows and optional series/pattern names.
 *
 * Rows with invalid node index skip. Copies constituent/type, multipliers and baseline in authored
 * constituent/type units; empty names bind NULL. Does not resolve raw forward node names, convert
 * to mass rate or serialize current inflow state. Preparation/allocation can throw; SQLite bind and
 * step status are otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_inflows(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    const auto& E = ctx.ext_inflows;
    if (E.count() == 0)
        return;
    auto stmt = prepare(db, "INSERT INTO inflows (simulation_id, node_id, constituent, timeseries, "
                            "inflow_type, m_factor, s_factor, baseline, pattern) "
                            "VALUES (?,?,?,?,?,?,?,?,?)");
    for (int j = 0; j < E.count(); ++j) {
        const auto u = static_cast<std::size_t>(j);
        const int ni = E.node_idx[u];
        if (ni < 0 || ni >= ctx.node_names.size())
            continue;
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.node_names.name_of(ni));
        bind_text(stmt.get(), 3, E.constituent[u]);
        if (!E.ts_name[u].empty())
            bind_text(stmt.get(), 4, E.ts_name[u]);
        else
            bind_null(stmt.get(), 4);
        bind_text(stmt.get(), 5, E.inflow_type[u]);
        bind_double(stmt.get(), 6, E.m_factor[u]);
        bind_double(stmt.get(), 7, E.s_factor[u]);
        bind_double(stmt.get(), 8, E.baseline[u]);
        if (!E.pattern_name[u].empty())
            bind_text(stmt.get(), 9, E.pattern_name[u]);
        else
            bind_null(stmt.get(), 9);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert resolved-node dry-weather inflows and up to four pattern names.
 *
 * Invalid nodes skip; averages retain authored flow/concentration units and empty patterns bind
 * NULL. Does not resolve deferred node names, apply pattern factors or compute per-step loads.
 * Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so this void
 * helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_dwf(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    const auto& D = ctx.dwf_inflows;
    if (D.count() == 0)
        return;
    auto stmt =
        prepare(db, "INSERT INTO dwf_inflows (simulation_id, node_id, constituent, avg_value, "
                    "pat1, pat2, pat3, pat4) VALUES (?,?,?,?,?,?,?,?)");
    auto bind_pat = [&](int col, const std::string& p) {
        if (!p.empty())
            bind_text(stmt.get(), col, p);
        else
            bind_null(stmt.get(), col);
    };
    for (int j = 0; j < D.count(); ++j) {
        const auto u = static_cast<std::size_t>(j);
        const int ni = D.node_idx[u];
        if (ni < 0 || ni >= ctx.node_names.size())
            continue;
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, ctx.node_names.name_of(ni));
        bind_text(stmt.get(), 3, D.constituent[u]);
        bind_double(stmt.get(), 4, D.avg_value[u]);
        bind_pat(5, D.pat1[u]);
        bind_pat(6, D.pat2[u]);
        bind_pat(7, D.pat3[u]);
        bind_pat(8, D.pat4[u]);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert ordered station/elevation samples with repeated transect metadata.
 *
 * Requires aligned point and parameter/comment arrays. Raw station/elevation/bank/encroachment and
 * modifiers retain authored units, each point carries roughness and comment. Empty transects
 * produce no rows; no geometry preprocessing or validity checks. Preparation/allocation can throw;
 * SQLite bind and step status are otherwise ignored, so this void helper cannot attest that every
 * row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_transects(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    const auto& T = ctx.transects;
    if (T.count() == 0)
        return;
    auto stmt = prepare(
        db, "INSERT INTO transects (simulation_id, transect_id, ordinal, station, elevation, "
            "n_left, n_right, n_channel, x_left_bank, x_right_bank, "
            "x_left_encroach, x_right_encroach, x_factor, y_factor, length_factor, comment) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    for (int t = 0; t < T.count(); ++t) {
        const auto ut = static_cast<std::size_t>(t);
        const auto& xs = T.stations[ut];
        const auto& ys = T.elevations[ut];
        const int np = static_cast<int>(xs.size());
        for (int p = 0; p < np; ++p) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_text(stmt.get(), 2, T.names[ut]);
            bind_int(stmt.get(), 3, p);
            bind_double(stmt.get(), 4, xs[static_cast<std::size_t>(p)]);
            bind_double(stmt.get(), 5, ys[static_cast<std::size_t>(p)]);
            bind_double(stmt.get(), 6, T.n_left[ut]);
            bind_double(stmt.get(), 7, T.n_right[ut]);
            bind_double(stmt.get(), 8, T.n_channel[ut]);
            bind_double(stmt.get(), 9, T.x_left_bank[ut]);
            bind_double(stmt.get(), 10, T.x_right_bank[ut]);
            bind_double(stmt.get(), 11, T.x_left_encroachment[ut]);
            bind_double(stmt.get(), 12, T.x_right_encroachment[ut]);
            bind_double(stmt.get(), 13, T.x_factor[ut]);
            bind_double(stmt.get(), 14, T.y_factor[ut]);
            bind_double(stmt.get(), 15, T.length_factor[ut]);
            if (!T.comments[ut].empty())
                bind_text(stmt.get(), 16, T.comments[ut]);
            else
                bind_null(stmt.get(), 16);
            checked_model_step(db, stmt.get());
        }
    }
}

// Street sections, inlet designs and inlet placements ([STREETS], [INLETS],
// [INLET_USAGE] + [INLET_JUNCTIONS]). Written as the engine holds them (user
// units as read, cross slope in percent), like the transects above.
/**
 * @brief Insert named street cross-section parameter rows.
 *
 * Requires aligned columns. Dimensions remain user length units, cross/back slopes authored
 * percentages, roughness unchanged; no street-table derivation or unit conversion.
 * Preparation/allocation can throw; SQLite bind and step status are otherwise ignored, so this void
 * helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_streets(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    const auto& S = ctx.streets;
    if (S.count() == 0)
        return;
    auto stmt =
        prepare(db, "INSERT INTO streets (simulation_id, street_id, t_crown, h_curb, sx, n_road, "
                    "gutter_depres, gutter_width, sides, back_width, back_slope, back_n) "
                    "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
    for (int i = 0; i < S.count(); ++i) {
        const auto u = static_cast<std::size_t>(i);
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, S.names[u]);
        bind_double(stmt.get(), 3, S.t_crown[u]);
        bind_double(stmt.get(), 4, S.h_curb[u]);
        bind_double(stmt.get(), 5, S.sx[u]);
        bind_double(stmt.get(), 6, S.n_road[u]);
        bind_double(stmt.get(), 7, S.gutter_depres[u]);
        bind_double(stmt.get(), 8, S.gutter_width[u]);
        bind_int(stmt.get(), 9, S.sides[u]);
        bind_double(stmt.get(), 10, S.back_width[u]);
        bind_double(stmt.get(), 11, S.back_slope[u]);
        bind_double(stmt.get(), 12, S.back_n[u]);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert named inlet design dimensions, types, curve references and comments.
 *
 * Requires aligned design columns; dimensions/splash velocity remain user units and open area
 * fraction unchanged. Empty grate/curve/comment strings bind NULL. Does not resolve custom curves
 * or validate capture shape. Preparation/allocation can throw; SQLite bind and step status are
 * otherwise ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_inlets(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    const auto& I = ctx.inlets;
    if (I.count() == 0)
        return;
    auto stmt = prepare(
        db, "INSERT INTO inlets (simulation_id, inlet_id, inlet_type, length, width, grate_type, "
            "open_area, splash_veloc, curb_length, curb_height, curb_throat, curve_id, comment) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)");
    for (int i = 0; i < I.count(); ++i) {
        const auto u = static_cast<std::size_t>(i);
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, I.names[u]);
        bind_text(stmt.get(), 3, I.inlet_type[u]);
        bind_double(stmt.get(), 4, I.length[u]);
        bind_double(stmt.get(), 5, I.width[u]);
        if (!I.grate_type[u].empty())
            bind_text(stmt.get(), 6, I.grate_type[u]);
        else
            bind_null(stmt.get(), 6);
        bind_double(stmt.get(), 7, I.open_area[u]);
        bind_double(stmt.get(), 8, I.splash_veloc[u]);
        bind_double(stmt.get(), 9, I.curb_length[u]);
        bind_double(stmt.get(), 10, I.curb_height[u]);
        bind_int(stmt.get(), 11, I.curb_throat[u]);
        if (!I.curve_id[u].empty())
            bind_text(stmt.get(), 12, I.curve_id[u]);
        else
            bind_null(stmt.get(), 12);
        if (u < I.comments.size() && !I.comments[u].empty())
            bind_text(stmt.get(), 13, I.comments[u]);
        else
            bind_null(stmt.get(), 13);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert valid conduit-host or node-host inlet placement references.
 *
 * Skips unresolved/invalid design, capture node or host; node host wins when nonnegative. Converts
 * clog factor to percent clogged and retains authored flow/depression/width units. No
 * host-shape/topology validation or captured-flow result serialization. Preparation/allocation can
 * throw; SQLite bind and step status are otherwise ignored, so this void helper cannot attest that
 * every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_inlet_usage(sqlite3* db, const SimulationContext& ctx,
                              const std::string& sim_id) {
    const auto& U = ctx.inlet_usages;
    if (U.count() == 0)
        return;
    auto stmt = prepare(
        db, "INSERT INTO inlet_usage (simulation_id, host_kind, host_id, inlet_id, capture_node, "
            "num_inlets, pct_clogged, flow_limit, local_depress, local_width, placement) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?)");
    for (int r = 0; r < U.count(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int di = U.design_index[ur];
        const int ni = U.node_index[ur];
        const int host_node = U.node_host[ur];
        const int host_link = U.link_index[ur];
        // A row whose references never resolved would be dropped on re-read
        // anyway (as the .inp writer does): skip it rather than write '?'.
        if (di < 0 || di >= ctx.inlets.count() || ni < 0 || ni >= ctx.n_nodes())
            continue;
        if (host_node < 0 && (host_link < 0 || host_link >= ctx.n_links()))
            continue;
        if (host_node >= ctx.n_nodes())
            continue;
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_int(stmt.get(), 2, host_node >= 0 ? 1 : 0);
        bind_text(stmt.get(), 3,
                  host_node >= 0 ? ctx.node_names.name_of(host_node)
                                 : ctx.link_names.name_of(host_link));
        bind_text(stmt.get(), 4, ctx.inlets.names[static_cast<std::size_t>(di)]);
        bind_text(stmt.get(), 5, ctx.node_names.name_of(ni));
        bind_int(stmt.get(), 6, U.num_inlets[ur]);
        bind_double(stmt.get(), 7, U.pct_clogged[ur]);
        bind_double(stmt.get(), 8, U.flow_limit[ur]);
        bind_double(stmt.get(), 9, U.local_depress[ur]);
        bind_double(stmt.get(), 10, U.local_width[ur]);
        bind_int(stmt.get(), 11, U.placement[ur]);
        checked_model_step(db, stmt.get());
    }
}

/**
 * @brief Insert raw control-rule blocks with stable zero-based order.
 *
 * No-op for an empty rule store. Copies full multiline text, without compilation, name extraction
 * or control execution. Preparation/allocation can throw; SQLite bind and step status are otherwise
 * ignored, so this void helper cannot attest that every row was inserted.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 */
static void write_controls(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id) {
    const auto& C = ctx.control_rules;
    if (C.count() == 0)
        return;
    auto stmt =
        prepare(db, "INSERT INTO control_rules (simulation_id, ordinal, rule_text) VALUES (?,?,?)");
    for (int i = 0; i < C.count(); ++i) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_int(stmt.get(), 2, i);
        bind_text(stmt.get(), 3, C.rule_text[static_cast<std::size_t>(i)]);
        checked_model_step(db, stmt.get());
    }
}

// ============================================================================
// Part E — 2D surface-routing mesh + solver options
//
// Persists the 2D MODEL DEFINITION only. 2D simulation results always go to
// the CF/UGRID HDF5 file referenced by the 2D_OUTPUT_FILE option key — they
// are deliberately never written to GeoPackage tables (performance).
//
// Sources are reached through ctx.twod_io (non-owning pointers wired by
// SWMMEngine); all of it is null in engine builds without 2D support, so
// every entry point runtime-guards and degrades to a no-op.
// ============================================================================

namespace {

// Lossless double → text for the options key-value table (std::to_string
// fixes 6 decimals and would destroy 1e-12-scale tolerances).
/**
 * @brief Format an option scalar with seventeen significant decimal digits.
 *
 * @param[in] v Value in the option's stored units, without finite/range validation.
 * @return Owned %.17g text; current C locale governs decimal spelling.
 */
std::string fmt_g17(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return buf;
}

// sqlite3_step that surfaces failures (FK violations, CHECK violations,
// disk errors) as exceptions so the surrounding Transaction rolls the
// whole model write back.
/**
 * @brief Require a mutating SQLite statement to finish and reset it before throwing.
 *
 * On failure snapshots sqlite3_errmsg, resets statement to release its pending lock, then throws
 * GpkgError with the step code. No transaction start/commit or automatic retry. Successful
 * statements remain stepped until caller reset/finalize.
 *
 * @param[in,out] db Borrowed open connection associated with stmt, used for diagnostic text.
 * @param[in,out] stmt Prepared/bound statement expected to yield SQLITE_DONE, not a row.
 * @param[in] what Non-NULL diagnostic prefix copied on failure.
 */
void step_or_throw(sqlite3* db, sqlite3_stmt* stmt, const char* what) {
    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        // Snapshot the message, then reset the aborted statement BEFORE we
        // unwind. A statement left un-reset after a step error (e.g. an FK
        // SQLITE_CONSTRAINT) keeps its implicit statement-journal lock, which
        // makes the enclosing Transaction guard's ROLLBACK fail with
        // SQLITE_BUSY ("statements in progress"). On platforms with mandatory
        // file locking (Windows) that leaves the transaction open — the same
        // connection then reads its own uncommitted rows and the .gpkg file
        // stays locked for the next writer. Resetting here releases the lock
        // deterministically rather than relying on finalize-during-unwind.
        std::string msg = std::string(what) + ": " + sqlite3_errmsg(db);
        sqlite3_reset(stmt);
        throw GpkgError(std::move(msg), rc);
    }
}

// [2D_BOUNDARY_CONDITIONS] grammar token for a pending row. The TS_*
// spellings are emitted when the parameter is a timeseries name so the
// type round-trips without inspecting param1/ref_name.
/**
 * @brief Choose a named persisted 2D boundary type without losing series provenance.
 *
 * @param[in] r Borrowed pending boundary; nonempty name selects TS_STAGE/TS_FLOW for the
 *     corresponding type.
 * @return Static boundary token, WALL fallback for unknown code; never free.
 */
const char* bc_type_token(const twoD::PendingBoundaryRow& r) {
    switch (static_cast<twoD::BoundaryType>(r.bc_type)) {
    case twoD::BoundaryType::WALL:
        return r.param1 > 0 ? "WALL_DRAG" : "WALL";
    case twoD::BoundaryType::NORMAL_FLOW:
        return "NORMAL_FLOW";
    case twoD::BoundaryType::SPECIFIED_STAGE:
        return r.name.empty() ? "SPECIFIED_STAGE" : "TS_STAGE";
    case twoD::BoundaryType::SPECIFIED_FLOW:
        return r.name.empty() ? "SPECIFIED_FLOW" : "TS_FLOW";
    case twoD::BoundaryType::RATING_CURVE:
        return "RATING_CURVE";
    }
    return "WALL";
}

/**
 * @brief Translate the 2D rainfall-distribution mode to its persisted token.
 *
 * @param[in] m Mode enum; unknown ordinals use NATURAL_NEIGHBOUR fallback.
 * @return Static canonical token; never free.
 */
const char* rainfall_mode_token(twoD::RainfallMode m) {
    switch (m) {
    case twoD::RainfallMode::NATURAL_NEIGHBOUR:
        return "NATURAL_NEIGHBOUR";
    case twoD::RainfallMode::NEAREST_NEIGHBOUR:
        return "NEAREST_NEIGHBOUR";
    case twoD::RainfallMode::SYSTEM:
        return "SYSTEM";
    case twoD::RainfallMode::NONE:
        return "NONE";
    }
    return "NATURAL_NEIGHBOUR";
}

// True when a 2D mesh worth persisting is present (mirrors the
// SurfaceRouter2D::initialize() activity threshold).
/**
 * @brief Test the minimum mesh-size threshold for GeoPackage persistence.
 *
 * @param[in] ctx Borrowed context; twod_io.mesh may be NULL.
 * @return True for a mesh with >=3 vertices and >=1 triangle; does not validate connectivity or
 *     solver readiness.
 */
bool has_mesh_2d(const SimulationContext& ctx) {
    const auto* mesh = ctx.twod_io.mesh;
    return mesh && mesh->n_vertices() >= 3 && mesh->n_triangles() >= 1;
}

} // anonymous namespace

// SolverOptions2D → options key-value rows. Keys are "2D_" + the exact
// [2D_OPTIONS] token; values use the same string tokens the inp parser
// accepts (parse2DOptionsLine), so the vocabularies cannot drift apart
// silently. 2D_MESH_UNITS_SI and 2D_MESH_FILE_SOURCE are gpkg-only keys.
/**
 * @brief Insert active mesh solver/output/process options as named 2D key/value rows.
 *
 * No-op without options and minimum-sized mesh. Numeric values use17 significant digits; the
 * results file is named relative to the .gpkg's folder (output_token), mesh-unit flag persists and
 * mesh-file path is provenance only. Each
 * step is checked via step_or_throw. Does not write HDF5 results or execute/validate the solver.
 * Preparation/checked step/allocation failures throw; no local transaction or rollback is started.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] folder The .gpkg's folder, which the results file name is relative to.
 */
static void write_options_2d(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id,
                             const std::string& folder) {
    if (!ctx.twod_io.options)
        return;
    const auto& o = *ctx.twod_io.options;
    const auto* authored = ctx.twod_io.authored;

    auto stmt = prepare(db, "INSERT INTO options (simulation_id, key, value) VALUES (?, ?, ?)");
    auto insert = [&](const char* key, const std::string& val) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_text(stmt.get(), 1, sim_id);
        bind_text(stmt.get(), 2, key);
        bind_text(stmt.get(), 3, val);
        step_or_throw(db, stmt.get(), "options(2D) insert failed");
    };

    insert("2D_MAX_TIMESTEP", fmt_g17(o.max_timestep));
    insert("2D_DRY_DEPTH", fmt_g17(o.dry_depth));
    insert("2D_LIMITER_EPSILON", fmt_g17(o.limiter_epsilon));
    insert("2D_COUPLING_CD", fmt_g17(o.coupling_cd));
    insert("2D_COUPLING_SYNC", fmt_g17(o.coupling_sync));
    insert("2D_RAINFALL_MODE", rainfall_mode_token(o.rainfall_mode));
    insert("2D_FLUX_DH_EPS", fmt_g17(o.flux_dh_eps));
    insert("2D_CELL_CLOSURE", o.cell_closure == twoD::CellClosure2D::VFR ? "VFR" : "FLAT");
    insert("2D_FACE_RECONSTRUCTION",
           o.face_reconstruction == twoD::FaceDepth2D::VFR_FACE ? "VFR_FACE" : "MEAN");
    insert("2D_VFR_MIN_WET_FRAC", fmt_g17(o.vfr_min_wet_frac));
    // Explicit-marcher configuration (the only 2D integrator).
    insert("2D_THETA", fmt_g17(o.theta));
    insert("2D_CFL_NUMBER",
           fmt_g17(authored ? authored->cfl_number.of(o.cfl_number) : o.cfl_number));
    insert("2D_H_MOVE", fmt_g17(o.h_move));
    insert("2D_LTS_TIERS",
           std::to_string(authored ? authored->lts_tiers.of(o.lts_tiers) : o.lts_tiers));
    insert("2D_FROUDE_MAX", fmt_g17(o.froude_max));
    insert("2D_ADVECTION", o.advection ? "YES" : "NO");
    insert("2D_COUPLING_AREA", o.coupling_area_auto ? "AUTO" : "DEFAULT");
    insert("2D_COUPLING_IN_FLOODING", o.coupling_in_flooding ? "YES" : "NO");
    if (o.coupling_law != twoD::CouplingLaw2D::ORIFICE)
        insert("2D_COUPLING_LAW", "WEIR_ORIFICE");
    if (o.coupling_head != twoD::CouplingHead2D::CELL)
        insert("2D_COUPLING_HEAD",
               o.coupling_head == twoD::CouplingHead2D::VERTEX ? "VERTEX" : "STENCIL_WET_MEAN");
    if (o.coupling_pond_mode != twoD::CouplingPondMode2D::FOOTPRINT)
        insert("2D_COUPLING_POND_MODE",
               o.coupling_pond_mode == twoD::CouplingPondMode2D::CHAMBER ? "CHAMBER" : "TRACKING");
    if (o.coupling_pond_relax > 0.0)
        insert("2D_COUPLING_POND_RELAX", fmt_g17(o.coupling_pond_relax));
    if (o.coupling_rim_band >= 0.0)
        insert("2D_COUPLING_RIM_BAND", fmt_g17(o.coupling_rim_band));
    if (o.coupling_equalize >= 0)
        insert("2D_COUPLING_EQUALIZE", o.coupling_equalize ? "YES" : "NO");
    if (o.coupling_blowout_duration != twoD::SolverOptions2D{}.coupling_blowout_duration)
        insert("2D_COUPLING_BLOWOUT_DURATION", fmt_g17(o.coupling_blowout_duration));
    if (o.coupling_coeffs != 0)
        insert("2D_COUPLING_COEFFS",
               nodecoupling2d::formatValue(NodeCoupling2DKey::COEFFS, o.coupling_coeffs));
    if (o.wind_stress)
        for (const char* k : {"WIND_STRESS", "WIND_SPEED_SERIES", "WIND_DIRECTION_SERIES",
                              "WIND_SPEED_UNITS", "WIND_DRAG", "WIND_CD", "WIND_CD_MAX",
                              "WIND_MIN_DEPTH", "WIND_AIR_DENSITY", "WIND_WATER_DENSITY"})
            if (const auto v = twoD::format2DOptionValue(o, k); !v.empty()) // an unset series
                insert((std::string("2D_") + k).c_str(), v);
    if (o.coriolis != twoD::Coriolis2D::OFF)
        insert("2D_CORIOLIS", o.coriolis == twoD::Coriolis2D::LATITUDE ? "LATITUDE" : "CONSTANT_F");
    if (o.coriolis_latitude_set)
        insert("2D_CORIOLIS_LATITUDE", fmt_g17(o.coriolis_latitude));
    if (o.coriolis_f_set)
        insert("2D_CORIOLIS_F", fmt_g17(o.coriolis_f));
    if (o.turbulence != twoD::Turbulence2D::NONE)
        insert("2D_TURBULENCE_MODEL", twoD::turbulenceName(o.turbulence));
    if (o.turbulence != twoD::Turbulence2D::NONE || o.smagorinsky_cs != .10)
        insert("2D_SMAGORINSKY_CS", fmt_g17(o.smagorinsky_cs));
    if (o.eddy_viscosity_background != 0.0)
        insert("2D_EDDY_VISCOSITY_BACKGROUND", fmt_g17(o.eddy_viscosity_background));
    if (o.turbulence == twoD::Turbulence2D::MIXING_LENGTH || o.mixing_length_coefficient != 0.5)
        insert("2D_MIXING_LENGTH_COEFFICIENT", fmt_g17(o.mixing_length_coefficient));
    if (o.reconstruction_order != 1)
        insert("2D_RECONSTRUCTION_ORDER", std::to_string(o.reconstruction_order));
    if (o.reconstruction_order == 2)
        insert("2D_ORDER2_TIME_SCHEME", o.order2_time_scheme != 0 ? "HANCOCK" : "RK2");
    if (o.lts_window_align == 0)
        insert("2D_LTS_WINDOW_ALIGN", "NO");
    if (o.flux_precision != 0)
        insert("2D_FLUX_PRECISION", "SINGLE");
    if (o.amr != 0)
        insert("2D_AMR", "DYNAMIC");
    if (o.amr_terrain_tol != 0.05)
        insert("2D_AMR_TERRAIN_TOL", fmt_g17(o.amr_terrain_tol));
    if (o.amr_terrain_ratio != 0.25)
        insert("2D_AMR_TERRAIN_RATIO", fmt_g17(o.amr_terrain_ratio));
    if (o.amr_surface_tol != 0.002)
        insert("2D_AMR_SURFACE_TOL", fmt_g17(o.amr_surface_tol));
    if (o.amr_interval != 1)
        insert("2D_AMR_INTERVAL", std::to_string(o.amr_interval));
    if (o.amr_min_level != 0)
        insert("2D_AMR_MIN_LEVEL", std::to_string(o.amr_min_level));
    insert("2D_MOMENTUM_EQUATION", o.momentum == twoD::Momentum2D::FULL_SWE ? "FULL_SWE"
                                   : o.momentum == twoD::Momentum2D::DIFFUSIVE_WAVE
                                       ? "DIFFUSIVE_WAVE"
                                       : "LOCAL_INERTIAL");
    {
        const char* backend = "AUTO";
        switch (o.backend) {
        case twoD::Backend2D::CPU:
            backend = "CPU";
            break;
        case twoD::Backend2D::OMP:
            backend = "OMP";
            break;
        case twoD::Backend2D::CUDA:
            backend = "CUDA";
            break;
        case twoD::Backend2D::HIP:
            backend = "HIP";
            break;
        case twoD::Backend2D::SYCL:
            backend = "SYCL";
            break;
        case twoD::Backend2D::METAL:
            backend = "METAL";
            break;
        case twoD::Backend2D::WEBGPU:
            backend = "WEBGPU";
            break;
        case twoD::Backend2D::AUTO:
            break;
        }
        insert("2D_BACKEND", backend);
    }
    insert("2D_REPORT_2D", o.report_2d ? "YES" : "NO");
    // Results-file size controls (same tokens as the .inp grammar).
    insert("2D_OUTPUT_PRECISION",
           o.output_precision == twoD::OutputPrecision2D::FLOAT64 ? "FLOAT64" : "FLOAT32");
    insert("2D_OUTPUT_COMPRESSION", std::to_string(o.output_compression));
    insert("2D_REPORT_2D_VARIABLES", twoD::report2d::formatMask(o.report_2d_vars));
    insert("2D_REPORT_2D_SPECIES", twoD::report2d::formatSpecies(o.report_2d_species));
    insert("2D_REPORT_2D_STEP", fmt_g17(o.report_2d_step));
    // E2 process enables (defaults written too — the reader tolerates absence).
    insert("2D_INFILTRATION", o.infiltration < 0 ? "AUTO" : (o.infiltration ? "YES" : "NO"));
    insert("2D_INFIL_DEFAULT_METHOD",
           o.infil_default_method.empty() ? "NONE" : o.infil_default_method);
    insert("2D_INFIL_DESTINATION", o.infil_destination.empty() ? "LOST" : o.infil_destination);
    insert("2D_EVAPORATION", o.evaporation == 0 ? "NO" : (o.evaporation == 2 ? "CLIMATE" : "YES"));
    insert("2D_TRANSPORT_POLLUTANTS", o.transport_pollutants ? "YES" : "NO");
    insert("2D_TRANSPORT_MSX", o.transport_msx ? "YES" : "NO");
    insert("2D_TRANSPORT_AGE", o.transport_age ? "YES" : "NO");
    insert("2D_TRANSPORT_TEMPERATURE", o.transport_temperature ? "YES" : "NO");
    // U5 — the groundwater process enable. Tri-state like 2D_INFILTRATION;
    // GW_ET is not stored here, it belongs to the [2D_AQUIFER_OPTIONS] round
    // trip (writing it in both places would double-author one setting).
    insert("2D_GROUNDWATER", o.groundwater < 0 ? "AUTO" : (o.groundwater ? "YES" : "NO"));
    // HDF5 results path — 2D outputs always go to HDF5, never gpkg tables.
    // Restored to SolverOptions2D::output_file on read so SWMMEngine::open
    // re-creates the Default2DOutputPlugin.
    if (!o.output_file.empty())
        insert("2D_OUTPUT_FILE",
               output_token(o.output_file, folder, ctx.options.write_absolute_paths));
    // Authored units flag (replaces the `;; UNITS: SI (m)` text header).
    insert("2D_MESH_UNITS_SI", o.mesh_units_si ? "YES" : "NO");
    // Provenance only. NEVER restored into SolverOptions2D::mesh_file — the
    // mesh lives in the gpkg tables, and restoring the path would make
    // SWMMEngine::open attempt a second external-file load.
    // A model read from a container has no mesh_file: it carries the source it was stored with.
    if (!o.mesh_file.empty())
        insert("2D_MESH_FILE_SOURCE", o.mesh_file);
    else if (!o.mesh_file_source.empty())
        insert("2D_MESH_FILE_SOURCE", o.mesh_file_source);
}

// Mesh geometry, topology, BCs, conveyance, and 1D-2D coupling.
// Coordinates are un-scaled back to the AUTHORED project units when
// initialize() already converted the mesh to SI (mesh_scaled_to_si), so the
// feature layers stay aligned with nodes/links and the round-trip is exact
// for pre-initialize saves.
/**
 * @brief Insert authored-unit 2D vertex/cell geometry, maps, boundary and conveyance rows.
 *
 * No-op below the minimum mesh threshold. Requires aligned valid mesh topology/attachments;
 * unscales initialized SI geometry using len_2d_to_1d and corresponding area factor. Registers
 * feature tables/extents, preserves named maps, collects pending/resolved BC/conveyance and skips
 * invalid edge references. Duplicate BC/edge rows use replace policy. Each step is checked; no
 * result time series are stored. Preparation/checked step/allocation failures throw; no local
 * transaction or rollback is started.
 *
 * @param[in,out] db Borrowed writable schema-compatible SQLite connection; caller owns transaction,
 *     prior-row cleanup and model-parent rows.
 * @param[in] ctx Borrowed coherent model with aligned dimensions, valid referenced indices and live
 *     optional twod_io attachments.
 * @param[in] sim_id Owning simulation key copied into inserted/deleted rows; existing referenced
 *     catalogues must match.
 * @param[in] srs_id GeoPackage spatial-reference integer embedded in geometry headers; coordinates
 *     are not reprojected.
 */
static void write_mesh_2d(sqlite3* db, const SimulationContext& ctx, const std::string& sim_id,
                          int srs_id) {
    if (!has_mesh_2d(ctx))
        return;
    const auto& mesh = *ctx.twod_io.mesh;
    const auto* opts = ctx.twod_io.options;

    const double f =
        (opts && opts->mesh_scaled_to_si && opts->len_2d_to_1d > 0.0) ? opts->len_2d_to_1d : 1.0;
    const double f2 = f * f;
    // Authored values where initialize() scaled the mesh: f alone does not return them exactly.
    static const twoD::AuthoredValues2D kNone;
    const auto& kept = f != 1.0 && ctx.twod_io.authored ? *ctx.twod_io.authored : kNone;
    const auto vx = [&](int i) { return kept.vx.authored(i, mesh.vx[i], f); };
    const auto vy = [&](int i) { return kept.vy.authored(i, mesh.vy[i], f); };
    const auto vz = [&](int i) { return kept.vz.authored(i, mesh.vz[i], f); };

    const int nv = mesh.n_vertices();
    const int nt = mesh.n_triangles();

    // Layer bbox from actual (authored-unit) vertex extents.
    double min_x = vx(0), max_x = min_x;
    double min_y = vy(0), max_y = min_y;
    for (int i = 1; i < nv; ++i) {
        const double x = vx(i), y = vy(i);
        min_x = std::min(min_x, x);
        max_x = std::max(max_x, x);
        min_y = std::min(min_y, y);
        max_y = std::max(max_y, y);
    }
    register_feature_table(db, "mesh_2d_vertices", "POINT", srs_id, "2D Mesh Vertices",
                           "2D surface-routing mesh vertices", min_x, min_y, max_x, max_y);
    register_feature_table(db, "mesh_2d_triangles", "POLYGON", srs_id, "2D Mesh Triangles",
                           "2D surface-routing mesh cells", min_x, min_y, max_x, max_y);

    // ---- vertices --------------------------------------------------------
    {
        auto stmt = prepare(db, "INSERT INTO mesh_2d_vertices "
                                "(simulation_id, vertex_idx, geom, x, y, z, tag) "
                                "VALUES (?,?,?,?,?,?,?)");
        for (int i = 0; i < nv; ++i) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            const double x = vx(i);
            const double y = vy(i);
            bind_text(stmt.get(), 1, sim_id);
            bind_int(stmt.get(), 2, i);
            auto geom = encode_point(x, y, srs_id);
            bind_blob(stmt.get(), 3, geom.data(), static_cast<int>(geom.size()));
            bind_double(stmt.get(), 4, x);
            bind_double(stmt.get(), 5, y);
            bind_double(stmt.get(), 6, vz(i));
            if (!mesh.vtag[i].empty())
                bind_text(stmt.get(), 7, mesh.vtag[i]);
            else
                bind_null(stmt.get(), 7);
            step_or_throw(db, stmt.get(), "mesh_2d_vertices insert failed");
        }
    }

    // Coupled-node name for a triangle/vertex: prefer the authored name,
    // fall back to the resolved index (API-built models).
    auto node_name_for = [&ctx](const std::string& name, int idx) -> std::string {
        if (!name.empty())
            return name;
        if (idx >= 0 && idx < ctx.node_names.size())
            return ctx.node_names.name_of(idx);
        return {};
    };

    // ---- triangles -------------------------------------------------------
    // Cells are triangles first, then quads; tri_idx / quad_idx are the
    // 0-based positions within each shape, and the triangle's tri_idx is
    // also its cell index.
    {
        auto stmt = prepare(db, "INSERT INTO mesh_2d_triangles "
                                "(simulation_id, tri_idx, geom, v0, v1, v2, mannings_n, tag, "
                                "bed_elev, coupled_node, init_depth, init_hgl) "
                                "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
        std::vector<double> xs(3), ys(3);
        for (int t = 0; t < nt; ++t) {
            if (mesh.cell_vertex_count(t) != 3)
                continue;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            const int v[3] = {mesh.cell_vertex(t, 0), mesh.cell_vertex(t, 1),
                              mesh.cell_vertex(t, 2)};
            bind_text(stmt.get(), 1, sim_id);
            bind_int(stmt.get(), 2, t);
            if (v[0] >= 0 && v[0] < nv && v[1] >= 0 && v[1] < nv && v[2] >= 0 && v[2] < nv) {
                for (int k = 0; k < 3; ++k) {
                    xs[static_cast<size_t>(k)] = vx(v[k]);
                    ys[static_cast<size_t>(k)] = vy(v[k]);
                }
                auto geom = encode_polygon(xs, ys, srs_id);
                bind_blob(stmt.get(), 3, geom.data(), static_cast<int>(geom.size()));
                bind_double(stmt.get(), 9, (vz(v[0]) + vz(v[1]) + vz(v[2])) / 3.0);
            } else {
                bind_null(stmt.get(), 3);
                bind_null(stmt.get(), 9);
            }
            bind_int(stmt.get(), 4, v[0]);
            bind_int(stmt.get(), 5, v[1]);
            bind_int(stmt.get(), 6, v[2]);
            bind_double(stmt.get(), 7, mesh.mannings_n[t]);
            if (!mesh.tri_tag[t].empty())
                bind_text(stmt.get(), 8, mesh.tri_tag[t]);
            else
                bind_null(stmt.get(), 8);
            const std::string cn =
                node_name_for(mesh.tri_coupled_node_name[t], mesh.tri_coupled_node[t]);
            if (!cn.empty())
                bind_text(stmt.get(), 10, cn);
            else
                bind_null(stmt.get(), 10);
            // Depth and elevation share the vertex datum: same units as z.
            bind_double(stmt.get(), 11, kept.tri_init_depth.authored(t, mesh.tri_init_depth[t], f));
            if (std::isfinite(mesh.tri_init_hgl[t]))
                bind_double(stmt.get(), 12, kept.tri_init_hgl.authored(t, mesh.tri_init_hgl[t], f));
            else
                bind_null(stmt.get(), 12);
            step_or_throw(db, stmt.get(), "mesh_2d_triangles insert failed");
        }
    }

    // ---- quads -----------------------------------------------------------
    if (mesh.n_quads() > 0) {
        auto stmt = prepare(db, "INSERT INTO mesh_2d_quads "
                                "(simulation_id, quad_idx, geom, v0, v1, v2, v3, mannings_n, tag, "
                                "bed_elev, coupled_node, init_depth, init_hgl) "
                                "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)");
        std::vector<double> xs(4), ys(4);
        int q = 0;
        for (int t = 0; t < nt; ++t) {
            if (mesh.cell_vertex_count(t) != 4)
                continue;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            const int v[4] = {mesh.cell_vertex(t, 0), mesh.cell_vertex(t, 1),
                              mesh.cell_vertex(t, 2), mesh.cell_vertex(t, 3)};
            bind_text(stmt.get(), 1, sim_id);
            bind_int(stmt.get(), 2, q++);
            bool ok = true;
            for (int k = 0; k < 4; ++k)
                ok = ok && v[k] >= 0 && v[k] < nv;
            if (ok) {
                for (int k = 0; k < 4; ++k) {
                    xs[static_cast<size_t>(k)] = vx(v[k]);
                    ys[static_cast<size_t>(k)] = vy(v[k]);
                }
                auto geom = encode_polygon(xs, ys, srs_id);
                bind_blob(stmt.get(), 3, geom.data(), static_cast<int>(geom.size()));
                bind_double(stmt.get(), 10, (vz(v[0]) + vz(v[1]) + vz(v[2]) + vz(v[3])) / 4.0);
            } else {
                bind_null(stmt.get(), 3);
                bind_null(stmt.get(), 10);
            }
            for (int k = 0; k < 4; ++k)
                bind_int(stmt.get(), 4 + k, v[k]);
            bind_double(stmt.get(), 8, mesh.mannings_n[t]);
            if (!mesh.tri_tag[t].empty())
                bind_text(stmt.get(), 9, mesh.tri_tag[t]);
            else
                bind_null(stmt.get(), 9);
            const std::string cn =
                node_name_for(mesh.tri_coupled_node_name[t], mesh.tri_coupled_node[t]);
            if (!cn.empty())
                bind_text(stmt.get(), 11, cn);
            else
                bind_null(stmt.get(), 11);
            bind_double(stmt.get(), 12, kept.tri_init_depth.authored(t, mesh.tri_init_depth[t], f));
            if (std::isfinite(mesh.tri_init_hgl[t]))
                bind_double(stmt.get(), 13, kept.tri_init_hgl.authored(t, mesh.tri_init_hgl[t], f));
            else
                bind_null(stmt.get(), 13);
            step_or_throw(db, stmt.get(), "mesh_2d_quads insert failed");
        }
    }

    // ---- coupling maps ----------------------------------------------------
    {
        auto stmt = prepare(db, "INSERT INTO mesh_2d_vertex_coupling "
                                "(simulation_id, vertex_idx, node_id, coupling_cd, coupling_area, "
                                "coupling_cd_set, coupling_area_set) VALUES (?,?,?,?,?,?,?)");
        for (int i = 0; i < nv; ++i) {
            const std::string cn =
                node_name_for(mesh.vert_coupled_node_name[i], mesh.vert_coupled_node[i]);
            if (cn.empty())
                continue;
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_int(stmt.get(), 2, i);
            bind_text(stmt.get(), 3, cn);
            bind_double(stmt.get(), 4, mesh.vert_coupling_cd[i]);
            bind_double(stmt.get(), 5,
                        kept.vert_coupling_area.authored(i, mesh.vert_coupling_area[i], f2));
            bind_int(stmt.get(), 6, mesh.vert_coupling_cd_set[i] != 0);
            bind_int(stmt.get(), 7, mesh.vert_coupling_area_set[i] != 0);
            step_or_throw(db, stmt.get(), "mesh_2d_vertex_coupling insert failed");
        }
    }
    {
        // Every row of the repeated-row form; the per-triangle arrays only
        // when no rows exist (meshes that never built them hold one explicit
        // value per triangle).
        auto stmt = prepare(db, "INSERT INTO mesh_2d_triangle_coupling "
                                "(simulation_id, tri_idx, node_id, coupling_cd, coupling_area, "
                                "coupling_cd_set, coupling_area_set) VALUES (?,?,?,?,?,?,?)");
        auto insert_row = [&](int t, const std::string& cn, double cd, double area, bool cd_set,
                              bool area_set) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_int(stmt.get(), 2, t);
            bind_text(stmt.get(), 3, cn);
            bind_double(stmt.get(), 4, cd);
            bind_double(stmt.get(), 5, area);
            bind_int(stmt.get(), 6, cd_set);
            bind_int(stmt.get(), 7, area_set);
            step_or_throw(db, stmt.get(), "mesh_2d_triangle_coupling insert failed");
        };
        if (!mesh.tri_couplings.empty()) {
            for (std::size_t k = 0; k < mesh.tri_couplings.size(); ++k) {
                const auto& row = mesh.tri_couplings[k];
                const std::string cn = node_name_for(row.node_name, row.node);
                if (cn.empty() || row.tri < 0 || row.tri >= nt)
                    continue;
                insert_row(row.tri, cn, row.cd, kept.tri_couplings_area.authored(k, row.area, f2),
                           row.cd_set, row.area_set);
            }
        } else {
            for (int t = 0; t < nt; ++t) {
                const std::string cn =
                    node_name_for(mesh.tri_coupled_node_name[t], mesh.tri_coupled_node[t]);
                if (cn.empty())
                    continue;
                insert_row(t, cn, mesh.tri_coupling_cd[t],
                           kept.tri_coupling_area.authored(t, mesh.tri_coupling_area[t], f2), true,
                           true);
            }
        }
    }

    // ---- boundary conditions ----------------------------------------------
    // Authored pending rows preferred; BoundaryData reconstruction fallback
    // (loses the group label). INSERT OR REPLACE: duplicate authored rows for
    // the same (tri, edge) are last-write-wins, matching the drain semantics.
    {
        const auto rows = twoD::collectBCRows(ctx.twod_io.pending_bc, ctx.twod_io.boundary,
                                              opts && opts->pending_rows_drained,
                                              opts ? opts->bc_flow_to_si_applied : 1.0);
        if (!rows.empty()) {
            auto stmt =
                prepare(db, "INSERT OR REPLACE INTO mesh_2d_boundary_conditions "
                            "(simulation_id, tri_idx, edge, bc_type, param1, ref_name, bc_group) "
                            "VALUES (?,?,?,?,?,?,?)");
            for (const auto& r : rows) {
                // Defensive: rows the initialize() drain would silently skip
                // must not abort the save via an FK violation.
                if (r.tri < 0 || r.tri >= nt || r.edge < 0 ||
                    r.edge >= mesh.cell_vertex_count(r.tri))
                    continue;
                sqlite3_reset(stmt.get());
                sqlite3_clear_bindings(stmt.get());
                bind_text(stmt.get(), 1, sim_id);
                bind_int(stmt.get(), 2, r.tri);
                bind_int(stmt.get(), 3, r.edge);
                bind_text(stmt.get(), 4, bc_type_token(r));
                if (r.name.empty())
                    bind_double(stmt.get(), 5, r.param1);
                else
                    bind_null(stmt.get(), 5);
                if (!r.name.empty())
                    bind_text(stmt.get(), 6, r.name);
                else
                    bind_null(stmt.get(), 6);
                if (!r.group.empty())
                    bind_text(stmt.get(), 7, r.group);
                else
                    bind_null(stmt.get(), 7);
                step_or_throw(db, stmt.get(), "mesh_2d_boundary_conditions insert failed");
            }
        }
    }

    // ---- edge conveyance ----------------------------------------------------
    {
        const auto rows = twoD::collectConveyanceRows(ctx.twod_io.pending_ec, &mesh,
                                                      opts && opts->pending_rows_drained);
        if (!rows.empty()) {
            auto stmt = prepare(db, "INSERT OR REPLACE INTO mesh_2d_edge_conveyance "
                                    "(simulation_id, v_from, v_to, conveyance) VALUES (?,?,?,?)");
            for (const auto& r : rows) {
                if (r.v_from < 0 || r.v_from >= nv || r.v_to < 0 || r.v_to >= nv ||
                    r.v_from == r.v_to)
                    continue;
                sqlite3_reset(stmt.get());
                sqlite3_clear_bindings(stmt.get());
                bind_text(stmt.get(), 1, sim_id);
                bind_int(stmt.get(), 2, std::min(r.v_from, r.v_to));
                bind_int(stmt.get(), 3, std::max(r.v_from, r.v_to));
                bind_double(stmt.get(), 4, r.conveyance);
                step_or_throw(db, stmt.get(), "mesh_2d_edge_conveyance insert failed");
            }
        }
    }

    // ---- refinement tree (AMR A2') ------------------------------------------
    if (mesh.has_refinement()) {
        auto stmt = prepare(db, "INSERT INTO mesh_2d_refinement "
                                "(simulation_id, row_idx, kind, node, v1, v2, v3) "
                                "VALUES (?,?,?,?,?,?,?)");
        int row = 0;
        const auto put = [&](const std::string& kind, int node, int v1, int v2, int v3) {
            sqlite3_reset(stmt.get());
            sqlite3_clear_bindings(stmt.get());
            bind_text(stmt.get(), 1, sim_id);
            bind_int(stmt.get(), 2, row++);
            bind_text(stmt.get(), 3, kind);
            if (node < 0)
                sqlite3_bind_null(stmt.get(), 4);
            else
                bind_int(stmt.get(), 4, node);
            bind_int(stmt.get(), 5, v1);
            bind_int(stmt.get(), 6, v2);
            bind_int(stmt.get(), 7, v3);
            step_or_throw(db, stmt.get(), "mesh_2d_refinement insert failed");
        };
        const auto& b = mesh.refine_base;
        for (std::size_t i = 0; i + 2 < b.size(); i += 3)
            put("BASE", -1, b[i], b[i + 1], b[i + 2]);
        const auto& s = mesh.refine_split;
        for (std::size_t i = 0; i + 3 < s.size(); i += 4)
            put("SPLIT", s[i], s[i + 1], s[i + 2], s[i + 3]);
    }
}

// ============================================================================
// Public API
// ============================================================================

/**
 * @brief Add a partition's `simulations` row unless it has one.
 * @details Hot start slots and climate rows reference their simulations row, so it must exist
 *          inside the model's write transaction. A saved project model is marked 'model' and is
 *          not listed as a run; a run's writer marks its own row.
 */
static void ensure_simulation_row(sqlite3* db, const std::string& simulation_id) {
    auto parent = prepare(db, "INSERT INTO simulations "
                              "(simulation_id, name, created_at, engine_version, status) "
                              "VALUES (?, ?, strftime('%Y-%m-%dT%H:%M:%SZ','now'), ?, 'model') "
                              "ON CONFLICT(simulation_id) DO NOTHING");
    bind_text(parent.get(), 1, simulation_id);
    bind_text(parent.get(), 2, simulation_id);
    bind_text(parent.get(), 3, OPENSWMM_VERSION_FULL);
    checked_model_step(db, parent.get());
}

/// True when a partition holds a saved model: every save writes the model's options.
static bool holds_model(sqlite3* db, const std::string& simulation_id) {
    auto stmt = prepare(db, "SELECT 1 FROM options WHERE simulation_id = ? LIMIT 1");
    bind_text(stmt.get(), 1, simulation_id);
    return sqlite3_step(stmt.get()) == SQLITE_ROW;
}

/// The partition a save into a partition that holds a model writes first, inside its transaction.
static constexpr const char* kSavePartition = "save:staging";

static void write_partition(sqlite3* db, const SimulationContext& ctx,
                            const std::string& simulation_id, int srs_id,
                            const std::string& container, const external_inputs::Bundle& inputs);

/// write_model() into @p db, with the paths stored as they are in the GeoPackage @p container.
static void write_model_for(sqlite3* db, const SimulationContext& ctx,
                            const std::string& simulation_id, int srs_id,
                            const std::string& container, std::vector<std::string>* warnings) {
    // The .gpkg is the engine's CANONICAL store: values are persisted in
    // internal units (feet/cfs/ft³) exactly as the engine holds them after
    // open, NO display conversion. The read path sets ctx.gpkg_units_internal
    // and resolve_cross_references then SKIPS convert_inputs_to_internal, so the
    // round-trip is bit-for-bit identical for every unit system (a display-unit
    // store would lose ULPs to the non-invertible ×0.3048 / ×(1/0.3048) on
    // metric models and also re-trigger the GUI metric-save ×3.2808 inflation).
    // The ONLY display-unit fields written are the link cross-section RAW
    // geom1-4 (ctx-native display, like the .inp); the reader converts those.

    // Fail-fast 2D-coupling FK validation, BEFORE opening the transaction.
    // A coupling that names a node no node row will materialize trips the
    // mesh_2d_*_coupling → nodes(node_id) foreign key mid-write. Recovering from
    // that relies on the RAII Transaction rolling the partial write back, which
    // is fragile on Windows: a constraint-aborted statement unwinding blocks the
    // ROLLBACK (see GpkgUtils.hpp Transaction), leaving a partially-written
    // .gpkg (test_engine_geopackage_mesh2d saw 3 nodes/4 vertices/60 options).
    // Validating up front throws with NOTHING written, so the atomic-write
    // guarantee holds identically on every platform without depending on the
    // rollback. The FK + Transaction rollback remain as defense in depth.
    if (has_mesh_2d(ctx)) {
        const auto& m = *ctx.twod_io.mesh;
        auto coupled_name = [&ctx](const std::string& name, int idx) -> std::string {
            if (!name.empty())
                return name; // mirrors node_name_for
            if (idx >= 0 && idx < ctx.node_names.size())
                return ctx.node_names.name_of(idx);
            return {};
        };
        auto require_node = [&ctx](const std::string& cn, const char* what, int k) {
            if (!cn.empty() && ctx.node_names.find(cn) < 0)
                throw GpkgError("2D coupling references unknown node \"" + cn + "\" (" + what +
                                    " " + std::to_string(k) + ")",
                                SQLITE_CONSTRAINT);
        };
        for (int i = 0; i < m.n_vertices(); ++i)
            require_node(coupled_name(m.vert_coupled_node_name[i], m.vert_coupled_node[i]),
                         "vertex", i);
        for (int t = 0; t < m.n_triangles(); ++t)
            require_node(coupled_name(m.tri_coupled_node_name[t], m.tri_coupled_node[t]),
                         "triangle", t);
    }

    // The model's input files, read before anything is written, so a file that cannot be read
    // fails the save with the container unchanged.
    const auto inputs =
        external_inputs::collect(ctx, container.empty() ? ctx.inp_file_path : container);
    if (warnings)
        warnings->insert(warnings->end(), inputs.missing.begin(), inputs.missing.end());

    Transaction txn(db);
    // Replace this simulation's authored rows as one transaction. Other runs,
    // observations and saved states remain in the container. Deferred FK checks
    // permit replacement of cross-referenced registries without partial updates.
    exec(db, "PRAGMA defer_foreign_keys=ON");
    // A partition that holds a model is written beside it and brought in line row by row, so
    // a row that stays keeps its fid: GIS clients know features by it (plan: Engine integration,
    // item 5). A partition that holds none is written directly.
    // Rows written to another partition are no edit of the working copy: the edit record's
    // triggers are left out of them (ScenarioDirty.hpp).
    if (simulation_id != kSavePartition && holds_model(db, simulation_id)) {
        auto triggers = scn::pauseDirtyTriggers(db);
        write_partition(db, ctx, kSavePartition, srs_id, container, inputs);
        ensure_simulation_row(db, simulation_id);
        scn::resumeDirtyTriggers(db, triggers);
        scn::syncPartition(db, kSavePartition, simulation_id);
        triggers = scn::pauseDirtyTriggers(db);
        scn::clearPartition(db, kSavePartition);
        auto staging = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?");
        bind_text(staging.get(), 1, kSavePartition);
        checked_model_step(db, staging.get());
        scn::resumeDirtyTriggers(db, triggers);
    } else if (simulation_id != scn::kWorkingCopy) {
        const auto triggers = scn::pauseDirtyTriggers(db);
        write_partition(db, ctx, simulation_id, srs_id, container, inputs);
        scn::resumeDirtyTriggers(db, triggers);
    } else {
        write_partition(db, ctx, simulation_id, srs_id, container, inputs);
    }
    txn.commit();
}

void write_model(sqlite3* db, const SimulationContext& ctx, const std::string& simulation_id,
                 int srs_id, std::vector<std::string>* warnings) {
    const char* file = sqlite3_db_filename(db, "main");
    write_model_for(db, ctx, simulation_id, srs_id, file ? file : "", warnings);
}

DbPtr stage_model(const SimulationContext& ctx, const std::string& container,
                  const std::string& simulation_id) {
    // An unnamed database lives in the page cache and spills to a private file SQLite deletes.
    auto db = open_database("");
    exec(db.get(), "PRAGMA cache_size=-262144"); // KiB
    create_schema(db.get());
    exec(db.get(), "PRAGMA journal_mode=MEMORY"); // write_external_content rolls back savepoints
    exec(db.get(), "PRAGMA synchronous=OFF");
    write_model_for(db.get(), ctx, simulation_id, 0, container, nullptr);
    return db;
}

/**
 * @brief Write the model into one partition, replacing what the partition held.
 * @param[in] db Open database inside the model's write transaction, foreign keys deferred.
 * @param[in] ctx The model.
 * @param[in] simulation_id The partition.
 * @param[in] srs_id SRS ID of the geometry.
 * @param[in] container Path of the .gpkg the rows are for; the files the model writes are named
 *     relative to its folder.
 * @param[in] inputs The model's input files, read before the transaction.
 */
static void write_partition(sqlite3* db, const SimulationContext& ctx,
                            const std::string& simulation_id, int srs_id,
                            const std::string& container, const external_inputs::Bundle& inputs) {
    const std::string folder = container.empty() ? std::string() : io::parentDir(container);
    for (const char* table : {"options",
                              "nodes",
                              "storages",
                              "storage_polygons",
                              "outfalls",
                              "dividers",
                              "links",
                              "conduits",
                              "pumps",
                              "orifices",
                              "weirs",
                              "outlets",
                              "subcatchments",
                              "rain_gages",
                              "node_links",
                              "subcatch_routing",
                              "curves",
                              "input_timeseries",
                              "patterns",
                              "inflows",
                              "dwf_inflows",
                              "control_rules",
                              "evaporation",
                              "climate_settings",
                              "snowpacks",
                              "adjustments",
                              "subcatch_adjustments",
                              "pollutants",
                              "landuses",
                              "buildup",
                              "washoff",
                              "subcatch_coverages",
                              "subcatch_loadings",
                              "lid_controls",
                              "lid_node_layers",
                              "lid_layer_treatment",
                              "lid_nodes",
                              "lid_richards_options",
                              "lid_richards_materials",
                              "lid_node_outlets",
                              "lid_usage",
                              "rdii_assignments",
                              "unit_hydrographs",
                              "rdii_decay",
                              "treatment",
                              "transects",
                              "streets",
                              "inlets",
                              "inlet_usage",
                              "raingage_data",
                              "climate_data",
                              "hotstart_slots",
                              "routing_interface_node",
                              "routing_interface_subcatch",
                              "routing_interface_gage",
                              "routing_interface_node_pollutants",
                              "mesh_2d_vertices",
                              "mesh_2d_triangles",
                              "mesh_2d_quads",
                              "mesh_2d_boundary_conditions",
                              "mesh_2d_edge_conveyance",
                              "mesh_2d_refinement",
                              "mesh_2d_vertex_coupling",
                              "node_2d_coupling",
                              "mesh_2d_triangle_coupling",
                              "surface_ownership_2d_input"}) {
        auto remove = prepare(db, std::string("DELETE FROM ") + table + " WHERE simulation_id=?");
        bind_text(remove.get(), 1, simulation_id);
        checked_model_step(db, remove.get());
    }
    ensure_simulation_row(db, simulation_id);

    // Register CRS and feature tables
    const auto& sp = ctx.spatial;
    register_feature_table(db, "nodes", "POINT", srs_id, "Network Nodes",
                           "Junctions, outfalls, dividers, storage units", sp.map_x1, sp.map_y1,
                           sp.map_x2, sp.map_y2);
    register_feature_table(db, "links", "LINESTRING", srs_id, "Network Links",
                           "Conduits, pumps, orifices, weirs, outlets", sp.map_x1, sp.map_y1,
                           sp.map_x2, sp.map_y2);
    register_feature_table(db, "subcatchments", "MULTIPOLYGON", srs_id, "Subcatchments",
                           "Subcatchment areas", sp.map_x1, sp.map_y1, sp.map_x2, sp.map_y2);
    register_feature_table(db, "storage_polygons", "MULTIPOLYGON", srs_id, "Storage Footprints",
                           "Storage unit footprints", sp.map_x1, sp.map_y1, sp.map_x2, sp.map_y2);
    register_feature_table(db, "rain_gages", "POINT", srs_id, "Rain Gages",
                           "Rainfall measurement stations", sp.map_x1, sp.map_y1, sp.map_x2,
                           sp.map_y2);
    register_current_views(db, srs_id, sp.map_x1, sp.map_y1, sp.map_x2, sp.map_y2);

    populate_default_variables(db);

    // Write all sections
    write_options(db, ctx, simulation_id);
    write_nodes(db, ctx, simulation_id, srs_id);
    write_storage_polygons(db, ctx, simulation_id, srs_id);
    write_links(db, ctx, simulation_id, srs_id);
    write_subcatchments(db, ctx, simulation_id, srs_id);
    write_rain_gages(db, ctx, simulation_id, srs_id);
    write_topology(db, ctx, simulation_id);
    write_curves(db, ctx, simulation_id);
    write_timeseries(db, ctx, simulation_id);
    write_pollutants(db, ctx, simulation_id);
    // Iteration 4 — quality tables (previously .gpkg-lossy).
    write_landuses(db, ctx, simulation_id);
    write_buildup_washoff(db, ctx, simulation_id);
    write_subcatch_coverages(db, ctx, simulation_id);
    write_subcatch_loadings(db, ctx, simulation_id);
    write_patterns(db, ctx, simulation_id);
    write_evaporation(db, ctx, simulation_id);
    write_climate_settings(db, ctx, simulation_id, container);
    write_snowpacks(db, ctx, simulation_id);
    write_adjustments(db, ctx, simulation_id);
    write_lid_controls(db, ctx, simulation_id);
    write_lid_usage(db, ctx, simulation_id, folder);
    write_lid_nodes(db, ctx, simulation_id);
    write_rdii(db, ctx, simulation_id);
    write_treatment(db, ctx, simulation_id);
    write_inflows(db, ctx, simulation_id);
    write_dwf(db, ctx, simulation_id);
    write_transects(db, ctx, simulation_id);
    write_streets(db, ctx, simulation_id);
    write_inlets(db, ctx, simulation_id);
    write_inlet_usage(db, ctx, simulation_id);
    write_node_coupling_2d(db, ctx, simulation_id);
    write_controls(db, ctx, simulation_id);

    // Part E — 2D mesh model definition + solver options. No-ops when the
    // engine has no 2D module (ctx.twod_io pointers null) or no mesh is
    // loaded. Runs after write_nodes so the coupling-table FKs to
    // nodes(simulation_id, node_id) can resolve. 2D RESULTS are not written
    // here — they always stream to the HDF5 file named by 2D_OUTPUT_FILE.
    write_options_2d(db, ctx, simulation_id, folder);
    write_mesh_2d(db, ctx, simulation_id, srs_id);
    // Preserve the reviewed records together with their receiving aquifer.
    // Older files without this optional table retain their existing path.
    {
        auto remove = prepare(db, "DELETE FROM surface_ownership_2d_input WHERE simulation_id=?");
        bind_text(remove.get(), 1, simulation_id);
        if (sqlite3_step(remove.get()) != SQLITE_DONE)
            throw GpkgError(sqlite3_errmsg(db));
#ifdef OPENSWMM_HAS_2D
        if (ctx.twod_io.aquifer &&
            (!ctx.twod_io.aquifer->empty() || !ctx.twod_io.aquifer->boundaries.empty() ||
             (ctx.twod_io.gw && !ctx.twod_io.gw->empty()))) {
            std::string sections;
            const std::vector<std::string> empty;
            twoD::writeSubsurfaceSections(
                *ctx.twod_io.aquifer,
                ctx.twod_io.aquifer_nodes ? *ctx.twod_io.aquifer_nodes : empty,
                ctx.twod_io.aquifer_links ? *ctx.twod_io.aquifer_links : empty, sections, true);
            sections += inp_writer::groundwaterSections(ctx);
            if (!ctx.reactions.subsurface_laws.empty())
                sections += transport::serializeReactionSystem(ctx);
            auto insert = prepare(db, "INSERT INTO surface_ownership_2d_input VALUES (?,?)");
            bind_text(insert.get(), 1, simulation_id);
            bind_text(insert.get(), 2, sections);
            if (sqlite3_step(insert.get()) != SQLITE_DONE)
                throw GpkgError(sqlite3_errmsg(db));
        }
#endif
    }

    // Slice IO-7 — fan out every external-file reference (timeseries
    // FILE, raingage FILE, climate FILE, [FILES] routing/hotstart) into
    // the Part D content tables created in IO-5, as a queryable copy of
    // the input files stored below.
    write_external_content(db, ctx, simulation_id);

    write_model_supplement(db, ctx, simulation_id);
    write_external_inputs(db, simulation_id, inputs);
}

int write_to_file(const std::string& path, const SimulationContext& ctx,
                  const std::string& simulation_id) {
    try {
        auto db = open_database(path);
        create_schema(db.get());
        write_model(db.get(), ctx, simulation_id);
        return 0;
    } catch (const std::exception&) {
        return -1;
    }
}

} // namespace openswmm::gpkg
