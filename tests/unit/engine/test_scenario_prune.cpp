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
 * @file      test_scenario_prune.cpp
 * @brief     Pruning (phase 4, task E24): every protected revision (heads, the base, fork
 *            points, the latest update's ends) switches and reproduces its model hash after a
 *            prune; a pruned revision is refused with its date and keeps its place in the log;
 *            Undo update and a merge of the remaining scenarios still work; runs go only when
 *            asked, never from a head; a model stored again is whole; a check writes nothing;
 *            pruning twice frees nothing; compaction shrinks the file; and the foreign keys hold.
 *            The property suite runs the history on every scenario fixture.
 *
 * @details As in the other scenario tests, the file is read with this program's SQLite only
 *          while no engine handle has it open. Projects stay under data/scenario_prune_out/
 *          for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "ScenarioTestSupport.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioMerge.hpp"
#include "input/geopackage/ScenarioPrune.hpp"
#include "input/geopackage/ScenarioUpdate.hpp"

#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_scenario.h>

#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

const fs::path kOut = "scenario_prune_out";
const fs::path kBase = fs::path("provenance") / "base.inp";
const scn::Actor kAda{"Ada Modeler", "", "test_scenario_prune"};

fs::path freshDir(const fs::path& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

/// A model saved into a new project and committed as Baseline's first revision.
fs::path start(const std::string& name, const fs::path& model = kBase) {
    const fs::path gpkg = freshDir(kOut / name) / "project.gpkg";
    if (const std::string e = saveAsGeoPackage(model, gpkg, false); !e.empty())
        throw std::runtime_error(e);
    Db db(gpkg);
    scn::commit(db.get(), "Base", kAda);
    return gpkg;
}

void flipPonding(sqlite3* db) {
    exec(db, "INSERT INTO options (simulation_id, key, value) VALUES ('default', 'ALLOW_PONDING', "
             "'YES') ON CONFLICT(simulation_id, key) DO UPDATE SET value = CASE upper(value) "
             "WHEN 'YES' THEN 'NO' ELSE 'YES' END");
}

/// The first node of the working copy with a geometry; empty when there is none.
std::string firstNode(const Db& db) {
    return db.scalar("SELECT node_id FROM nodes WHERE simulation_id = 'default' AND geom IS NOT "
                     "NULL ORDER BY fid LIMIT 1");
}

/// An edit any model has: a node moved, else the ponding option flipped again.
void edit(sqlite3* db, const std::string& node, double dx) {
    if (node.empty())
        exec(db, "INSERT INTO options (simulation_id, key, value) VALUES ('default', "
                 "'MIN_SURFAREA', '" +
                     std::to_string(dx) +
                     "') ON CONFLICT(simulation_id, key) DO UPDATE SET "
                     "value = excluded.value");
    else
        moveNode(db, node, dx, 0.0);
}

std::string commitOf(sqlite3* db, const std::string& message) {
    return scn::commit(db, message, kAda).revision_id;
}

/// "message" of each revision of a ref's log, newest first.
std::vector<std::string> messages(sqlite3* db, const std::string& ref) {
    std::vector<std::string> out;
    for (const auto& r : scn::log(db, ref))
        out.push_back(r.message);
    return out;
}

/// Switch to a revision and return the working copy's hash, which switch checks against the
/// revision's.
std::string switchedHash(sqlite3* db, const std::string& ref) {
    scn::switchTo(db, ref, scn::OnDirty::Discard);
    return scn::modelHash(scn::hashPartition(db, scn::kWorkingCopy));
}

std::string modelHashOf(const Db& db, const std::string& revision) {
    return db.scalar("SELECT s.model_hash FROM prov_revisions r JOIN prov_snapshots s USING "
                     "(snapshot_id) WHERE r.revision_id = '" +
                     revision + "'");
}

/// The message of a refused call, or "" when it did not throw Pruned.
template <class F> std::string prunedMessage(F&& call) {
    try {
        call();
    } catch (const scn::HistoryError& e) {
        return e.code() == scn::Error::Pruned ? e.what() : std::string();
    }
    return {};
}

/// The history most tests share. Baseline: r1 Base, r2 Ponding, r3 Moved, r4 Moved again (its
/// head and the base). Alt branches at r3 with one revision, a1. r3 is the fork point; r1 and
/// r2 are what a prune frees. Most tables of r2 to r4 and a1 are held by r1.
struct History {
    fs::path gpkg;
    std::string r1, r2, r3, r4, a1;
};

History branched(const std::string& name, const fs::path& model = kBase) {
    History h;
    h.gpkg = start(name, model);
    Db db(h.gpkg);
    const std::string node = firstNode(db);
    h.r1 = db.scalar("SELECT base_revision_id FROM prov_head");
    flipPonding(db.get());
    h.r2 = commitOf(db.get(), "Ponding");
    edit(db.get(), node, 3.0);
    h.r3 = commitOf(db.get(), "Moved");
    scn::createScenario(db.get(), "Alt", h.r3);
    scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
    edit(db.get(), node, -5.0);
    h.a1 = commitOf(db.get(), "Alt moved");
    scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse);
    edit(db.get(), node, 7.0);
    h.r4 = commitOf(db.get(), "Moved again");
    return h;
}

std::set<std::string> revisionIds(const scn::PruneReport& r) {
    std::set<std::string> out;
    for (const auto& v : r.revisions)
        out.insert(v.revision_id);
    return out;
}

/// Add a run row as linkRun() leaves it, with one summary result.
void addRun(sqlite3* db, const std::string& run, const std::string& revision,
            const std::string& created_at, const std::string& parent = {}) {
    exec(db, "INSERT INTO simulations (simulation_id, name, created_at, engine_version, status, "
             "revision_id, model_snapshot, parent_run_id) SELECT '" +
                 run + "', '" + run + "', '" + created_at + "', 'test', 'complete', '" + revision +
                 "', snapshot_id, " + (parent.empty() ? "NULL" : "'" + parent + "'") +
                 " FROM prov_revisions WHERE revision_id = '" + revision + "'");
    exec(db, "INSERT INTO result_summary (simulation_id, object_type, object_id, variable_id, "
             "value) VALUES ('" +
                 run + "', 'node', 'J1', 1, 1.0)");
}

} // namespace

// A prune frees r1 and r2 and nothing else; every protected revision switches and reproduces its
// hash; a pruned one is refused with its date, still compares with its parent, and keeps its
// place and message in the log; a merge of the remaining scenarios still works; the foreign
// keys hold; and a second prune frees nothing.
TEST(ScenarioPrune, ProtectedRevisionsSwitchAndPrunedOnesAreRefused) {
    const History h = branched("protected");
    Db db(h.gpkg);
    const std::vector<std::string> log_before = messages(db.get(), scn::kFirstScenario);
    const scn::PruneReport check = scn::pruneCheck(db.get(), {});
    EXPECT_EQ(revisionIds(check), (std::set<std::string>{h.r1, h.r2}));
    EXPECT_EQ(check.snapshots.size(), 2u);
    EXPECT_GT(check.model_rows, 0);
    EXPECT_TRUE(check.runs.empty());

    const scn::PruneReport done = scn::prune(db.get(), {});
    EXPECT_EQ(revisionIds(done), revisionIds(check));
    EXPECT_EQ(done.model_rows, check.model_rows);
    EXPECT_GT(done.free_bytes, check.free_bytes) << "freed pages stay in the file";
    EXPECT_EQ(rows(db.get(), "PRAGMA foreign_key_check"), std::vector<std::string>{});
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_snapshots WHERE pruned_at IS NOT NULL"), "2");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_object_hashes WHERE snapshot_id IN (SELECT "
                        "snapshot_id FROM prov_revisions WHERE revision_id IN ('" +
                        h.r1 + "', '" + h.r2 + "'))"),
              "0");

    for (const auto& r : {h.r3, h.a1, h.r4})
        EXPECT_EQ(switchedHash(db.get(), r), modelHashOf(db, r)) << r;
    EXPECT_EQ(switchedHash(db.get(), "Alt"), modelHashOf(db, h.a1));
    EXPECT_EQ(switchedHash(db.get(), scn::kFirstScenario), modelHashOf(db, h.r4));

    const std::string today = db.scalar("SELECT date('now')");
    int n = 0;
    for (const auto& r : {h.r1, h.r2}) {
        EXPECT_EQ(prunedMessage([&] { scn::switchTo(db.get(), r, scn::OnDirty::Discard); }),
                  "This revision's model was pruned on " + today)
            << r;
        EXPECT_NE(prunedMessage([&] { scn::compare(db.get(), r, h.r4); }), "");
        const std::string name = "Pruned" + std::to_string(++n);
        scn::createScenario(db.get(), name, r);
        EXPECT_NE(prunedMessage([&] { scn::switchTo(db.get(), name, scn::OnDirty::Discard); }), "")
            << "a scenario on a pruned revision cannot be opened";
    }
    EXPECT_FALSE(scn::compare(db.get(), h.r1, h.r2).empty())
        << "a revision still compares with its parent: its stored changes describe it";
    EXPECT_EQ(scn::status(db.get()).base_revision_id, h.r4) << "the refusals wrote nothing";
    EXPECT_EQ(messages(db.get(), scn::kFirstScenario), log_before);

    const scn::MergeState merge = scn::mergeCheck(db.get(), "Alt", kAda);
    EXPECT_EQ(merge.ancestor, h.r3) << "the fork point is kept for the merge";

    const scn::PruneReport again = scn::prune(db.get(), {});
    EXPECT_TRUE(again.snapshots.empty());
    EXPECT_EQ(again.model_rows, 0);
}

// The latest update's ends are kept, so Undo update still works after a prune.
TEST(ScenarioPrune, UndoOfTheLatestUpdateStillWorks) {
    const fs::path gpkg = start("undo_update");
    Db db(gpkg);
    const std::string r1 = db.scalar("SELECT base_revision_id FROM prov_head");
    scn::createScenario(db.get(), "Alt", r1);
    scn::switchTo(db.get(), "Alt", scn::OnDirty::Refuse);
    moveNode(db.get(), "J1", 2.0, 0.0);
    const std::string a1 = commitOf(db.get(), "Alt moved J1");
    scn::switchTo(db.get(), scn::kFirstScenario, scn::OnDirty::Refuse);
    flipPonding(db.get());
    commitOf(db.get(), "Ponding");
    const scn::UpdateReport update = scn::updateFrom(db.get(), scn::kFirstScenario, {"Alt"}, {});
    ASSERT_FALSE(update.batch_id.empty());

    const scn::PruneReport report = scn::prune(db.get(), {});
    EXPECT_FALSE(revisionIds(report).count(a1)) << "Alt's head before the update is kept";
    EXPECT_EQ(scn::undoUpdate(db.get(), ""), update.batch_id);
    EXPECT_EQ(db.scalar("SELECT revision_id FROM prov_refs WHERE name = 'Alt'"), a1);
    EXPECT_EQ(switchedHash(db.get(), "Alt"), modelHashOf(db, a1));
}

// Runs go only when asked and old enough; never one on a head, nor one a kept run started
// from; keep_latest_run keeps the newest of each revision; a deleted run takes its results.
TEST(ScenarioPrune, RunsGoOnlyWhenAskedAndNeverFromAHead) {
    const fs::path gpkg = start("runs");
    Db db(gpkg);
    const std::string r1 = db.scalar("SELECT base_revision_id FROM prov_head");
    addRun(db.get(), "run_a", r1, "2020-01-01T00:00:00Z");
    addRun(db.get(), "run_b", r1, "2020-02-01T00:00:00Z");
    flipPonding(db.get());
    const std::string r2 = commitOf(db.get(), "Ponding");
    addRun(db.get(), "run_head", r2, "2020-03-01T00:00:00Z");

    auto removed = [](const scn::PruneReport& r) {
        std::set<std::string> out;
        for (const auto& run : r.runs)
            if (run.removed)
                out.insert(run.run_id);
        return out;
    };
    const scn::PruneReport plain = scn::pruneCheck(db.get(), {});
    ASSERT_EQ(plain.runs.size(), 2u) << "the runs off a head are listed, not the head's";
    EXPECT_TRUE(removed(plain).empty()) << "without being asked, no run goes";
    EXPECT_FALSE(revisionIds(plain).count(r1)) << "a kept run keeps its revision's model";

    scn::PruneOptions asked;
    asked.runs_older_than_days = 30;
    EXPECT_EQ(removed(scn::pruneCheck(db.get(), asked)), (std::set<std::string>{"run_a", "run_b"}));
    asked.runs_older_than_days = 1e6;
    EXPECT_TRUE(removed(scn::pruneCheck(db.get(), asked)).empty()) << "none that old";
    asked.runs_older_than_days = 0;
    asked.keep_latest_run = true;
    EXPECT_EQ(removed(scn::pruneCheck(db.get(), asked)), (std::set<std::string>{"run_a"}));
    exec(db.get(), "UPDATE simulations SET parent_run_id = 'run_a' WHERE simulation_id = "
                   "'run_head'");
    asked.keep_latest_run = false;
    EXPECT_EQ(removed(scn::pruneCheck(db.get(), asked)), (std::set<std::string>{"run_b"}))
        << "a run a kept run started from stays";

    const scn::PruneReport done = scn::prune(db.get(), asked);
    EXPECT_EQ(removed(done), (std::set<std::string>{"run_b"}));
    EXPECT_EQ(db.scalar("SELECT group_concat(simulation_id) FROM (SELECT simulation_id FROM "
                        "result_summary ORDER BY 1)"),
              "run_a,run_head");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = 'run_b'"), "0");
    EXPECT_FALSE(revisionIds(done).count(r1)) << "run_a still uses r1's model";
    EXPECT_EQ(rows(db.get(), "PRAGMA foreign_key_check"), std::vector<std::string>{});
}

// A model whose snapshot was pruned, committed again, is stored whole: the new revision and the
// pruned one with the same model both switch.
TEST(ScenarioPrune, AModelStoredAgainAfterAPruneIsWhole) {
    const fs::path gpkg = start("stored_again");
    Db db(gpkg);
    const std::string r1 = db.scalar("SELECT base_revision_id FROM prov_head");
    flipPonding(db.get());
    commitOf(db.get(), "Ponding");
    EXPECT_EQ(revisionIds(scn::prune(db.get(), {})), (std::set<std::string>{r1}));
    flipPonding(db.get());
    const std::string r3 = commitOf(db.get(), "Ponding back");
    EXPECT_EQ(modelHashOf(db, r3), modelHashOf(db, r1));
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_snapshots WHERE pruned_at IS NOT NULL"), "0");
    EXPECT_EQ(switchedHash(db.get(), r1), modelHashOf(db, r1));
    EXPECT_EQ(rows(db.get(), "PRAGMA foreign_key_check"), std::vector<std::string>{});
}

// A check writes nothing; a prune with compaction shrinks the file on disk.
TEST(ScenarioPrune, ACheckWritesNothingAndCompactionShrinksTheFile) {
    const History h = branched("compact");
    {
        Db db(h.gpkg);
        const std::string before = contentOf(h.gpkg);
        const scn::PruneReport check = scn::pruneCheck(db.get(), {});
        EXPECT_FALSE(check.snapshots.empty());
        EXPECT_EQ(contentOf(h.gpkg), before) << "a check changes no table";
    }
    const auto size_before = fs::file_size(h.gpkg);
    {
        Db db(h.gpkg);
        scn::PruneOptions compact;
        compact.compact = true;
        const scn::PruneReport done = scn::prune(db.get(), compact);
        EXPECT_GT(done.compacted_bytes, 0);
        EXPECT_LT(done.compacted_bytes, done.file_bytes);
    }
    EXPECT_LT(fs::file_size(h.gpkg), size_before);
}

/// The kept counts, in PruneKept's order.
std::vector<int> counts(const scn::PruneKept& k) {
    return {k.heads,       k.milestones, k.runs,  k.patches, k.update,
            k.attachments, k.merge,      k.forks, k.shared,  k.pruned};
}

// Every revision is counted once: freed, or kept under its first reason. After a prune the freed
// ones count as pruned.
TEST(ScenarioPrune, KeptRevisionsAreCountedOnceUnderTheirFirstReason) {
    const History h = branched("kept");
    Db db(h.gpkg);
    auto total = [](const scn::PruneReport& r) {
        const std::vector<int> n = counts(r.kept);
        return std::accumulate(n.begin(), n.end(), static_cast<int>(r.revisions.size()));
    };
    const scn::PruneReport plain = scn::pruneCheck(db.get(), {});
    EXPECT_EQ(counts(plain.kept), (std::vector<int>{2, 0, 0, 0, 0, 0, 0, 1, 0, 0}))
        << "two heads and their fork point";
    EXPECT_EQ(total(plain), 5);

    addRun(db.get(), "run_r2", h.r2, "2020-01-01T00:00:00Z");
    addRun(db.get(), "run_r4", h.r4, "2020-01-01T00:00:00Z");
    exec(db.get(), "INSERT INTO prov_refs (name, kind, revision_id, created_at, updated_at) VALUES "
                   "('Issued', 'milestone', '" +
                       h.r3 + "', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
    const scn::PruneReport kept = scn::pruneCheck(db.get(), {});
    EXPECT_EQ(counts(kept.kept), (std::vector<int>{2, 1, 1, 0, 0, 0, 0, 0, 0, 0}))
        << "the fork point is a milestone first; a head's run adds nothing";
    EXPECT_EQ(total(kept), 5);

    scn::PruneOptions runs_only;
    runs_only.runs_older_than_days = 0;
    runs_only.keep_models = true;
    const scn::PruneReport models_kept = scn::prune(db.get(), runs_only);
    EXPECT_TRUE(models_kept.snapshots.empty());
    EXPECT_EQ(models_kept.model_bytes, 0);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = 'run_r2'"), "0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM prov_snapshots WHERE pruned_at IS NOT NULL"), "0");

    scn::prune(db.get(), {});
    const scn::PruneReport after = scn::pruneCheck(db.get(), {});
    EXPECT_EQ(counts(after.kept), (std::vector<int>{2, 1, 0, 0, 0, 0, 0, 0, 0, 2}));
    EXPECT_EQ(total(after), 5);
}

// The sizes a check gives are close to what the file loses: a run's rows first, then the models
// of old revisions. A table handed to a revision that stays is not counted.
TEST(ScenarioPrune, SizesAreCloseToWhatTheFileLoses) {
    const fs::path gpkg = start("sizes");
    Db db(gpkg);
    auto fileBytes = [&] {
        exec(db.get(), "VACUUM");
        return std::stod(db.scalar("PRAGMA page_count")) * std::stod(db.scalar("PRAGMA page_size"));
    };
    const std::string r1 = db.scalar("SELECT base_revision_id FROM prov_head");
    addRun(db.get(), "run_old", r1, "2020-01-01T00:00:00Z");
    exec(db.get(), "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < "
                   "40000) INSERT INTO result_timeseries (simulation_id, object_type, object_id, "
                   "variable_id, elapsed_time, value) SELECT 'run_old', 'node', 'J' || (i % 7), "
                   "i % 5, 40000.0 + i / 288.0, i * 0.37 FROM n");
    // Every revision holds its own time series, and shares the other tables with the first.
    for (int k = 0; k < 4; ++k) {
        exec(db.get(), "DELETE FROM input_timeseries WHERE simulation_id = 'default' AND "
                       "series_id = 'LONG'");
        exec(db.get(), "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < "
                       "8000) INSERT INTO input_timeseries (simulation_id, series_id, timestamp, "
                       "value, ordinal, is_relative) SELECT 'default', 'LONG', (i / 4) || ':' || "
                       "(i % 4 * 15), i * " +
                           std::to_string(k + 1) + ".5, i, 1 FROM n");
        commitOf(db.get(), "Series " + std::to_string(k));
    }

    const double before = fileBytes();
    scn::PruneOptions runs_only;
    runs_only.runs_older_than_days = 0;
    runs_only.keep_models = true;
    const scn::PruneReport runs = scn::prune(db.get(), runs_only);
    ASSERT_EQ(runs.runs.size(), 1u);
    const double between = fileBytes();
    EXPECT_NEAR(static_cast<double>(runs.runs[0].bytes), before - between,
                0.2 * (before - between));

    const scn::PruneReport models = scn::prune(db.get(), {});
    EXPECT_EQ(models.revisions.size(), 4u);
    const double after = fileBytes();
    EXPECT_NEAR(static_cast<double>(models.model_bytes), between - after, 0.2 * (between - after));
}

// The C calls report the prune, refuse NULL arguments, and a switch to a pruned revision fails
// with SWMM_SCN_ERR_PRUNED.
TEST(ScenarioPrune, TheCApiReportsAndRefuses) {
    const History h = branched("c_api");
    SWMM_Gpkg g = swmm_gpkg_open(h.gpkg.string().c_str());
    ASSERT_NE(g, nullptr);
    SWMM_ScnPruneReport report = nullptr;
    EXPECT_EQ(swmm_scn_prune_check(g, nullptr, nullptr), SWMM_SCN_ERR_INVALID);
    ASSERT_EQ(swmm_scn_prune_check(g, nullptr, &report), SWMM_SCN_OK);
    SWMM_ScnPruneSummary summary{};
    ASSERT_EQ(swmm_scn_prune_summary(report, &summary), SWMM_SCN_OK);
    EXPECT_EQ(summary.snapshots, 2);
    EXPECT_EQ(summary.revisions, 2);
    EXPECT_EQ(summary.runs, 0);
    EXPECT_EQ(summary.compacted_bytes, -1);
    ASSERT_EQ(swmm_scn_prune_revision_count(report), 2);
    SWMM_ScnPrunedRevision first{};
    ASSERT_EQ(swmm_scn_prune_revision_get(report, 0, &first), SWMM_SCN_OK);
    EXPECT_EQ(std::string(first.revision_id), h.r1);
    EXPECT_EQ(std::string(first.message), "Base");
    EXPECT_EQ(swmm_scn_prune_revision_get(report, 2, &first), SWMM_SCN_ERR_INVALID);
    EXPECT_EQ(swmm_scn_prune_run_count(report), 0);
    EXPECT_EQ(swmm_scn_prune_summary(nullptr, &summary), SWMM_SCN_ERR_INVALID);
    EXPECT_GT(summary.model_bytes, 0);
    SWMM_ScnPruneKept kept{};
    ASSERT_EQ(swmm_scn_prune_kept(report, &kept), SWMM_SCN_OK);
    EXPECT_EQ(kept.heads, 2);
    EXPECT_EQ(kept.forks, 1);
    EXPECT_EQ(swmm_scn_prune_kept(nullptr, &kept), SWMM_SCN_ERR_INVALID);
    swmm_scn_prune_free(report);
    swmm_scn_prune_free(nullptr);

    report = nullptr;
    ASSERT_EQ(swmm_scn_prune(g, nullptr, &report), SWMM_SCN_OK);
    ASSERT_EQ(swmm_scn_prune_summary(report, &summary), SWMM_SCN_OK);
    EXPECT_EQ(summary.revisions, 2);
    swmm_scn_prune_free(report);
    EXPECT_EQ(swmm_scn_switch(g, h.r1.c_str(), SWMM_SCN_DISCARD), SWMM_SCN_ERR_PRUNED);
    swmm_gpkg_close(g);
}

class ScenarioPruneModels : public ::testing::TestWithParam<fs::path> {};

// On every model: the shared history, pruned. The protected revisions switch and reproduce their
// hashes, the pruned ones are refused, the log keeps its messages, the foreign keys hold, and a
// second prune frees nothing.
TEST_P(ScenarioPruneModels, ProtectedRevisionsSurviveAndPrunedOnesAreRefused) {
    const fs::path model = GetParam();
    const History h = branched("models/" + caseName(model), model);
    Db db(h.gpkg);
    const std::vector<std::string> log_before = messages(db.get(), scn::kFirstScenario);
    const scn::PruneReport done = scn::prune(db.get(), {});
    EXPECT_EQ(revisionIds(done), (std::set<std::string>{h.r1, h.r2}));
    EXPECT_EQ(rows(db.get(), "PRAGMA foreign_key_check"), std::vector<std::string>{});
    for (const auto& r : {h.r3, h.a1, h.r4})
        EXPECT_EQ(switchedHash(db.get(), r), modelHashOf(db, r)) << r;
    for (const auto& r : {h.r1, h.r2})
        EXPECT_NE(prunedMessage([&] { scn::switchTo(db.get(), r, scn::OnDirty::Discard); }), "")
            << r;
    EXPECT_EQ(messages(db.get(), scn::kFirstScenario), log_before);
    EXPECT_TRUE(scn::prune(db.get(), {}).snapshots.empty());
}

INSTANTIATE_TEST_SUITE_P(Models, ScenarioPruneModels, ::testing::ValuesIn(corpusModels()),
                         [](const ::testing::TestParamInfo<fs::path>& info) {
                             return caseName(info.param) + "_" + std::to_string(info.index);
                         });
