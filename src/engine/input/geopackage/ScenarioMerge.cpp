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
 * @file      ScenarioMerge.cpp
 * @brief     Three-way merge of another revision into the working copy.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioMerge.hpp"
#include "ScenarioCompare.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioPatch.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <tuple>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

std::string scalar(sqlite3* db, const std::string& sql, const std::string& p1 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) >= 1)
        bind_text(s.get(), 1, p1);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

void bindOptional(sqlite3_stmt* s, int i, const std::string& value) {
    if (value.empty())
        sqlite3_bind_null(s, i);
    else
        bind_text(s, i, value);
}

std::string snapshotOf(sqlite3* db, const std::string& revision) {
    const std::string snapshot =
        scalar(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1", revision);
    requireStored(db, snapshot);
    return snapshot;
}

/// A revision as a person names it: a scenario whose head it is, else its short ID.
std::string nameOf(sqlite3* db, const std::string& revision) {
    const std::string name = scalar(db,
                                    "SELECT name FROM prov_refs WHERE revision_id = ?1 AND kind "
                                    "= 'scenario' ORDER BY name LIMIT 1",
                                    revision);
    return name.empty() ? revision.substr(0, 12) : name;
}

/// Every revision reachable from @p start over the parents, @p start included.
std::set<std::string> reachable(sqlite3* db, const std::vector<std::string>& start) {
    std::set<std::string> seen;
    std::deque<std::string> queue(start.begin(), start.end());
    auto parents =
        prepare(db, "SELECT parent_id FROM prov_revision_parents WHERE revision_id = ?1");
    while (!queue.empty()) {
        std::string id = std::move(queue.front());
        queue.pop_front();
        if (!seen.insert(id).second)
            continue;
        sqlite3_reset(parents.get());
        bind_text(parents.get(), 1, id);
        while (sqlite3_step(parents.get()) == SQLITE_ROW)
            queue.push_back(textOf(parents.get(), 0));
    }
    return seen;
}

using ConflictKey = std::tuple<std::string, std::string, std::string, std::string, std::string>;

ConflictKey keyOf(const ApplyItem& it) {
    return {it.kind, it.id, it.table, it.column, it.key};
}

ConflictKey keyOf(const MergeConflict& c) {
    return {c.kind, c.id, c.table, c.column, c.key};
}

std::vector<MergeConflict> readConflicts(sqlite3* db) {
    std::vector<MergeConflict> out;
    auto s = prepare(db, "SELECT seq, object_kind, object_id, table_name, column_name, row_key, "
                         "ancestor_value, ours_value, theirs_value, reason, choice, value FROM "
                         "prov_merge_conflicts ORDER BY seq");
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        MergeConflict c;
        c.seq = sqlite3_column_int(s.get(), 0);
        c.kind = textOf(s.get(), 1);
        c.id = textOf(s.get(), 2);
        c.table = textOf(s.get(), 3);
        c.column = textOf(s.get(), 4);
        c.key = textOf(s.get(), 5);
        c.ancestor = textOf(s.get(), 6);
        c.ours = textOf(s.get(), 7);
        c.theirs = textOf(s.get(), 8);
        c.reason = textOf(s.get(), 9);
        c.choice = textOf(s.get(), 10);
        c.value = textOf(s.get(), 11);
        out.push_back(std::move(c));
    }
    return out;
}

/// Match a check's conflicts to the stored ones: a new one is kept without an answer, one the
/// check no longer finds is dropped. Then read them back with what each can take.
void syncConflicts(sqlite3* db, MergeState& m, const ApplyReport& r) {
    std::map<ConflictKey, const ApplyItem*> found;
    for (const auto& it : r.items)
        if (it.status == "conflict")
            found.emplace(keyOf(it), &it);
    {
        gpkg::Transaction tx(db);
        std::set<ConflictKey> stored;
        auto drop = prepare(db, "DELETE FROM prov_merge_conflicts WHERE seq = ?1");
        for (const auto& c : readConflicts(db)) {
            if (found.count(keyOf(c))) {
                stored.insert(keyOf(c));
                continue;
            }
            sqlite3_reset(drop.get());
            sqlite3_bind_int(drop.get(), 1, c.seq);
            checked_model_step(db, drop.get());
        }
        auto add = prepare(db, "INSERT INTO prov_merge_conflicts (object_kind, object_id, "
                               "table_name, column_name, row_key, ancestor_value, ours_value, "
                               "theirs_value, reason) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)");
        for (const auto& it : r.items) {
            if (it.status != "conflict" || stored.count(keyOf(it)))
                continue;
            sqlite3_reset(add.get());
            bind_text(add.get(), 1, it.kind);
            bind_text(add.get(), 2, it.id);
            bindOptional(add.get(), 3, it.table);
            bindOptional(add.get(), 4, it.column);
            bindOptional(add.get(), 5, it.key);
            bindOptional(add.get(), 6, it.expected);
            bindOptional(add.get(), 7, it.target);
            bindOptional(add.get(), 8, it.patch);
            bind_text(add.get(), 9, it.reason);
            checked_model_step(db, add.get());
        }
        tx.commit();
    }
    m.conflicts = readConflicts(db);
    for (auto& c : m.conflicts)
        if (const auto f = found.find(keyOf(c)); f != found.end()) {
            c.can_take = f->second->can_take;
            c.can_value = f->second->can_value;
        }
}

/// The conflicts syncConflicts() would store for the check @p r, without writing: a stored one
/// the check still finds keeps its number and answer; a new one is numbered after the highest
/// kept, in the report's order, as SQLite numbers the rows syncConflicts() inserts.
std::vector<MergeConflict> conflictsAfter(const std::vector<MergeConflict>& stored,
                                          const ApplyReport& r) {
    std::map<ConflictKey, const ApplyItem*> found;
    for (const auto& it : r.items)
        if (it.status == "conflict")
            found.emplace(keyOf(it), &it);
    std::vector<MergeConflict> out;
    std::set<ConflictKey> kept;
    int seq = 0;
    for (const auto& c : stored)
        if (found.count(keyOf(c))) {
            kept.insert(keyOf(c));
            seq = std::max(seq, c.seq);
            out.push_back(c);
        }
    for (const auto& it : r.items) {
        if (it.status != "conflict" || !kept.insert(keyOf(it)).second)
            continue;
        MergeConflict c;
        c.seq = ++seq;
        c.kind = it.kind;
        c.id = it.id;
        c.table = it.table;
        c.column = it.column;
        c.key = it.key;
        c.ancestor = it.expected;
        c.ours = it.target;
        c.theirs = it.patch;
        c.reason = it.reason;
        out.push_back(std::move(c));
    }
    for (auto& c : out) {
        const ApplyItem* f = found.at(keyOf(c));
        c.can_take = f->can_take;
        c.can_value = f->can_value;
    }
    return out;
}

/// The stored answers as resolutions of a check's items.
std::vector<Resolution> resolutionsOf(const MergeState& m, const ApplyReport& r) {
    std::map<ConflictKey, int> index;
    for (std::size_t i = 0; i < r.items.size(); ++i)
        if (r.items[i].status == "conflict")
            index.emplace(keyOf(r.items[i]), static_cast<int>(i));
    std::vector<Resolution> out;
    for (const auto& c : m.conflicts) {
        const auto found = index.find(keyOf(c));
        if (c.choice.empty() || found == index.end())
            continue;
        Resolution a;
        a.item = found->second;
        a.choice = c.choice == "ours"     ? Resolution::Choice::KeepTarget
                   : c.choice == "theirs" ? Resolution::Choice::TakePatch
                                          : Resolution::Choice::Value;
        a.value = c.value;
        out.push_back(std::move(a));
    }
    return out;
}

/// The patch from the ancestor to theirs, as text.
std::string theirsPatch(sqlite3* db, const MergeState& m) {
    PatchFilter filter;
    filter.title = "Combine " + nameOf(db, m.theirs);
    const Patch patch = createPatch(db, m.ancestor, m.theirs, filter);
    if (!patch.header.omitted.empty())
        throw HistoryError(Error::Invalid, nameOf(db, m.theirs) + " changed the 2D " +
                                               patch.header.omitted +
                                               ", which a merge cannot combine");
    return writePatch(patch);
}

ApplyOptions optionsFor(sqlite3* db, const MergeState& m) {
    ApplyOptions o;
    o.mode = ApplyMode::ThreeWay;
    o.theirs_partition = snapshotOf(db, m.theirs);
    return o;
}

/// Edits of both sides to nodes and links within one link of each other (plan: Risks).
std::vector<std::string> adjacentEdits(sqlite3* db, const MergeState& m) {
    using Object = std::pair<std::string, std::string>;
    auto edits = [&](const std::string& to) {
        std::map<Object, std::set<std::string>> out;
        for (const auto& c : compare(db, m.ancestor, to))
            if (c.kind == "node" || c.kind == "link")
                out[{c.kind, c.id}].insert(c.change + '\x1f' + c.table + '\x1f' + c.column +
                                           '\x1f' + c.new_value);
        return out;
    };
    const auto mine = edits(m.ours), yours = edits(m.theirs);
    if (mine.empty() || yours.empty())
        return {};
    // The nodes each link joins, and the links at each node, on either side.
    std::map<std::string, std::set<std::string>> ends, at;
    if (existingTables(db).count("links")) {
        auto s = prepare(db, "SELECT link_id, from_node, to_node FROM links WHERE simulation_id "
                             "IN (?1, ?2)");
        bind_text(s.get(), 1, snapshotOf(db, m.ours));
        bind_text(s.get(), 2, snapshotOf(db, m.theirs));
        while (sqlite3_step(s.get()) == SQLITE_ROW) {
            const std::string link = textOf(s.get(), 0);
            for (const int i : {1, 2}) {
                const std::string node = textOf(s.get(), i);
                ends[link].insert(node);
                at[node].insert(link);
            }
        }
    }
    // An object and what lies within one link of it.
    auto near = [&](const Object& o) {
        std::set<Object> out{o};
        if (o.first == "node") {
            for (const auto& link : at[o.second]) {
                out.insert({"link", link});
                for (const auto& node : ends[link])
                    out.insert({"node", node});
            }
        } else {
            for (const auto& node : ends[o.second]) {
                out.insert({"node", node});
                for (const auto& link : at[node])
                    out.insert({"link", link});
            }
        }
        return out;
    };
    const std::string there = nameOf(db, m.theirs);
    std::vector<std::string> out;
    int more = 0;
    for (const auto& [o, change] : mine)
        for (const auto& y : near(o)) {
            const auto found = yours.find(y);
            // The same change made on both sides is taken once; it needs no warning.
            if (found == yours.end() || (y == o && found->second == change))
                continue;
            if (out.size() >= 50) {
                ++more;
                continue;
            }
            out.push_back(y == o
                              ? "Edited on both sides: " + o.first + " " + o.second + "."
                              : "Edited one link apart: " + o.first + " " + o.second +
                                    " here and " + y.first + " " + y.second + " in " + there + ".");
        }
    if (more > 0)
        out.push_back("And " + std::to_string(more) + " more edits on both sides within one link.");
    return out;
}

/// What every report of the merge says besides the check: a criss-cross ancestor, and edits one
/// link apart.
std::vector<std::string> notes(sqlite3* db, const MergeState& m) {
    std::vector<std::string> out;
    bool several = false;
    mergeBase(db, m.ours, m.theirs, &several);
    if (several)
        out.push_back("More than one revision is a nearest common ancestor; the merge starts "
                      "from the newest, " +
                      m.ancestor.substr(0, 12) + ".");
    for (auto& w : adjacentEdits(db, m))
        out.push_back(std::move(w));
    return out;
}

/// The working copy must still be ours, unchanged, while conflicts are being answered.
void requireUnchanged(sqlite3* db, const MergeState& m) {
    const Status s = status(db);
    if (s.base_revision_id != m.ours || s.dirty)
        throw HistoryError(Error::Dirty, "the working copy changed during the merge: discard its "
                                         "changes, or switch with DISCARD to end the merge");
}

/// Write the combined model with the stored answers, matched to the check @p r.
void write(sqlite3* db, MergeState& m, const std::string& text, const ApplyReport& r,
           const std::vector<std::string>& extra) {
    ApplyOptions o = optionsFor(db, m);
    o.resolutions = resolutionsOf(m, r);
    ApplyReport done = applyMerge(db, text, o);
    done.warnings.insert(done.warnings.end(), extra.begin(), extra.end());
    if (done.refused == "model" && m.conflicts.empty()) {
        // Nothing to answer differently: the merge ends, and the working copy is as it was.
        gpkg::Transaction tx(db);
        endMerge(db);
        tx.commit();
    } else if (done.refused.empty()) {
        auto s = prepare(db, "UPDATE prov_merge SET merged_hash = ?1 WHERE id = 1");
        bind_text(s.get(), 1, modelHash(hashPartition(db, kWorkingCopy)));
        checked_model_step(db, s.get());
        m.written = true;
    } else if (done.refused == "conflict") {
        syncConflicts(db, m, done);
    }
    m.report = std::move(done);
}

/// Check theirs' changes again; write the combined model once every conflict has an answer.
MergeState proceed(sqlite3* db, MergeState m) {
    if (m.written) {
        m.report.warnings = notes(db, m);
        return m;
    }
    requireUnchanged(db, m);
    const std::string text = theirsPatch(db, m);
    ApplyReport r = checkPatch(db, text, optionsFor(db, m));
    syncConflicts(db, m, r);
    const std::vector<std::string> extra = notes(db, m);
    if (m.open() > 0) {
        r.warnings.insert(r.warnings.end(), extra.begin(), extra.end());
        m.report = std::move(r);
        return m;
    }
    write(db, m, text, r, extra);
    return m;
}

} // namespace

int MergeState::open() const {
    return static_cast<int>(std::count_if(conflicts.begin(), conflicts.end(),
                                          [](const auto& c) { return c.choice.empty(); }));
}

bool mergeInProgress(sqlite3* db) {
    return existingTables(db).count("prov_merge") &&
           !scalar(db, "SELECT 1 FROM prov_merge WHERE id = 1").empty();
}

std::optional<MergeState> readMerge(sqlite3* db) {
    if (!existingTables(db).count("prov_merge"))
        return std::nullopt;
    auto s = prepare(db, "SELECT ours_revision, theirs_revision, ancestor_revision, started_at, "
                         "actor, merged_hash FROM prov_merge WHERE id = 1");
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return std::nullopt;
    MergeState m;
    m.ours = textOf(s.get(), 0);
    m.theirs = textOf(s.get(), 1);
    m.ancestor = textOf(s.get(), 2);
    m.started_at = textOf(s.get(), 3);
    m.actor = textOf(s.get(), 4);
    m.written = sqlite3_column_type(s.get(), 5) != SQLITE_NULL;
    m.conflicts = readConflicts(db);
    return m;
}

std::string mergeBase(sqlite3* db, const std::string& a, const std::string& b, bool* several) {
    if (several)
        *several = false;
    const std::set<std::string> from_a = reachable(db, {a}), from_b = reachable(db, {b});
    std::vector<std::string> common;
    for (const auto& id : from_a)
        if (from_b.count(id))
            common.push_back(id);
    // An ancestor of another common ancestor is not nearest.
    std::vector<std::string> above;
    auto parents =
        prepare(db, "SELECT parent_id FROM prov_revision_parents WHERE revision_id = ?1");
    for (const auto& id : common) {
        sqlite3_reset(parents.get());
        bind_text(parents.get(), 1, id);
        while (sqlite3_step(parents.get()) == SQLITE_ROW)
            above.push_back(textOf(parents.get(), 0));
    }
    const std::set<std::string> further = reachable(db, above);
    std::string best;
    long long newest = -1;
    int nearest = 0;
    auto rowid = prepare(db, "SELECT rowid FROM prov_revisions WHERE revision_id = ?1");
    for (const auto& id : common) {
        if (further.count(id))
            continue;
        ++nearest;
        sqlite3_reset(rowid.get());
        bind_text(rowid.get(), 1, id);
        const long long at =
            sqlite3_step(rowid.get()) == SQLITE_ROW ? sqlite3_column_int64(rowid.get(), 0) : -1;
        if (at > newest) {
            newest = at;
            best = id;
        }
    }
    if (several)
        *several = nearest > 1;
    return best;
}

namespace {

/// The merge in progress, refused when @p theirs_ref names another revision.
std::optional<MergeState> currentMerge(sqlite3* db, const std::string& theirs_ref) {
    std::optional<MergeState> current = readMerge(db);
    if (current && !theirs_ref.empty() && resolve(db, theirs_ref) != current->theirs)
        throw HistoryError(Error::Invalid, "a merge of " + nameOf(db, current->theirs) +
                                               " is in progress: commit it, or switch with "
                                               "DISCARD to end it");
    if (!current && theirs_ref.empty())
        throw HistoryError(Error::NotFound, "no merge is in progress");
    return current;
}

/// A new merge's revisions, refused as merge() refuses them; MergeState::nothing when theirs is
/// ours or an ancestor of it.
MergeState newMerge(sqlite3* db, const std::string& theirs_ref, const Actor& who) {
    const Status s = status(db);
    if (!s.has_working_copy)
        throw HistoryError(Error::NoWorkingCopy, "the file holds no saved model to combine into");
    if (s.base_revision_id.empty())
        throw HistoryError(Error::Invalid,
                           "commit the model before combining another revision into it");
    MergeState m;
    m.theirs = resolve(db, theirs_ref);
    if (s.dirty)
        throw HistoryError(Error::Dirty,
                           "commit or discard the working copy's changes before combining");
    m.ours = s.base_revision_id;
    if (reachable(db, {m.ours}).count(m.theirs)) {
        m.nothing = true;
        return m;
    }
    m.ancestor = mergeBase(db, m.ours, m.theirs);
    if (m.ancestor.empty())
        throw HistoryError(Error::Invalid,
                           nameOf(db, m.theirs) + " shares no history with the working copy");
    m.actor = who.author.empty() ? std::string(kEngineAuthor) : who.author;
    return m;
}

} // namespace

MergeState merge(sqlite3* db, const std::string& theirs_ref, const Actor& who) {
    enable(db);
    if (std::optional<MergeState> current = currentMerge(db, theirs_ref))
        return proceed(db, std::move(*current));
    MergeState m = newMerge(db, theirs_ref, who);
    if (m.nothing)
        return m;
    const std::string text = theirsPatch(db, m);
    ApplyReport r = checkPatch(db, text, optionsFor(db, m));
    {
        gpkg::Transaction tx(db);
        m.started_at = scalar(db, "SELECT strftime('%Y-%m-%dT%H:%M:%SZ','now')");
        auto row = prepare(db, "INSERT INTO prov_merge (id, ours_revision, theirs_revision, "
                               "ancestor_revision, started_at, actor) VALUES (1, ?1, ?2, ?3, ?4, "
                               "?5)");
        bind_text(row.get(), 1, m.ours);
        bind_text(row.get(), 2, m.theirs);
        bind_text(row.get(), 3, m.ancestor);
        bind_text(row.get(), 4, m.started_at);
        bind_text(row.get(), 5, m.actor);
        checked_model_step(db, row.get());
        tx.commit();
    }
    syncConflicts(db, m, r);
    const std::vector<std::string> extra = notes(db, m);
    if (m.open() > 0) {
        r.warnings.insert(r.warnings.end(), extra.begin(), extra.end());
        m.report = std::move(r);
        return m;
    }
    write(db, m, text, r, extra);
    return m;
}

MergeState mergeCheck(sqlite3* db, const std::string& theirs_ref, const Actor& who) {
    // A file from before history has nothing to combine; a check does not create the tables.
    if (!existingTables(db).count("prov_head"))
        throw HistoryError(Error::NotFound, "the project keeps no history");
    MergeState m;
    if (std::optional<MergeState> current = currentMerge(db, theirs_ref)) {
        m = std::move(*current);
        if (m.written) {
            m.report.warnings = notes(db, m);
            return m;
        }
        requireUnchanged(db, m);
    } else {
        m = newMerge(db, theirs_ref, who);
        if (m.nothing)
            return m;
    }
    ApplyReport r = checkPatch(db, theirsPatch(db, m), optionsFor(db, m));
    m.conflicts = conflictsAfter(m.conflicts, r);
    const std::vector<std::string> extra = notes(db, m);
    r.warnings.insert(r.warnings.end(), extra.begin(), extra.end());
    m.report = std::move(r);
    return m;
}

MergeState resolveConflict(sqlite3* db, int seq, Resolution::Choice choice,
                           const std::string& value) {
    std::optional<MergeState> current = readMerge(db);
    if (!current)
        throw HistoryError(Error::NotFound, "no merge is in progress");
    MergeState m = std::move(*current);
    if (m.written)
        throw HistoryError(Error::Invalid, "the combined model is written: edit the working "
                                           "copy, or switch with DISCARD to start the merge again");
    requireUnchanged(db, m);
    const std::string text = theirsPatch(db, m);
    const ApplyOptions base = optionsFor(db, m);
    ApplyReport r = checkPatch(db, text, base);
    syncConflicts(db, m, r);
    const auto c = std::find_if(m.conflicts.begin(), m.conflicts.end(),
                                [seq](const auto& x) { return x.seq == seq; });
    if (c == m.conflicts.end())
        throw HistoryError(Error::Invalid, "the merge has no conflict " + std::to_string(seq));
    c->choice = choice == Resolution::Choice::KeepTarget  ? "ours"
                : choice == Resolution::Choice::TakePatch ? "theirs"
                                                          : "value";
    c->value = choice == Resolution::Choice::Value ? value : std::string();
    // Check every answer as the write will.
    ApplyOptions o = base;
    o.resolutions = resolutionsOf(m, r);
    checkPatch(db, text, o);
    {
        gpkg::Transaction tx(db);
        auto s = prepare(db, "UPDATE prov_merge_conflicts SET choice = ?2, value = ?3 WHERE seq "
                             "= ?1");
        sqlite3_bind_int(s.get(), 1, seq);
        bind_text(s.get(), 2, c->choice);
        bindOptional(s.get(), 3, c->value);
        checked_model_step(db, s.get());
        tx.commit();
    }
    const std::vector<std::string> extra = notes(db, m);
    if (m.open() > 0) {
        r.warnings.insert(r.warnings.end(), extra.begin(), extra.end());
        m.report = std::move(r);
        return m;
    }
    write(db, m, text, r, extra);
    return m;
}

void endMerge(sqlite3* db) {
    if (!existingTables(db).count("prov_merge"))
        return;
    exec(db, "DELETE FROM prov_merge_conflicts");
    exec(db, "DELETE FROM prov_merge");
}

} // namespace openswmm::scn
