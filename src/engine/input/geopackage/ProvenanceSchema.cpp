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
 * @file      ProvenanceSchema.cpp
 * @brief     DDL implementation for the scenario provenance tables.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ProvenanceSchema.hpp"
#include "GpkgUtils.hpp"
#include "ScenarioDirty.hpp"

namespace openswmm::gpkg {

// The GeoPackage extensions registry (OGC 12-128r18, table 27). Its key cannot keep two
// file-wide rows of one extension apart, because NULLs are distinct in a UNIQUE constraint, so
// rows are inserted only when absent.
static const char GPKG_EXTENSIONS_DDL[] = R"SQL(
CREATE TABLE IF NOT EXISTS gpkg_extensions (
    table_name      TEXT,
    column_name     TEXT,
    extension_name  TEXT NOT NULL,
    definition      TEXT NOT NULL,
    scope           TEXT NOT NULL,
    CONSTRAINT ge_tce UNIQUE (table_name, column_name, extension_name)
);
)SQL";

static const char PROVENANCE_DDL[] = R"SQL(
-- One row per stored model state, shared by revisions and runs
CREATE TABLE IF NOT EXISTS prov_snapshots (
  snapshot_id    TEXT PRIMARY KEY,        -- 'm:' || model_hash; the simulation_id of its rows
  model_hash     TEXT NOT NULL UNIQUE,    -- Merkle root over per-object hashes
  schema_version TEXT NOT NULL,
  hash_version   INTEGER NOT NULL,        -- version of the canonical hash rules
  engine_version TEXT NOT NULL,
  object_count   INTEGER NOT NULL,
  created_at     TEXT NOT NULL
);

-- Per-object hashes: equal hashes let compare skip an object. Each is the 32 bytes of a SHA-256;
-- rows written before schema 1.4.0 hold its 64 hex digits as text.
CREATE TABLE IF NOT EXISTS prov_object_hashes (
  snapshot_id TEXT NOT NULL REFERENCES prov_snapshots(snapshot_id) ON DELETE CASCADE,
  object_kind TEXT NOT NULL,   -- node, link, subcatch, gage, curve, timeseries, pattern,
                               -- option, rule, section, input_file, mesh, ...
  object_id   TEXT NOT NULL,
  geom_hash   BLOB,            -- hash of the WKB payload; NULL when non-spatial
  attr_hash   BLOB NOT NULL,   -- canonical attributes across all of the object's tables
  PRIMARY KEY (snapshot_id, object_kind, object_id)
) WITHOUT ROWID;

-- A model table a snapshot shares with an earlier one: its rows are those of held_by, which
-- holds them itself. A table with no row here is held by the snapshot itself.
CREATE TABLE IF NOT EXISTS prov_snapshot_tables (
  snapshot_id TEXT NOT NULL REFERENCES prov_snapshots(snapshot_id) ON DELETE CASCADE,
  table_name  TEXT NOT NULL,
  held_by     TEXT NOT NULL REFERENCES prov_snapshots(snapshot_id),
  PRIMARY KEY (snapshot_id, table_name)
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS prov_revisions (
  revision_id   TEXT PRIMARY KEY,  -- sha256(model_hash, parents, author, message, created_at)
  snapshot_id   TEXT NOT NULL REFERENCES prov_snapshots(snapshot_id),
  kind          TEXT NOT NULL DEFAULT 'edit'
                CHECK (kind IN ('import','edit','merge','revert','patch','rebase','run-snapshot')),
  message       TEXT,
  author        TEXT NOT NULL,     -- the person responsible
  agent_session TEXT,              -- script or AI agent acting for the author, if any
  app           TEXT,              -- e.g. 'SWMMVis 6.0.0', 'openswmm 6.0.0', 'openswmm.mcp'
  created_at    TEXT NOT NULL,
  rebased_from  TEXT REFERENCES prov_revisions(revision_id)  -- the head a rebased head replaces
);

CREATE TABLE IF NOT EXISTS prov_revision_parents (
  revision_id TEXT NOT NULL REFERENCES prov_revisions(revision_id) ON DELETE CASCADE,
  ordinal     INTEGER NOT NULL,    -- 0 = the scenario this revision continues
  parent_id   TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  PRIMARY KEY (revision_id, ordinal)
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS prov_refs (
  name        TEXT PRIMARY KEY,
  kind        TEXT NOT NULL CHECK (kind IN ('scenario','milestone')),
  revision_id TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  description TEXT,
  created_at  TEXT NOT NULL,
  updated_at  TEXT NOT NULL
);

-- Singleton: what the working copy is based on
CREATE TABLE IF NOT EXISTS prov_head (
  id               INTEGER PRIMARY KEY CHECK (id = 1),
  scenario         TEXT REFERENCES prov_refs(name),        -- NULL = detached
  base_revision_id TEXT REFERENCES prov_revisions(revision_id),
  base_model_hash  TEXT                                    -- cheap dirty check
);

-- Materialized compare of a revision against each parent; drives the map overlay
CREATE TABLE IF NOT EXISTS prov_changes (
  revision_id  TEXT NOT NULL,
  parent_id    TEXT NOT NULL,
  seq          INTEGER NOT NULL,
  object_kind  TEXT NOT NULL,
  object_id    TEXT NOT NULL,
  change       TEXT NOT NULL
               CHECK (change IN ('added','removed','modified','moved','renamed')),
  table_name   TEXT,
  column_name  TEXT,               -- NULL for whole-object changes
  old_value    TEXT,
  new_value    TEXT,
  renamed_from TEXT,
  min_x REAL, min_y REAL, max_x REAL, max_y REAL,  -- extent for zoom-to and overlay
  PRIMARY KEY (revision_id, parent_id, seq)
) WITHOUT ROWID;

-- Intent journal: SWMMVis undo commands, Python calls, MCP tool calls
CREATE TABLE IF NOT EXISTS prov_journal (
  session_id    TEXT NOT NULL,
  seq           INTEGER NOT NULL,
  at            TEXT NOT NULL,
  actor         TEXT NOT NULL,
  agent_session TEXT,
  description   TEXT NOT NULL,     -- QUndoCommand::text(), or tool name and arguments
  object_refs   TEXT,              -- JSON array of {kind, id}
  undone        INTEGER NOT NULL DEFAULT 0,
  revision_id   TEXT,              -- set when the edit is committed
  PRIMARY KEY (session_id, seq)
) WITHOUT ROWID;

-- Patches applied to this project, so a second apply is a no-op
CREATE TABLE IF NOT EXISTS prov_applied_patches (
  patch_id        TEXT NOT NULL,
  revision_id     TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  source_project  TEXT,
  source_revision TEXT,
  title           TEXT,
  applied_at      TEXT NOT NULL,
  applied         INTEGER NOT NULL,  -- changes written
  skipped         INTEGER NOT NULL,  -- already present
  resolved        INTEGER NOT NULL,  -- conflicts the user resolved
  PRIMARY KEY (patch_id, revision_id)
) WITHOUT ROWID;

-- Every move of a scenario or milestone pointer, so a whole update can be undone
CREATE TABLE IF NOT EXISTS prov_ref_moves (
  batch_id      TEXT NOT NULL,
  name          TEXT NOT NULL REFERENCES prov_refs(name),
  from_revision TEXT,
  to_revision   TEXT NOT NULL,
  at            TEXT NOT NULL,
  actor         TEXT NOT NULL,
  PRIMARY KEY (batch_id, name)
) WITHOUT ROWID;

-- A merge in progress: at most one, kept in the file between calls (owner decision Q3-1,
-- 2026-12-20). merged_hash is set once the combined model is in the working copy and loads.
CREATE TABLE IF NOT EXISTS prov_merge (
  id                INTEGER PRIMARY KEY CHECK (id = 1),
  ours_revision     TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  theirs_revision   TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  ancestor_revision TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  started_at        TEXT NOT NULL,
  actor             TEXT NOT NULL,
  merged_hash       TEXT
);

-- The merge's conflicts and the answers given so far
CREATE TABLE IF NOT EXISTS prov_merge_conflicts (
  seq            INTEGER PRIMARY KEY,
  object_kind    TEXT NOT NULL,
  object_id      TEXT NOT NULL,
  table_name     TEXT,
  column_name    TEXT,
  row_key        TEXT,
  ancestor_value TEXT,
  ours_value     TEXT,
  theirs_value   TEXT,
  reason         TEXT NOT NULL,
  choice         TEXT CHECK (choice IN ('ours','theirs','value')),  -- NULL while open
  value          TEXT
);

-- Content a client keeps with a revision, one per kind, such as SWMMVis's map view (owner
-- decision Q3-6, 2026-12-21). It is not part of the model: no hash covers it.
CREATE TABLE IF NOT EXISTS prov_attachments (
  revision_id TEXT NOT NULL REFERENCES prov_revisions(revision_id),
  kind        TEXT NOT NULL,
  content     TEXT NOT NULL,
  created_at  TEXT NOT NULL,
  actor       TEXT NOT NULL,
  PRIMARY KEY (revision_id, kind)
) WITHOUT ROWID;

-- The live edit record (phase 4, E22): the working-copy objects whose rows changed since the
-- record was cleared, written by triggers on the model tables (ScenarioDirty.hpp). A hint for
-- status; the hashes are the truth. object_id '*' stands for every object of the kind.
CREATE TABLE IF NOT EXISTS prov_dirty (
  object_kind TEXT NOT NULL,
  object_id   TEXT NOT NULL,
  table_name  TEXT NOT NULL,
  change      TEXT NOT NULL CHECK (change IN ('insert','update','delete')),
  first_at    TEXT NOT NULL,
  PRIMARY KEY (object_kind, object_id, table_name)
) WITHOUT ROWID;
)SQL";

/// Register the engine's two extensions on the provenance tables (the prov_ tables, which the
/// history module alone writes) unless they are registered there already. The rows name tables,
/// not the whole file (#410): GDAL warns about a whole-file extension it does not know each time
/// it opens the file for update, as QGIS does, but checks a table's extensions only when that
/// table is opened. So the model layers open without a warning, and a GIS user who opens a
/// provenance table to edit it is warned off. The scope is write-only: a reader that does not
/// know the extensions still reads the file safely (owner decision at gate G1, 2026-12-19). The
/// whole-file rows earlier builds wrote are removed. The schema version sits on prov_snapshots,
/// which records it with each snapshot too.
static void register_extensions(sqlite3* db) {
    exec(db, "DELETE FROM gpkg_extensions WHERE table_name IS NULL AND extension_name IN "
             "('openswmm_provenance', 'openswmm_schema_version')");
    auto tables = prepare(db, "INSERT INTO gpkg_extensions "
                              "(table_name, column_name, extension_name, definition, scope) "
                              "SELECT name, NULL, 'openswmm_provenance', ?1, 'write-only' "
                              "FROM sqlite_master WHERE type = 'table' "
                              "AND name LIKE 'prov\\_%' ESCAPE '\\' AND name NOT IN "
                              "(SELECT table_name FROM gpkg_extensions WHERE extension_name = "
                              "'openswmm_provenance' AND table_name IS NOT NULL) ORDER BY name");
    bind_text(tables.get(), 1, "https://hydrocouple.org/openswmm/gpkg/provenance/1");
    checked_model_step(db, tables.get());
    auto version = prepare(db, "INSERT INTO gpkg_extensions "
                               "(table_name, column_name, extension_name, definition, scope) "
                               "SELECT 'prov_snapshots', NULL, 'openswmm_schema_version', ?1, "
                               "'write-only' WHERE NOT EXISTS (SELECT 1 FROM gpkg_extensions "
                               "WHERE extension_name = 'openswmm_schema_version')");
    bind_text(version.get(), 1, kSchemaVersion);
    checked_model_step(db, version.get());
}

void create_provenance_schema(sqlite3* db) {
    exec(db, GPKG_EXTENSIONS_DDL);
    bool had_record = false;
    {
        auto record = prepare(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND "
                                  "name = 'prov_dirty'");
        had_record = sqlite3_step(record.get()) == SQLITE_ROW;
    }
    exec(db, PROVENANCE_DDL);

    // Runs: additive columns. A NULL model_snapshot means the run holds its own model copy,
    // as every run of an older file does. inp_hash keeps its meaning (SHA-256 of the .inp
    // file a run started from); model_hash carries the canonical model hash. author,
    // agent_session and app name who started the run, as prov_revisions names who made a
    // revision (owner decision at gate G1, 2026-12-19); NULL when the caller named no one.
    // controller_* name what drove the run (#399); NULL when the caller named nothing.
    // results_store is 'hdf5' for a run whose time series are in the file results_path, relative
    // to this one; NULL for one that keeps them here. An older engine finds no series.
    for (const char* column :
         {"revision_id", "model_snapshot", "model_hash", "author", "agent_session", "app",
          "controller_name", "controller_version", "controller_digest", "controller_uri",
          "results_store", "results_path"}) {
        bool has = false;
        auto columns = prepare(db, "PRAGMA table_info(simulations)");
        while (sqlite3_step(columns.get()) == SQLITE_ROW)
            has |= column_text(columns.get(), 1) == column;
        columns.reset();
        if (!has)
            exec(db, std::string("ALTER TABLE simulations ADD COLUMN ") + column + " TEXT");
    }
    // Applied patches: the author the patch names, which is not the person who applied it
    // (phase 4, P4-3); NULL for a patch applied by an older engine. The schema version stays
    // 1.3.0: patches carry it, and an older engine refuses a newer one (owner, 2026-12-23).
    {
        bool has = false;
        auto columns = prepare(db, "PRAGMA table_info(prov_applied_patches)");
        while (sqlite3_step(columns.get()) == SQLITE_ROW)
            has |= column_text(columns.get(), 1) == "patch_author";
        columns.reset();
        if (!has)
            exec(db, "ALTER TABLE prov_applied_patches ADD COLUMN patch_author TEXT");
    }
    // Scenarios: the scenario one follows (Follow Baseline, phase 4, E21); NULL for none. An
    // older engine ignores it.
    {
        bool has = false;
        auto columns = prepare(db, "PRAGMA table_info(prov_refs)");
        while (sqlite3_step(columns.get()) == SQLITE_ROW)
            has |= column_text(columns.get(), 1) == "follows";
        columns.reset();
        if (!has)
            exec(db, "ALTER TABLE prov_refs ADD COLUMN follows TEXT");
    }
    // Snapshots: when prune freed the model rows (phase 4, E24); NULL while they are stored. An
    // older engine that switches to a pruned revision fails its hash check and writes nothing.
    {
        bool has = false;
        auto columns = prepare(db, "PRAGMA table_info(prov_snapshots)");
        while (sqlite3_step(columns.get()) == SQLITE_ROW)
            has |= column_text(columns.get(), 1) == "pruned_at";
        columns.reset();
        if (!has)
            exec(db, "ALTER TABLE prov_snapshots ADD COLUMN pruned_at TEXT");
    }
    // The head: the base revision prov_dirty lists changes from, and a print of the tables and
    // triggers it was cleared with (phase 4, E22); NULL until it is first cleared. An older
    // engine moves the head without them, which stops the record being trusted.
    for (const char* column : {"dirty_base", "dirty_schema"}) {
        bool has = false;
        auto columns = prepare(db, "PRAGMA table_info(prov_head)");
        while (sqlite3_step(columns.get()) == SQLITE_ROW)
            has |= column_text(columns.get(), 1) == column;
        columns.reset();
        if (!has)
            exec(db, std::string("ALTER TABLE prov_head ADD COLUMN ") + column + " TEXT");
    }
    // A record made again here holds none of the edits made while it was missing.
    if (!had_record)
        exec(db, "UPDATE prov_head SET dirty_base = NULL WHERE id = 1");
    // The record's triggers, on a file with history only: a model that is never committed
    // pays nothing on its saves. The first commit or adopt adds them.
    {
        auto history = prepare(db, "SELECT 1 FROM prov_revisions LIMIT 1");
        const bool has_history = sqlite3_step(history.get()) == SQLITE_ROW;
        history.reset();
        if (has_history)
            scn::createDirtyTriggers(db);
    }

    register_extensions(db);
    // A file an earlier version registered moves up to this one; an equal value is left alone
    // so that a second call writes nothing.
    auto bump = prepare(db, "UPDATE gpkg_extensions SET definition = ?1 "
                            "WHERE extension_name = 'openswmm_schema_version' "
                            "AND definition IS NOT ?1");
    bind_text(bump.get(), 1, kSchemaVersion);
    checked_model_step(db, bump.get());
}

std::string schema_version(sqlite3* db) {
    auto exists = prepare(db, "SELECT 1 FROM sqlite_master WHERE type='table' "
                              "AND name='gpkg_extensions'");
    if (sqlite3_step(exists.get()) != SQLITE_ROW)
        return {};
    auto row = prepare(db, "SELECT definition FROM gpkg_extensions "
                           "WHERE extension_name = 'openswmm_schema_version'");
    return sqlite3_step(row.get()) == SQLITE_ROW ? column_text(row.get(), 0) : std::string{};
}

} // namespace openswmm::gpkg
