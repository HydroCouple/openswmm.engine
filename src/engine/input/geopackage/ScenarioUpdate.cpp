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
 * @file      ScenarioUpdate.cpp
 * @brief     Updating scenarios from Baseline (see ScenarioUpdate.hpp).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioUpdate.hpp"
#include "ScenarioApply.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioMerge.hpp"
#include "ScenarioPatch.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

/// The partition a scenario's new model is built in.
constexpr const char* kWork = "update:work";

std::string scalar(sqlite3* db, const std::string& sql, const std::string& p1 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) >= 1)
        bind_text(s.get(), 1, p1);
    return sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
}

std::vector<std::string> column(sqlite3* db, const std::string& sql, const std::string& p1 = {},
                                const std::string& p2 = {}) {
    auto s = prepare(db, sql);
    if (sqlite3_bind_parameter_count(s.get()) >= 1)
        bind_text(s.get(), 1, p1);
    if (sqlite3_bind_parameter_count(s.get()) >= 2)
        bind_text(s.get(), 2, p2);
    std::vector<std::string> out;
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out.push_back(textOf(s.get(), 0));
    return out;
}

std::string headOf(sqlite3* db, const std::string& scenario) {
    return scalar(db, "SELECT revision_id FROM prov_refs WHERE name = ?1 AND kind = 'scenario'",
                  scenario);
}

std::string snapshotOf(sqlite3* db, const std::string& revision) {
    const std::string snapshot =
        scalar(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1", revision);
    requireStored(db, snapshot);
    return snapshot;
}

std::string modelHashOf(sqlite3* db, const std::string& revision) {
    return scalar(db,
                  "SELECT s.model_hash FROM prov_revisions r JOIN prov_snapshots s USING "
                  "(snapshot_id) WHERE r.revision_id = ?1",
                  revision);
}

std::string firstParent(sqlite3* db, const std::string& revision) {
    return scalar(db,
                  "SELECT parent_id FROM prov_revision_parents WHERE revision_id = ?1 ORDER BY "
                  "ordinal LIMIT 1",
                  revision);
}

/// The first line of a revision's message, else its short ID.
std::string titleOf(sqlite3* db, const std::string& revision) {
    const std::string said =
        scalar(db, "SELECT message FROM prov_revisions WHERE revision_id = ?1", revision);
    return said.empty() ? revision.substr(0, 12) : said.substr(0, said.find('\n'));
}

/// True when @p ancestor is @p revision or one of its ancestors.
bool holds(sqlite3* db, const std::string& revision, const std::string& ancestor) {
    return mergeBase(db, revision, ancestor) == ancestor;
}

/// True when @p head holds @p revision, or holds a revision that took it as a patch (prov_applied_
/// patches): either way its changes are in, and an update of only that revision sends nothing.
bool received(sqlite3* db, const std::string& head, const std::string& revision) {
    if (holds(db, head, revision))
        return true;
    for (const auto& patched :
         column(db, "SELECT revision_id FROM prov_applied_patches WHERE source_revision = ?1",
                revision))
        if (holds(db, head, patched))
            return true;
    return false;
}

/// Where a scenario's own changes start when it is updated onto @p onto: the merge base, or,
/// when a rebase on @p onto's line replaced a revision @p head holds, that revision. A child of a
/// rebased scenario then sends only its own changes, not its parent's again.
std::string baseOf(sqlite3* db, const std::string& head, const std::string& onto) {
    const std::string base = mergeBase(db, head, onto);
    for (std::string r = onto; !r.empty() && r != base; r = firstParent(db, r)) {
        const std::string from =
            scalar(db, "SELECT rebased_from FROM prov_revisions WHERE revision_id = ?1", r);
        if (!from.empty() && holds(db, head, from))
            return from;
    }
    return base;
}

/// The revision a scenario was created at: the oldest revision it has pointed at. Every later
/// head descends from it, and an undo only moves back to an earlier head.
std::string createdAt(sqlite3* db, const std::string& scenario) {
    return scalar(db,
                  "SELECT revision_id FROM prov_revisions WHERE revision_id IN (SELECT "
                  "from_revision FROM prov_ref_moves WHERE name = ?1 UNION SELECT to_revision "
                  "FROM prov_ref_moves WHERE name = ?1 UNION SELECT revision_id FROM prov_refs "
                  "WHERE name = ?1) ORDER BY rowid LIMIT 1",
                  scenario);
}

/// The scenario @p scenario is built on: one whose pointer moved to the revision it was created
/// at, the source first (owner decision, 2026-12-21). Empty for the source.
std::string parentOf(sqlite3* db, const std::string& scenario, const std::string& source) {
    const std::vector<std::string> holders =
        column(db,
               "SELECT DISTINCT m.name FROM prov_ref_moves m JOIN prov_refs r ON r.name = m.name "
               "AND r.kind = 'scenario' WHERE m.to_revision = ?1 AND m.name <> ?2 ORDER BY m.name",
               createdAt(db, scenario), scenario);
    if (holders.empty() || std::find(holders.begin(), holders.end(), source) != holders.end())
        return {};
    return holders.front();
}

/// n of a batch `update:<n>` or `follow:<n>`; 0 for any other batch.
int updateNumber(const std::string& batch) {
    const std::size_t prefix = 7; // "update:" and "follow:"
    if ((batch.rfind("update:", 0) != 0 && batch.rfind("follow:", 0) != 0) ||
        batch.size() == prefix || batch.size() > 16)
        return 0;
    for (std::size_t i = prefix; i < batch.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(batch[i])))
            return 0;
    return std::stoi(batch.substr(prefix));
}

/// Every update and follow, by its number: they share one count.
std::vector<std::pair<int, std::string>> updateBatches(sqlite3* db) {
    std::vector<std::pair<int, std::string>> out;
    for (const auto& batch : column(db, "SELECT DISTINCT batch_id FROM prov_ref_moves WHERE "
                                        "batch_id LIKE 'update:%' OR batch_id LIKE 'follow:%'"))
        if (const int n = updateNumber(batch); n > 0)
            out.emplace_back(n, batch);
    return out;
}

/// A new batch: @p prefix and one more than the highest update or follow.
std::string nextBatch(sqlite3* db, const std::string& prefix) {
    int n = 0;
    for (const auto& [k, batch] : updateBatches(db))
        n = std::max(n, k);
    return prefix + std::to_string(n + 1);
}

/// The batch that undoes @p batch: `undo:<n>` for an update, as before follows existed, and
/// `undo:follow:<n>` for a follow, which an older engine's numbering cannot reach.
std::string undoOf(const std::string& batch) {
    return batch.rfind("follow:", 0) == 0 ? "undo:" + batch : "undo:" + batch.substr(7);
}

bool undone(sqlite3* db, const std::string& batch) {
    return !scalar(db, "SELECT 1 FROM prov_ref_moves WHERE batch_id = ?1 LIMIT 1", undoOf(batch))
                .empty();
}

/// True when prov_refs has the follows column, which phase 4 added.
bool hasFollows(sqlite3* db) {
    auto columns = prepare(db, "PRAGMA table_info(prov_refs)");
    while (sqlite3_step(columns.get()) == SQLITE_ROW)
        if (textOf(columns.get(), 1) == "follows")
            return true;
    return false;
}

void dropWork(sqlite3* db) {
    clearPartition(db, kWork);
    auto s = prepare(db, "DELETE FROM simulations WHERE simulation_id = ?1");
    bind_text(s.get(), 1, kWork);
    checked_model_step(db, s.get());
}

/// A model to build on: the work partition holds a copy of @p revision's.
void startWork(sqlite3* db, const std::string& revision) {
    clearPartition(db, kWork);
    ensureSimulationRow(db, kWork, "model", "");
    copyPartition(db, snapshotOf(db, revision), kWork);
}

/// A change of an apply, as the update reports it. Under a rebase the model is the source and
/// the patch the scenario's; otherwise the other way round.
UpdateChange changeOf(const ApplyItem& it, bool rebase) {
    UpdateChange c;
    c.kind = it.kind;
    c.id = it.id;
    c.table = it.table;
    c.column = it.column;
    c.key = it.key;
    c.ancestor = it.expected;
    c.source = rebase ? it.target : it.patch;
    c.scenario = rebase ? it.patch : it.target;
    c.status = it.status;
    c.reason = it.reason;
    if (it.status == "conflict") {
        if (it.action == "value") {
            c.choice = "value";
            c.value = it.written;
        } else if (it.action == "keep") {
            c.choice = rebase ? "source" : "scenario";
        } else if (it.action == "take") {
            c.choice = rebase ? "scenario" : "source";
        }
    }
    c.can_keep = rebase ? it.can_take : true;
    c.can_take = rebase ? true : it.can_take;
    c.can_value = it.can_value;
    return c;
}

/// One row of prov_applied_patches for a selected revision.
struct Applied {
    PatchHeader header;
    int written = 0, skipped = 0, resolved = 0;
};

/// What to write for one scenario once its new model is staged.
struct Next {
    enum class Step { None, Move, Write } step = Step::None;
    std::string to; ///< Step::Move: the revision the scenario moves to.
    std::string kind, message, rebased_from;
    std::vector<std::string> parents;
    std::vector<Applied> applied;
};

/// The update of every scenario, and what each one needs.
class Updater {
public:
    Updater(sqlite3* db, const std::string& source_ref, const UpdateOptions& o) : db_(db), o_(o) {
        source_ = resolve(db, source_ref);
        source_scenario_ = scalar(db,
                                  "SELECT name FROM prov_refs WHERE name = ?1 AND kind = "
                                  "'scenario'",
                                  source_ref);
        label_ = scalar(db, "SELECT name FROM prov_refs WHERE name = ?1", source_ref);
        if (label_.empty())
            label_ = source_.substr(0, 12);
        who_ = o.who;
        if (who_.author.empty())
            who_.author = kEngineAuthor;
        for (const auto& ref : o.revisions) {
            const std::string id = resolve(db, ref);
            if (!holds(db, source_, id))
                throw HistoryError(Error::Invalid, "'" + ref + "' is not a revision of " + label_);
            if (firstParent(db, id).empty())
                throw HistoryError(Error::Invalid, "'" + ref +
                                                       "' is the first revision: it has "
                                                       "no changes of its own to send");
            if (std::find(only_.begin(), only_.end(), id) == only_.end())
                only_.push_back(id);
        }
        // Oldest first, as they were made.
        auto rowid = prepare(db, "SELECT rowid FROM prov_revisions WHERE revision_id = ?1");
        std::vector<std::pair<long long, std::string>> order;
        for (const auto& id : only_) {
            sqlite3_reset(rowid.get());
            bind_text(rowid.get(), 1, id);
            sqlite3_step(rowid.get());
            order.emplace_back(sqlite3_column_int64(rowid.get(), 0), id);
        }
        std::sort(order.begin(), order.end());
        only_.clear();
        for (const auto& [position, id] : order)
            only_.push_back(id);
    }

    /// The scenarios to update, parents first.
    std::vector<std::string> targets(const std::vector<std::string>& given) {
        const std::vector<std::string> all =
            column(db_, "SELECT name FROM prov_refs WHERE kind = 'scenario' ORDER BY name");
        for (const auto& name : all)
            parent_[name] = parentOf(db_, name, source_scenario_);
        std::vector<std::string> chosen;
        if (given.empty()) {
            for (const auto& name : all)
                if (name != source_scenario_ &&
                    (parent_[name].empty() || parent_[name] == source_scenario_))
                    chosen.push_back(name);
        } else {
            for (const auto& name : given) {
                if (!parent_.count(name))
                    throw HistoryError(
                        scalar(db_, "SELECT 1 FROM prov_refs WHERE name = ?1", name).empty()
                            ? Error::NotFound
                            : Error::Invalid,
                        "'" + name + "' is not a scenario");
                if (name == source_scenario_)
                    throw HistoryError(Error::Invalid,
                                       "scenario '" + name + "' cannot be updated from itself");
                if (std::find(chosen.begin(), chosen.end(), name) == chosen.end())
                    chosen.push_back(name);
            }
        }
        auto in = [&](const std::string& name) {
            return std::find(chosen.begin(), chosen.end(), name) != chosen.end();
        };
        for (bool grew = o_.include_children; grew;) {
            grew = false;
            for (const auto& name : all)
                if (name != source_scenario_ && !in(name) && in(parent_[name])) {
                    chosen.push_back(name);
                    grew = true;
                }
        }
        // Parents first: by how many scenarios of the update a scenario is built on.
        std::map<std::string, int> depth;
        for (const auto& name : chosen) {
            int d = 0;
            for (std::string up = parent_[name]; in(up) && d <= static_cast<int>(chosen.size());
                 up = parent_[up])
                ++d;
            depth[name] = d;
        }
        std::stable_sort(chosen.begin(), chosen.end(),
                         [&](const auto& a, const auto& b) { return depth[a] < depth[b]; });
        chosen_ = chosen;
        for (const auto& a : o_.resolutions)
            if (!in(a.scenario))
                throw HistoryError(Error::Invalid,
                                   "an answer names '" + a.scenario + "', which is not updated");
        return chosen;
    }

    /// The scenario's place in the update and its outcome so far; true when it can go on.
    bool place(UpdateScenario& u, const Status& open, bool merging) {
        const std::string& parent = parent_[u.name];
        const bool child = !parent.empty() && parent != source_scenario_ &&
                           std::find(chosen_.begin(), chosen_.end(), parent) != chosen_.end();
        head_ = headOf(db_, u.name);
        onto_ = child ? headOf(db_, parent) : source_;
        onto_label_ = child ? parent : label_;
        u.built_on = child ? parent : mergeBase(db_, head_, source_);
        if (u.name == open.scenario && (open.dirty || merging)) {
            u.outcome = UpdateOutcome::CommitFirst;
            u.reason = merging ? "a merge is in progress in its working copy: commit it, or "
                                 "switch with DISCARD to end it"
                               : "its working copy has uncommitted changes: commit or park them";
            return false;
        }
        return true;
    }

    /// Build the scenario's new model in the work partition, inside the caller's transaction.
    Next stage(UpdateScenario& u) {
        if (!only_.empty())
            return stageOnly(u);
        Next next;
        const bool rebase = o_.method == UpdateMethod::Rebase;
        const std::string base = baseOf(db_, head_, onto_);
        if (base.empty())
            return conflict(u, "it shares no history with " + onto_label_);
        if (base == onto_)
            return next; // Up to date.
        if (base == head_) {
            // No changes of its own: it moves to the new revision.
            u.outcome = UpdateOutcome::Clean;
            next.step = Next::Step::Move;
            next.to = onto_;
            return next;
        }
        const Patch patch = createPatch(db_, base, rebase ? head_ : onto_, {});
        if (!patch.header.omitted.empty())
            return conflict(u, (rebase ? u.name : onto_label_) + " changed the 2D " +
                                   patch.header.omitted + ", which an update cannot carry");
        startWork(db_, rebase ? onto_ : head_);
        const ApplyReport r =
            applyAnswered(u.name, writePatch(patch), rebase, rebase ? head_ : onto_, 0);
        for (const auto& it : r.items)
            u.changes.push_back(changeOf(it, rebase));
        checkAnswers(u);
        if (!r.refused.empty())
            return conflict(u,
                            std::to_string(r.conflicts - r.resolved) + " conflicts have no answer");
        if (!r.model_errors.empty())
            return conflict(u, "the updated model does not load: " + r.model_errors.front());
        if (upToDate(r.conflicts))
            return next;
        u.outcome = UpdateOutcome::Clean;
        next.step = Next::Step::Write;
        next.kind = rebase ? "rebase" : "merge";
        next.message = !o_.message.empty() ? o_.message
                       : rebase            ? "Rebase " + u.name + " onto " + onto_label_
                                           : "Combine " + onto_label_ + " into " + u.name;
        next.parents =
            rebase ? std::vector<std::string>{onto_} : std::vector<std::string>{head_, onto_};
        next.rebased_from = rebase ? head_ : std::string();
        return next;
    }

    /// Write the scenario's new head and move it, inside the caller's transaction.
    void record(UpdateScenario& u, const Next& next, const std::string& batch) {
        std::string to = next.to;
        if (next.step == Next::Step::Write) {
            const CommitResult snapshot = storeSnapshot(db_, kWork, hashPartition(db_, kWork));
            to = writeRevisionOf(db_, snapshot, next.kind, next.message, who_, next.parents,
                                 next.rebased_from);
            // Two scenarios rebased to one model in one second would share a revision.
            if (!next.rebased_from.empty() &&
                scalar(db_, "SELECT rebased_from FROM prov_revisions WHERE revision_id = ?1", to) !=
                    next.rebased_from)
                to = writeRevisionOf(db_, snapshot, next.kind, next.message + " (" + u.name + ")",
                                     who_, next.parents, next.rebased_from);
            auto row = prepare(db_, "INSERT OR IGNORE INTO prov_applied_patches (patch_id, "
                                    "revision_id, source_project, source_revision, title, "
                                    "applied_at, applied, skipped, resolved) VALUES (?1, ?2, "
                                    "NULLIF(?3, ''), NULLIF(?4, ''), ?5, "
                                    "strftime('%Y-%m-%dT%H:%M:%SZ','now'), ?6, ?7, ?8)");
            for (const auto& a : next.applied) {
                sqlite3_reset(row.get());
                bind_text(row.get(), 1, a.header.patch_id);
                bind_text(row.get(), 2, to);
                bind_text(row.get(), 3, a.header.source);
                bind_text(row.get(), 4, a.header.to_revision);
                bind_text(row.get(), 5, a.header.title);
                sqlite3_bind_int(row.get(), 6, a.written);
                sqlite3_bind_int(row.get(), 7, a.skipped);
                sqlite3_bind_int(row.get(), 8, a.resolved);
                checked_model_step(db_, row.get());
            }
        }
        moveScenario(db_, u.name, to, batch, who_.author);
        u.revision_id = to;
    }

private:
    /// Only the selected revisions, each applied three-way to the head.
    Next stageOnly(UpdateScenario& u) {
        Next next;
        std::vector<std::string> missing;
        for (const auto& id : only_)
            if (!received(db_, head_, id))
                missing.push_back(id);
        if (missing.empty())
            return next;
        startWork(db_, head_);
        int open = 0, conflicts = 0;
        std::string error;
        for (const auto& id : missing) {
            const Patch patch = createPatch(db_, firstParent(db_, id), id, {});
            if (!patch.header.omitted.empty())
                return conflict(u, titleOf(db_, id) + " changed the 2D " + patch.header.omitted +
                                       ", which an update cannot carry");
            const ApplyReport r = applyAnswered(u.name, writePatch(patch), false, id,
                                                static_cast<int>(u.changes.size()));
            for (const auto& it : r.items)
                u.changes.push_back(changeOf(it, false));
            conflicts += r.conflicts;
            if (!r.refused.empty())
                open += r.conflicts - r.resolved;
            if (error.empty() && !r.model_errors.empty())
                error = r.model_errors.front();
            next.applied.push_back({patch.header, r.written, r.already + r.skipped, r.resolved});
        }
        checkAnswers(u);
        if (open > 0)
            return conflict(u, std::to_string(open) + " conflicts have no answer");
        if (!error.empty())
            return conflict(u, "the updated model does not load: " + error);
        if (upToDate(conflicts))
            return {};
        u.outcome = UpdateOutcome::Clean;
        next.step = Next::Step::Write;
        next.kind = "patch";
        next.message = !o_.message.empty() ? o_.message
                       : missing.size() == 1
                           ? "Apply \"" + titleOf(db_, missing.front()) + "\" from " + label_
                           : "Apply " + std::to_string(missing.size()) + " revisions of " + label_;
        next.parents = {head_};
        return next;
    }

    /// Three-way options with theirs' partition and the scenario's answers.
    ApplyOptions applyOptions(const std::string& scenario, bool rebase,
                              const std::string& theirs) const {
        ApplyOptions o;
        o.mode = ApplyMode::ThreeWay;
        o.theirs_partition = snapshotOf(db_, theirs);
        for (const auto& a : o_.resolutions) {
            if (a.scenario != scenario)
                continue;
            Resolution r;
            r.item = a.change;
            r.value = a.value;
            switch (a.choice) {
            case UpdateResolution::Choice::KeepScenario:
                r.choice = rebase ? Resolution::Choice::TakePatch : Resolution::Choice::KeepTarget;
                break;
            case UpdateResolution::Choice::TakeSource:
                r.choice = rebase ? Resolution::Choice::KeepTarget : Resolution::Choice::TakePatch;
                break;
            case UpdateResolution::Choice::Value:
                r.choice = Resolution::Choice::Value;
                break;
            }
            o.resolutions.push_back(std::move(r));
        }
        return o;
    }

    /// Apply @p text to the work partition with the scenario's answers to its changes from
    /// @p first on. The answers are checked in the update's terms first, against an apply
    /// without them: one with a conflict left writes nothing, and one with none has no answer.
    ApplyReport applyAnswered(const std::string& scenario, const std::string& text, bool rebase,
                              const std::string& theirs, int first) {
        ApplyOptions o = applyOptions(scenario, rebase, theirs);
        std::vector<Resolution> answers;
        answers.swap(o.resolutions);
        ApplyReport r = applyToPartition(db_, text, o, kWork, first);
        const int n = static_cast<int>(r.items.size());
        bool answered = false;
        for (const auto& a : o_.resolutions) {
            if (a.scenario != scenario || a.change < first || a.change >= first + n)
                continue;
            const ApplyItem& it = r.items[static_cast<std::size_t>(a.change - first)];
            const UpdateChange c = changeOf(it, rebase);
            const std::string k = "change " + std::to_string(a.change) + " of " + scenario;
            if (it.status != "conflict")
                throw HistoryError(Error::Invalid, k + " is not a conflict");
            if (a.choice == UpdateResolution::Choice::KeepScenario && !c.can_keep)
                throw HistoryError(Error::Invalid, k + " cannot keep the scenario's value");
            if (a.choice == UpdateResolution::Choice::TakeSource && !c.can_take)
                throw HistoryError(Error::Invalid, k + " cannot take the source's value");
            if (a.choice == UpdateResolution::Choice::Value && !c.can_value)
                throw HistoryError(Error::Invalid, k + " cannot take another value");
            answered = true;
        }
        if (!answered)
            return r;
        o.resolutions = std::move(answers);
        return applyToPartition(db_, text, o, kWork, first);
    }

    /// An answer past the scenario's changes names nothing.
    void checkAnswers(const UpdateScenario& u) const {
        for (const auto& a : o_.resolutions)
            if (a.scenario == u.name &&
                (a.change < 0 || a.change >= static_cast<int>(u.changes.size())))
                throw HistoryError(Error::Invalid, "change " + std::to_string(a.change) + " of " +
                                                       u.name + " is not a conflict");
    }

    /// True when the staged model is the scenario's own and no conflict was answered.
    bool upToDate(int conflicts) const {
        return conflicts == 0 && modelHash(hashPartition(db_, kWork)) == modelHashOf(db_, head_);
    }

    static Next conflict(UpdateScenario& u, const std::string& why) {
        u.outcome = UpdateOutcome::Conflict;
        u.reason = why;
        return {};
    }

    sqlite3* db_;
    const UpdateOptions& o_;
    Actor who_;
    std::string source_, source_scenario_, label_;
    std::vector<std::string> only_;
    std::map<std::string, std::string> parent_;
    std::vector<std::string> chosen_;
    std::string head_, onto_, onto_label_; ///< Of the scenario being updated.
};

} // namespace

std::string latestUpdateBatch(sqlite3* db) {
    int n = 0;
    std::string batch;
    for (const auto& [k, b] : updateBatches(db))
        if (k > n && !undone(db, b)) {
            n = k;
            batch = b;
        }
    return batch;
}

UpdateReport updateFrom(sqlite3* db, const std::string& source_ref,
                        const std::vector<std::string>& targets, const UpdateOptions& options) {
    enable(db);
    Updater up(db, source_ref, options);
    const std::vector<std::string> order = up.targets(targets);
    const Status open = status(db);
    const bool merging = mergeInProgress(db);

    // A dry run makes every move in one transaction that is rolled back, so that a scenario
    // built on another is checked against that one's new head.
    auto check = [&] {
        UpdateReport report;
        gpkg::Transaction whole(db);
        exec(db, "PRAGMA defer_foreign_keys = ON");
        for (const auto& name : order) {
            UpdateScenario u;
            u.name = name;
            if (up.place(u, open, merging)) {
                const Next next = up.stage(u);
                if (next.step != Next::Step::None)
                    up.record(u, next, "update:check");
                u.revision_id.clear();
            }
            report.scenarios.push_back(std::move(u));
        }
        return report;
    };
    if (options.dry_run)
        return check();
    // An answer to a change that is no conflict is refused before anything is written.
    if (!options.resolutions.empty())
        check();
    UpdateReport report;

    const std::string batch = options.batch.empty() ? nextBatch(db, "update:") : options.batch;
    struct Drop {
        sqlite3* db;
        ~Drop() {
            try {
                gpkg::Transaction tx(db);
                exec(db, "PRAGMA defer_foreign_keys = ON");
                dropWork(db);
                tx.commit();
            } catch (...) {
                // Left behind, the work partition is cleared by the next update.
            }
        }
    } drop{db};
    for (const auto& name : order) {
        UpdateScenario u;
        u.name = name;
        if (up.place(u, open, merging)) {
            Next next;
            {
                gpkg::Transaction tx(db);
                exec(db, "PRAGMA defer_foreign_keys = ON");
                next = up.stage(u);
                if (next.step != Next::Step::None)
                    tx.commit();
            }
            // Engine validation: a new model that does not load is a conflict.
            std::vector<std::string> errors, warnings;
            if (next.step == Next::Step::Write && !loadPartition(db, kWork, errors, warnings)) {
                u.outcome = UpdateOutcome::Conflict;
                u.reason = "the updated model does not load" +
                           (errors.empty() ? std::string() : ": " + errors.front());
                next.step = Next::Step::None;
            }
            gpkg::Transaction tx(db);
            exec(db, "PRAGMA defer_foreign_keys = ON");
            if (next.step != Next::Step::None) {
                up.record(u, next, batch);
                report.batch_id = batch;
            }
            dropWork(db);
            tx.commit();
        }
        report.scenarios.push_back(std::move(u));
    }
    return report;
}

std::string undoUpdate(sqlite3* db, const std::string& batch_id) {
    enable(db);
    gpkg::Transaction tx(db);
    exec(db, "PRAGMA defer_foreign_keys = ON");
    std::string batch;
    if (batch_id.empty()) {
        batch = latestUpdateBatch(db);
        if (batch.empty())
            throw HistoryError(Error::NotFound, "there is no update to undo");
    } else {
        const int n = updateNumber(batch_id);
        if (n == 0)
            throw HistoryError(Error::Invalid, "'" + batch_id + "' is not an update");
        batch = batch_id.substr(0, 7) + std::to_string(n);
    }
    struct Move {
        std::string name, from, to;
    };
    std::vector<Move> moves;
    {
        auto s = prepare(db, "SELECT name, from_revision, to_revision FROM prov_ref_moves WHERE "
                             "batch_id = ?1 ORDER BY name");
        bind_text(s.get(), 1, batch);
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            moves.push_back({textOf(s.get(), 0), textOf(s.get(), 1), textOf(s.get(), 2)});
    }
    if (moves.empty())
        throw HistoryError(Error::NotFound, "there is no update " + batch);
    if (undone(db, batch))
        throw HistoryError(Error::Invalid, batch + " was undone already");
    const Status open = status(db);
    for (const auto& m : moves) {
        if (headOf(db, m.name) != m.to)
            throw HistoryError(Error::Invalid, m.name + " moved after " + batch +
                                                   ": undoing the update cannot put it back");
        if (m.name == open.scenario && (open.dirty || mergeInProgress(db)))
            throw HistoryError(Error::Dirty, "commit or discard the changes in " + m.name +
                                                 "'s working copy before undoing " + batch);
    }
    for (const auto& m : moves)
        moveScenario(db, m.name, m.from, undoOf(batch), kEngineAuthor);
    tx.commit();
    return batch;
}

void setFollow(sqlite3* db, const std::string& scenario, const std::string& source) {
    enable(db);
    const auto kindOf = [&](const std::string& name) {
        return scalar(db, "SELECT kind FROM prov_refs WHERE name = ?1", name);
    };
    const std::string kind = kindOf(scenario);
    if (kind.empty())
        throw HistoryError(Error::NotFound, "no scenario '" + scenario + "'");
    if (kind != "scenario")
        throw HistoryError(Error::Invalid,
                           "'" + scenario + "' is a milestone: only a scenario can follow");
    if (!source.empty()) {
        const std::string source_kind = kindOf(source);
        if (source_kind.empty())
            throw HistoryError(Error::NotFound, "no scenario '" + source + "'");
        if (source_kind != "scenario")
            throw HistoryError(Error::Invalid, "'" + source +
                                                   "' is a milestone, which never moves: a "
                                                   "scenario follows a scenario");
        if (source == scenario)
            throw HistoryError(Error::Invalid, "a scenario cannot follow itself");
        std::vector<std::string> seen;
        for (std::string up = source;
             !up.empty() && std::find(seen.begin(), seen.end(), up) == seen.end();
             up = scalar(db, "SELECT follows FROM prov_refs WHERE name = ?1", up)) {
            if (up == scenario)
                throw HistoryError(Error::Invalid, "'" + source + "' follows '" + scenario +
                                                       "' already, so '" + scenario +
                                                       "' cannot follow it");
            seen.push_back(up);
        }
    }
    auto s = prepare(db, "UPDATE prov_refs SET follows = NULLIF(?1, '') WHERE name = ?2");
    bind_text(s.get(), 1, source);
    bind_text(s.get(), 2, scenario);
    checked_model_step(db, s.get());
}

std::map<std::string, std::string> followedHeads(sqlite3* db) {
    std::map<std::string, std::string> out;
    if (!hasFollows(db))
        return out;
    auto s = prepare(db, "SELECT name, revision_id FROM prov_refs WHERE kind = 'scenario' AND "
                         "name IN (SELECT follows FROM prov_refs WHERE follows IS NOT NULL)");
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        out[textOf(s.get(), 0)] = textOf(s.get(), 1);
    return out;
}

UpdateReport follow(sqlite3* db, const std::map<std::string, std::string>& before,
                    const Actor& who) {
    UpdateReport report;
    std::vector<std::string> sources;
    for (const auto& [name, head] : before)
        if (const std::string now = headOf(db, name); !now.empty() && now != head)
            sources.push_back(name);
    if (sources.empty())
        return report;
    UpdateOptions o;
    o.who = who;
    o.batch = nextBatch(db, "follow:");
    std::vector<std::string> followed; // Each scenario follows once: one move a batch.
    for (std::size_t i = 0; i < sources.size(); ++i) {
        std::vector<std::string> followers;
        for (const auto& name : column(db,
                                       "SELECT name FROM prov_refs WHERE kind = 'scenario' AND "
                                       "follows = ?1 ORDER BY name",
                                       sources[i]))
            if (std::find(followed.begin(), followed.end(), name) == followed.end()) {
                followers.push_back(name);
                followed.push_back(name);
            }
        if (followers.empty())
            continue;
        UpdateReport r;
        try {
            r = updateFrom(db, sources[i], followers, o);
        } catch (const std::exception& e) {
            for (const auto& name : followers) {
                UpdateScenario u;
                u.name = name;
                u.outcome = UpdateOutcome::Conflict;
                u.reason = std::string("the follow failed: ") + e.what();
                r.scenarios.push_back(std::move(u));
            }
        }
        for (auto& u : r.scenarios) {
            if (!u.revision_id.empty()) {
                report.batch_id = o.batch;
                sources.push_back(u.name);
            }
            report.scenarios.push_back(std::move(u));
        }
    }
    return report;
}

} // namespace openswmm::scn
