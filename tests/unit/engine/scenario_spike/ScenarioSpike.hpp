// SPDX-License-Identifier: Apache-2.0
/**
 * @file      ScenarioSpike.hpp
 * @brief     Phase 0 prototype of scenario provenance: natural-key registry, canonical object
 *            hashes, Merkle model hash, snapshot commit and compare.
 *
 * Test-only. Nothing in the engine links this library. It works on an open SQLite connection to
 * a project GeoPackage and needs only SQLite and the engine's SHA-256.
 *
 * Plan: plans/SCENARIO_PROVENANCE_PLAN_2026-12-17.md, "Canonical model hash" and "Change capture".
 */
#pragma once

#include <sqlite3.h>

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::scn_spike {

/// How one model table maps to model objects.
struct TableSpec {
    const char* table;     ///< Physical table name.
    const char* source;    ///< Table name or "(subquery) AS x" the rows are read from.
    const char* kind_expr; ///< SQL expression giving the object kind of a row.
    const char* id_expr;   ///< SQL expression giving the object ID of a row.
    const char* order_by;  ///< Row order within one object: the sub-key, or the authored order.
    const char* exclude; ///< Comma-separated columns left out of the row text (the ID, positions).
    const char* compare; ///< "columns", "rows" (keyed rows), "ordered" (ordered child), "text".
    const char* in_plan; ///< "yes" when the plan's registry classifies the table, else "no".
    bool feature;        ///< True when the geom column is the object's geometry.
};

/// The natural-key registry: every table that holds model input.
const std::vector<TableSpec>& registry();

/// Tables keyed by simulation_id that hold run output, not model input.
const std::vector<std::string>& runOutputTables();

/// One object's hashes.
struct ObjectHash {
    std::string geom; ///< SHA-256 of the WKB payloads; empty when the object has no geometry.
    std::string attr; ///< SHA-256 over the object's rows in every table that describes it.
};

/// (kind, id) to hashes, in leaf order.
using ObjectHashes = std::map<std::pair<std::string, std::string>, ObjectHash>;

struct HashOptions {
    bool mesh_geometry = false; ///< Also hash the derived geom copies of the 2D mesh tables.
    // Candidate rules beyond the plan's, off by default; the round trip reports their effect.
    bool sort_section_lines = false;      ///< Hash a text section as its sorted lines.
    bool empty_geometry_is_none = false;  ///< An empty geometry counts as no geometry.
    bool skip_provenance_options = false; ///< Leave out option keys the reader never restores.
    /// When set, the canonical text of this (kind, id) is appended to capture_text.
    std::pair<std::string, std::string> capture;
    std::string* capture_text = nullptr;
};

/// Hash every object of one partition.
ObjectHashes hashPartition(sqlite3* db, const std::string& simulation_id,
                           const HashOptions& options = {});

/// Merkle root over the sorted object leaves (the openswmm.mcp ledger construction, unsalted).
std::string modelHash(const ObjectHashes& objects);

struct CommitResult {
    std::string snapshot_id; ///< "m:" + model hash.
    std::string model_hash;
    bool reused = false; ///< True when the snapshot already existed and no row was written.
    long long rows = 0;  ///< Model rows copied.
    int objects = 0;
};

/// Create the two provenance tables the prototype needs (plan DDL, verbatim).
void createSpikeSchema(sqlite3* db);

/// Copy the partition into its content-addressed snapshot, in one transaction.
/// @param id_hex Hash characters kept in the snapshot ID. The plan's "m:<model_hash>" is 64;
///     a shorter ID is a storage experiment (the full hash stays in prov_snapshots.model_hash).
CommitResult commit(sqlite3* db, const std::string& simulation_id = "default", int id_hex = 64);

/// One change, shaped like a prov_changes row.
struct Change {
    std::string kind, id, change; ///< change: added, removed, modified, moved, renamed.
    std::string table, column, old_value, new_value, renamed_from;
};

/// Compare two partitions: object hashes first, then a column drill-down of modified objects.
std::vector<Change> compare(sqlite3* db, const std::string& from_id, const std::string& to_id);

/// Storage experiment, off by default: leave the queryable copies of input files (rainfall,
/// climate and routing-interface records, which a version-2 model never reads back) out of the
/// hash and out of snapshots. Their bytes stay covered through external_input_files.
void setSkipContentCopies(bool skip);

/// Tables with a simulation_id column that neither the registry nor runOutputTables() names.
std::vector<std::string> unclassifiedTables(sqlite3* db);

/// Run one statement; throws std::runtime_error with SQLite's message on failure.
void exec(sqlite3* db, const std::string& sql);

} // namespace openswmm::scn_spike
