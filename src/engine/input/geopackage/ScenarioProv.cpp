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
 * @file      ScenarioProv.cpp
 * @brief     PROV-JSON documents of runs and of the head revision, and their place in
 *            `gpkg_metadata`.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioProv.hpp"
#include "Hdf5Project.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioHistory.hpp"
#include "core/Constants.hpp"
#include "core/DateTime.hpp"
#include "core/FileIO.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::prepare;

namespace {

/// A JSON string, number or true, or an object whose members keep the order they were set in.
struct Json {
    // Defaulted after the class: an implicit default constructor here has libstdc++ complete
    // std::pair<std::string, Json> while Json is still incomplete, which clang rejects.
    Json();

    bool is_string = false;
    bool is_literal = false; ///< text is written as it is: a number or true.
    std::string text;
    std::vector<std::pair<std::string, Json>> members;

    static Json string(std::string value) {
        Json j;
        j.is_string = true;
        j.text = std::move(value);
        return j;
    }
    static Json number(long long value) {
        Json j;
        j.is_literal = true;
        j.text = std::to_string(value);
        return j;
    }
    static Json yes() {
        Json j;
        j.is_literal = true;
        j.text = "true";
        return j;
    }

    /// Set a member, replacing one of the same name.
    Json& set(const std::string& key, Json value) {
        for (auto& [k, v] : members)
            if (k == key)
                return v = std::move(value);
        members.emplace_back(key, std::move(value));
        return members.back().second;
    }
    Json& set(const std::string& key, const std::string& value) { return set(key, string(value)); }
    bool has(const std::string& key) const {
        for (const auto& member : members)
            if (member.first == key)
                return true;
        return false;
    }
};

Json::Json() = default;

void escapeInto(const std::string& s, std::string& out) {
    out += '"';
    for (const char c : s) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char hex[8];
                std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
                out += hex;
            } else
                out += c; // UTF-8 passes through
        }
    }
    out += '"';
}

/// Indented by two spaces per level, as Python's json.dump(indent=2) writes.
void writeInto(const Json& j, std::string& out, int depth) {
    if (j.is_literal) {
        out += j.text;
        return;
    }
    if (j.is_string) {
        escapeInto(j.text, out);
        return;
    }
    if (j.members.empty()) {
        out += "{}";
        return;
    }
    out += "{\n";
    for (std::size_t i = 0; i < j.members.size(); ++i) {
        out.append(2 * (depth + 1), ' ');
        escapeInto(j.members[i].first, out);
        out += ": ";
        writeInto(j.members[i].second, out, depth + 1);
        out += i + 1 < j.members.size() ? ",\n" : "\n";
    }
    out.append(2 * depth, ' ');
    out += '}';
}

std::string written(const Json& doc) {
    std::string out;
    writeInto(doc, out, 0);
    return out + "\n";
}

/// Percent-encode what is not a letter, digit or one of "-._~", so a name is one identifier.
std::string encoded(const std::string& name) {
    std::string out;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '.' || c == '_' || c == '~')
            out += c;
        else {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%%%02X", u);
            out += hex;
        }
    }
    return out;
}

std::string fileName(sqlite3* db) {
    const char* file = sqlite3_db_filename(db, "main");
    return file && *file ? io::path_utf8(io::utf8_path(gpkg::projectOf(file)).filename())
                         : std::string();
}

/// The relations a document fills in, each numbered from 0 in the order it was added.
struct Relations {
    Json agent, used, generated, derived, associated, delegated;
    int u = 0, g = 0, f = 0, w = 0, d = 0;
};

/// The author of a change, as a person or as the engine.
std::string agentOf(const std::string& author, Json& agents) {
    const bool engine = author == kEngineAuthor;
    const std::string id = (engine ? "hcp:software/" : "hcp:human/") + encoded(author);
    if (!agents.has(id)) {
        Json& agent = agents.set(id, Json{});
        if (engine)
            agent.set("prov:type", "prov:SoftwareAgent");
    }
    return id;
}

/// Associate @p activity with its author and with the agent session that acted for them.
void addActors(Relations& r, const std::string& activity, const std::string& author,
               const std::string& session, const std::string& app) {
    const std::string who = agentOf(author, r.agent);
    Json& w = r.associated.set("w" + std::to_string(r.w++), Json{});
    w.set("prov:activity", activity);
    w.set("prov:agent", who);
    if (session.empty())
        return;
    // An agent asked for the work, acting for the person who started its session.
    const std::string id = "hcp:agent-session/" + encoded(session);
    if (!r.agent.has(id)) {
        Json& described = r.agent.set(id, Json{});
        if (!app.empty())
            described.set("hcp:client", app);
    }
    Json& w1 = r.associated.set("w" + std::to_string(r.w++), Json{});
    w1.set("prov:activity", activity);
    w1.set("prov:agent", id);
    Json& d = r.delegated.set("d" + std::to_string(r.d++), Json{});
    d.set("prov:delegate", id);
    d.set("prov:responsible", who);
    d.set("prov:activity", activity);
}

void addUsed(Relations& r, const std::string& activity, const std::string& entity) {
    Json& u = r.used.set("u" + std::to_string(r.u++), Json{});
    u.set("prov:activity", activity);
    u.set("prov:entity", entity);
}

/// A simulation date (decimal days) as YYYY-MM-DDTHH:MM:SS, to the nearest second.
std::string simulationTime(double date) {
    // Rounded first, so 23:59:59.6 is the next day's midnight and not the same day's 00:00:00.
    const double rounded = std::floor(date * constants::SEC_PER_DAY + 0.5) / constants::SEC_PER_DAY;
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    datetime::decodeDate(rounded, year, month, day);
    datetime::decodeTime(rounded, hour, minute, second);
    char text[32];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d", year, month, day, hour,
                  minute, second);
    return text;
}

Json prefix() {
    Json p;
    p.set("hcp", kProvNamespace);
    return p;
}

struct Revision {
    std::string snapshot_id, model_hash, author, agent_session, app;
};

Revision revisionRow(sqlite3* db, const std::string& revision_id) {
    auto s = prepare(db, "SELECT r.snapshot_id, s.model_hash, r.author, r.agent_session, r.app "
                         "FROM prov_revisions r JOIN prov_snapshots s ON s.snapshot_id = "
                         "r.snapshot_id WHERE r.revision_id = ?1");
    bind_text(s.get(), 1, revision_id);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        throw HistoryError(Error::NotFound, "no revision " + revision_id);
    return {textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2), textOf(s.get(), 3),
            textOf(s.get(), 4)};
}

} // namespace

std::string runProv(sqlite3* db, const std::string& simulation_id) {
    if (!existingTables(db).count("prov_revisions"))
        throw HistoryError(Error::NotFound, "the project has no history");
    auto s = prepare(db, "SELECT created_at, finished_at, engine_version, inp_hash, revision_id "
                         "FROM simulations WHERE simulation_id = ?1 AND (status IS NULL OR "
                         "status NOT IN ('model', 'snapshot'))");
    bind_text(s.get(), 1, simulation_id);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        throw HistoryError(Error::NotFound, "no run " + simulation_id);
    const std::string started = textOf(s.get(), 0), finished = textOf(s.get(), 1),
                      engine = textOf(s.get(), 2), inp_hash = textOf(s.get(), 3),
                      revision_id = textOf(s.get(), 4);
    if (revision_id.empty())
        throw HistoryError(Error::NotFound, "run " + simulation_id +
                                                " names no revision; adopt the file's history "
                                                "first");
    const Revision rev = revisionRow(db, revision_id);

    const std::string act = "hcp:attempt/" + encoded(simulation_id);
    Json activity;
    Json& run = activity.set(act, Json{});
    run.set("prov:startTime", started);
    if (!finished.empty())
        run.set("prov:endTime", finished);
    run.set("hcp:workflow", "openswmm.engine@" + engine);

    Relations r;
    Json entity;
    const std::string model = "hcp:revision/" + revision_id;
    entity.set(model, Json{}).set("hcp:path", fileName(db) + "#" + rev.snapshot_id);
    addUsed(r, act, model);
    if (!inp_hash.empty()) {
        const std::string inp = "hcp:input/" + inp_hash;
        entity.set(inp, Json{}); // the run kept the digest of its .inp file, not its name
        addUsed(r, act, inp);
    }
    // The person who started the run, when its row names one; otherwise the author of the
    // revision it ran. A file written before runs recorded it has no author column.
    std::string author = rev.author, session = rev.agent_session, app = rev.app;
    auto column =
        prepare(db, "SELECT 1 FROM pragma_table_info('simulations') WHERE name = 'author'");
    if (sqlite3_step(column.get()) == SQLITE_ROW) {
        auto a = prepare(db, "SELECT author, agent_session, app FROM simulations WHERE "
                             "simulation_id = ?1 AND author IS NOT NULL AND author <> ''");
        bind_text(a.get(), 1, simulation_id);
        if (sqlite3_step(a.get()) == SQLITE_ROW) {
            author = textOf(a.get(), 0);
            session = textOf(a.get(), 1);
            app = textOf(a.get(), 2);
        }
    }
    addActors(r, act, author, session, app);

    // What drove the run, and what controls did during it (#399): counts by source with the
    // first and last simulation times, not every action. A file written before runs recorded
    // them has none of it.
    column = prepare(db, "SELECT 1 FROM pragma_table_info('simulations') WHERE name = "
                         "'controller_name'");
    if (sqlite3_step(column.get()) == SQLITE_ROW) {
        auto c = prepare(db, "SELECT controller_name, controller_version, controller_digest, "
                             "controller_uri FROM simulations WHERE simulation_id = ?1 AND "
                             "controller_name IS NOT NULL AND controller_name <> ''");
        bind_text(c.get(), 1, simulation_id);
        if (sqlite3_step(c.get()) == SQLITE_ROW) {
            const std::string name = textOf(c.get(), 0), version = textOf(c.get(), 1),
                              digest = textOf(c.get(), 2), uri = textOf(c.get(), 3);
            const std::string id =
                "hcp:controller/" + encoded(name) + (digest.empty() ? "" : "/" + encoded(digest));
            Json& controller = entity.set(id, Json{});
            controller.set("prov:type", "hcp:RunController");
            controller.set("hcp:name", name);
            if (!version.empty())
                controller.set("hcp:version", version);
            if (!digest.empty())
                controller.set("hcp:digest", digest);
            if (!uri.empty())
                controller.set("hcp:uri", uri);
            addUsed(r, act, id);
        }
    }
    const auto tables = existingTables(db);
    if (tables.count("result_control_actions")) {
        auto c = prepare(db, "SELECT source, count(*), min(date_time), max(date_time) FROM "
                             "result_control_actions WHERE simulation_id = ?1 GROUP BY source "
                             "ORDER BY source DESC");
        bind_text(c.get(), 1, simulation_id);
        while (sqlite3_step(c.get()) == SQLITE_ROW) {
            const bool rule = textOf(c.get(), 0) == "rule";
            run.set(rule ? "hcp:ruleActions" : "hcp:apiActions",
                    Json::number(sqlite3_column_int64(c.get(), 1)));
            run.set(rule ? "hcp:firstRuleAction" : "hcp:firstApiAction",
                    simulationTime(sqlite3_column_double(c.get(), 2)));
            run.set(rule ? "hcp:lastRuleAction" : "hcp:lastApiAction",
                    simulationTime(sqlite3_column_double(c.get(), 3)));
        }
    }
    if (tables.count("result_run_events")) {
        auto c = prepare(db, "SELECT 1 FROM result_run_events WHERE simulation_id = ?1 LIMIT 1");
        bind_text(c.get(), 1, simulation_id);
        if (sqlite3_step(c.get()) == SQLITE_ROW)
            run.set("hcp:modelChangedAtRunTime", Json::yes());
    }

    Json doc;
    doc.set("prefix", prefix());
    doc.set("activity", std::move(activity));
    doc.set("entity", std::move(entity));
    doc.set("agent", std::move(r.agent));
    doc.set("used", std::move(r.used));
    doc.set("wasAssociatedWith", std::move(r.associated));
    if (r.d > 0)
        doc.set("actedOnBehalfOf", std::move(r.delegated));
    return written(doc);
}

std::string headProv(sqlite3* db) {
    if (!existingTables(db).count("prov_head"))
        throw HistoryError(Error::NotFound, "the project has no history");
    auto s = prepare(db, "SELECT scenario, base_revision_id FROM prov_head WHERE id = 1");
    std::string scenario, head;
    if (sqlite3_step(s.get()) == SQLITE_ROW) {
        scenario = textOf(s.get(), 0);
        head = textOf(s.get(), 1);
    }
    if (head.empty())
        throw HistoryError(Error::NotFound, "the project has no revision yet");

    const std::string file = fileName(db);
    Relations r;
    Json activity, entity;
    for (const RevisionInfo& rev : log(db, head)) {
        const std::string act = "hcp:commit/" + rev.revision_id;
        const std::string made = "hcp:revision/" + rev.revision_id;
        Json& commit = activity.set(act, Json{});
        commit.set("prov:startTime", rev.created_at);
        commit.set("prov:endTime", rev.created_at);
        commit.set("hcp:workflow", "openswmm.scenario." + rev.kind);
        Json& e = entity.set(made, Json{});
        e.set("hcp:path", file + "#" + rev.snapshot_id);
        e.set("hcp:modelHash", rev.model_hash);
        e.set("hcp:kind", rev.kind);
        if (!rev.message.empty())
            e.set("hcp:message", rev.message);
        if (rev.revision_id == head && !scenario.empty())
            e.set("hcp:scenario", scenario);
        for (const std::string& parent : rev.parents) {
            addUsed(r, act, "hcp:revision/" + parent);
            Json& f = r.derived.set("f" + std::to_string(r.f++), Json{});
            f.set("prov:generatedEntity", made);
            f.set("prov:usedEntity", "hcp:revision/" + parent);
            f.set("prov:activity", act);
        }
        Json& g = r.generated.set("g" + std::to_string(r.g++), Json{});
        g.set("prov:entity", made);
        g.set("prov:activity", act);
        addActors(r, act, rev.author, rev.agent_session, rev.app);
    }

    Json doc;
    doc.set("prefix", prefix());
    doc.set("activity", std::move(activity));
    doc.set("entity", std::move(entity));
    doc.set("agent", std::move(r.agent));
    doc.set("used", std::move(r.used));
    doc.set("wasGeneratedBy", std::move(r.generated));
    doc.set("wasDerivedFrom", std::move(r.derived));
    doc.set("wasAssociatedWith", std::move(r.associated));
    if (r.d > 0)
        doc.set("actedOnBehalfOf", std::move(r.delegated));
    return written(doc);
}

void publishHeadProv(sqlite3* db) {
    std::string doc;
    try {
        doc = headProv(db);
    } catch (const HistoryError&) {
        return; // nothing committed yet
    }
    // The GeoPackage metadata extension (http://www.geopackage.org/spec/#extension_metadata).
    gpkg::exec(db, "CREATE TABLE IF NOT EXISTS gpkg_metadata ("
                   "id INTEGER CONSTRAINT m_pk PRIMARY KEY ASC NOT NULL, "
                   "md_scope TEXT NOT NULL DEFAULT 'dataset', "
                   "md_standard_uri TEXT NOT NULL, "
                   "mime_type TEXT NOT NULL DEFAULT 'text/xml', "
                   "metadata TEXT NOT NULL DEFAULT '')");
    gpkg::exec(db, "CREATE TABLE IF NOT EXISTS gpkg_metadata_reference ("
                   "reference_scope TEXT NOT NULL, table_name TEXT, column_name TEXT, "
                   "row_id_value INTEGER, "
                   "timestamp DATETIME NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')), "
                   "md_file_id INTEGER NOT NULL, md_parent_id INTEGER, "
                   "CONSTRAINT crmr_mfi_fk FOREIGN KEY (md_file_id) REFERENCES gpkg_metadata(id), "
                   "CONSTRAINT crmr_mpi_fk FOREIGN KEY (md_parent_id) REFERENCES "
                   "gpkg_metadata(id))");
    for (const char* table : {"gpkg_metadata", "gpkg_metadata_reference"}) {
        auto row = prepare(db, "INSERT INTO gpkg_extensions (table_name, column_name, "
                               "extension_name, definition, scope) SELECT ?1, NULL, "
                               "'gpkg_metadata', 'http://www.geopackage.org/spec/"
                               "#extension_metadata', 'read-write' WHERE NOT EXISTS (SELECT 1 "
                               "FROM gpkg_extensions WHERE table_name = ?1 AND extension_name = "
                               "'gpkg_metadata')");
        bind_text(row.get(), 1, table);
        gpkg::checked_model_step(db, row.get());
    }

    auto find = prepare(db, "SELECT m.id FROM gpkg_metadata m JOIN gpkg_metadata_reference r ON "
                            "r.md_file_id = m.id WHERE m.md_standard_uri = ?1 AND "
                            "r.reference_scope = 'geopackage' ORDER BY m.id LIMIT 1");
    bind_text(find.get(), 1, kProvJsonUri);
    if (sqlite3_step(find.get()) == SQLITE_ROW) {
        const sqlite3_int64 id = sqlite3_column_int64(find.get(), 0);
        auto update = prepare(db, "UPDATE gpkg_metadata SET metadata = ?1 WHERE id = ?2");
        bind_text(update.get(), 1, doc);
        sqlite3_bind_int64(update.get(), 2, id);
        gpkg::checked_model_step(db, update.get());
        auto stamp = prepare(db, "UPDATE gpkg_metadata_reference SET timestamp = "
                                 "strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE md_file_id = ?1 AND "
                                 "reference_scope = 'geopackage'");
        sqlite3_bind_int64(stamp.get(), 1, id);
        gpkg::checked_model_step(db, stamp.get());
        return;
    }
    auto insert = prepare(db, "INSERT INTO gpkg_metadata (md_scope, md_standard_uri, mime_type, "
                              "metadata) VALUES ('dataset', ?1, 'application/json', ?2)");
    bind_text(insert.get(), 1, kProvJsonUri);
    bind_text(insert.get(), 2, doc);
    gpkg::checked_model_step(db, insert.get());
    auto reference = prepare(db, "INSERT INTO gpkg_metadata_reference (reference_scope, "
                                 "table_name, column_name, row_id_value, md_file_id) VALUES "
                                 "('geopackage', NULL, NULL, NULL, ?1)");
    sqlite3_bind_int64(reference.get(), 1, sqlite3_last_insert_rowid(db));
    gpkg::checked_model_step(db, reference.get());
}

} // namespace openswmm::scn
