"""Tests for the scenario and revision history bindings (``History``).

``History`` is a thin layer over ``openswmm_scenario.h``; these tests check
that each call reaches the engine and that its results and errors come back
as Python values. The engine's own tests cover the history rules.

Each test saves the site drainage example as a project under
``tests/_artifacts/``. The working copy is edited with ``sqlite3`` only while
the project is closed, so two SQLite libraries never hold the file at once.
"""

import json
import os
import shutil
import sqlite3
import unittest

from openswmm.engine import HAS_GEOPACKAGE

if HAS_GEOPACKAGE:
    from openswmm.engine import (ExportFile, ExportReport, GeoPackage, History, HistoryError,
                                 GeoPackageError, Solver, apply_patch_to_inp, inspect_patch)

from tests._paths import SITE_DRAINAGE_INP, TESTS_DIR, artifact_dir
from tests.engine._solver_cases import EngineSolverCase

# Written by an engine from before history (see the engine's run lifecycle tests).
PRE_PROVENANCE_GPKG = os.path.join(
    TESTS_DIR, "..", "..", "tests", "unit", "engine", "data", "provenance",
    "pre_provenance.gpkg")


@unittest.skipIf(not HAS_GEOPACKAGE, "GeoPackage bindings not built")
class HistoryCase(EngineSolverCase):

    def project(self, name="project.gpkg"):
        """Save the example as a project and return its path."""
        path = os.path.join(artifact_dir(self), name)
        for stale in (path, path + "-wal", path + "-shm"):
            if os.path.exists(stale):
                os.remove(stale)
        self.opened_solver().write_geopackage(path)
        return path

    def open(self, path):
        gpkg = GeoPackage(path)
        self.addCleanup(gpkg.close)
        return gpkg, History(gpkg)

    @staticmethod
    def edit(gpkg, path, sql):
        """Edit the working copy of a closed project."""
        gpkg.close()
        con = sqlite3.connect(path)
        try:
            con.execute(sql)
            con.commit()
        finally:
            con.close()

    ALLOW_PONDING = ("UPDATE options SET value = 'YES' "
                     "WHERE simulation_id = 'default' AND key = 'ALLOW_PONDING'")
    NO_PONDING = ("UPDATE options SET value = 'NO' "
                  "WHERE simulation_id = 'default' AND key = 'ALLOW_PONDING'")


class TestCommitAndLog(HistoryCase):

    def test_commit_status_and_log(self):
        gpkg, history = self.open(self.project())
        history.enable()
        status = history.status()
        self.assertTrue(status.has_working_copy)
        self.assertTrue(status.dirty)
        self.assertEqual(status.scenario, "")
        self.assertEqual(len(status.model_hash), 64)
        self.assertGreater(status.objects, 10)

        first = history.commit("Imported", author="Ada Modeler",
                               agent_session="script-1", app="test_history")
        self.assertEqual(len(first), 64)
        self.assertEqual(history.commit("Again", author="Ada Modeler"), first)
        status = history.status()
        self.assertFalse(status.dirty)
        self.assertEqual(status.scenario, "Baseline")
        self.assertEqual(status.base_revision_id, first)

        log = history.log()
        self.assertEqual(len(log), 1)
        self.assertEqual(log[0].revision_id, first)
        self.assertEqual(log[0].snapshot_id, "m:" + log[0].model_hash)
        self.assertEqual(log[0].kind, "edit")
        self.assertEqual(log[0].message, "Imported")
        self.assertEqual(log[0].author, "Ada Modeler")
        self.assertEqual(log[0].agent_session, "script-1")
        self.assertEqual(log[0].app, "test_history")
        self.assertIsNone(log[0].rebased_from)
        self.assertEqual(log[0].parents, [])
        self.assertEqual(log[0].scenarios, ["Baseline"])
        self.assertEqual(log[0].milestones, [])
        self.assertEqual(log[0].runs, [])
        # A history call shares the project's handle.
        self.assertEqual(gpkg.query_int("SELECT count(*) FROM prov_revisions"), 1)


class TestScenarios(HistoryCase):

    def test_create_tag_switch_and_compare(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        history.create("Alt A")
        history.tag("Submitted", note="Permit set")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)

        status = history.status()
        self.assertTrue(status.dirty)
        self.assertEqual(status.modified, 1)
        changes = history.compare()
        self.assertEqual(len(changes), 1)
        self.assertEqual(changes[0].object_kind, "option")
        self.assertEqual(changes[0].object_id, "ALLOW_PONDING")
        self.assertEqual(changes[0].change, "modified")
        self.assertEqual((changes[0].old_value, changes[0].new_value), ("NO", "YES"))
        self.assertIsNone(changes[0].extent)
        self.assertFalse(changes[0].display_units)

        # Alt A starts where the working copy does, so the switch keeps the edit.
        history.switch("Alt A")
        status = history.status()
        self.assertEqual((status.scenario, status.dirty), ("Alt A", True))
        second = history.commit("Allowed ponding", author="Ada Modeler")
        history.switch("Baseline")
        self.assertEqual(history.status().base_revision_id, first)
        self.assertEqual(len(history.compare("Baseline", "Alt A")), 1)
        self.assertEqual(history.compare(first, second), history.compare("Submitted", "Alt A"))

        refs = {ref.name: ref for ref in history.refs()}
        self.assertEqual(sorted(refs), ["Alt A", "Baseline", "Submitted"])
        self.assertEqual(refs["Alt A"].revision_id, second)
        self.assertEqual(refs["Baseline"].revision_id, first)
        self.assertEqual(refs["Submitted"].kind, "milestone")
        self.assertEqual(refs["Submitted"].description, "Permit set")
        self.assertEqual([r.revision_id for r in history.log("Alt A")], [second, first])
        self.assertEqual(history.log(second[:8])[0].parents, [first])

        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        with self.assertRaises(HistoryError) as caught:
            history.switch("Alt A")
        self.assertEqual(caught.exception.reason, "dirty")
        self.assertIsInstance(caught.exception, GeoPackageError)

    def test_park_and_discard(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        history.create("Alt A")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        second = history.commit("Allowed ponding", author="Ada Modeler")
        history.switch("Alt A")

        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        history.switch("Baseline", on_dirty="park")
        status = history.status()
        self.assertEqual((status.base_revision_id, status.dirty), (second, False))
        self.assertEqual(gpkg.query_int("SELECT count(*) FROM prov_revisions"), 3)

        self.edit(gpkg, path, self.NO_PONDING)
        gpkg, history = self.open(path)
        history.switch("Alt A", on_dirty="discard")
        status = history.status()
        self.assertEqual((status.base_revision_id, status.dirty), (first, False))
        self.assertEqual(gpkg.query_int("SELECT count(*) FROM prov_revisions"), 3)

    def test_park_names_its_author(self):
        path = self.project()
        gpkg, history = self.open(path)
        history.commit("Imported", author="Ada Modeler")
        history.create("Alt A")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        history.commit("Allowed ponding", author="Ada Modeler")

        # The parked revision is by the author given; its journal entry keeps its own.
        self.edit(gpkg, path, self.NO_PONDING)
        gpkg, history = self.open(path)
        history.journal_append("s1", "Stopped ponding", author="Ben Reviewer",
                               agent_session="agent-7")
        for nobody in ({"author": ""}, {"app": "test_history"}, {"agent_session": "script-1"}):
            with self.assertRaises(HistoryError) as caught:
                history.switch("Alt A", on_dirty="park", **nobody)
            self.assertEqual(caught.exception.reason, "invalid")
        self.assertTrue(history.status().dirty)
        history.switch("Alt A", on_dirty="park", author="Ada Modeler",
                       agent_session="script-1", app="test_history")
        self.assertEqual((history.status().scenario, history.status().dirty), ("Alt A", False))
        self.assertEqual(gpkg.query_int(
            "SELECT count(*) FROM prov_revisions r JOIN prov_journal j "
            "ON j.revision_id = r.revision_id WHERE r.message LIKE 'Parked%' "
            "AND r.author = 'Ada Modeler' AND r.agent_session = 'script-1' "
            "AND r.app = 'test_history' AND j.actor = 'Ben Reviewer' "
            "AND j.agent_session = 'agent-7'"), 1)

        # Without one it is by the newest entry's author, or the engine when there is none.
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        history.switch("Baseline", on_dirty="park")
        self.assertEqual(gpkg.query_int(
            "SELECT count(*) FROM prov_revisions WHERE message LIKE 'Parked%' "
            "AND author = 'openswmm.engine'"), 1)

    def test_revert_and_description(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        history.create("Alt A", description="Upsized trunk")
        refs = {ref.name: ref for ref in history.refs()}
        self.assertEqual(refs["Alt A"].description, "Upsized trunk")
        self.assertIsNone(refs["Baseline"].description)

        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        second = history.commit("Allowed ponding", author="Ada Modeler")
        third = history.revert(second, None, author="Ada Modeler")
        log = history.log()
        self.assertEqual(log[0].revision_id, third)
        self.assertEqual((log[0].kind, log[0].message), ("revert", 'Revert "Allowed ponding"'))
        self.assertEqual(log[0].parents, [second])
        self.assertEqual(history.compare(first, third), [])
        self.assertEqual(history.revert(second, "Again", author="Ada Modeler"), third)
        with self.assertRaises(HistoryError) as caught:
            history.revert(first, None, author="Ada Modeler")
        self.assertEqual(caught.exception.reason, "invalid")

    def test_errors_name_their_reason(self):
        gpkg, history = self.open(self.project())
        history.commit("Imported", author="Ada Modeler")
        cases = [(lambda: history.switch("no such ref"), "not_found"),
                 (lambda: history.create("Baseline"), "exists"),
                 (lambda: history.create(""), "invalid"),
                 (lambda: history.log("no such ref"), "not_found"),
                 (lambda: history.compare("Baseline", "nowhere"), "not_found"),
                 (lambda: history.run_revision("no such run"), "not_found")]
        for call, reason in cases:
            with self.assertRaises(HistoryError) as caught:
                call()
            self.assertEqual(caught.exception.reason, reason)
            self.assertTrue(str(caught.exception))
        with self.assertRaises(ValueError):
            history.switch("Baseline", on_dirty="stash")


class TestJournal(HistoryCase):

    def test_append_undo_redo_and_draft(self):
        path = self.project()
        gpkg, history = self.open(path)
        history.commit("Imported", author="Ada Modeler")
        history.journal_append("s1", "Raised invert of J1", author="Ada Modeler",
                               object_refs=[{"kind": "node", "id": "J1"}])
        history.journal_append("s1", "Allowed ponding", author="Ada Modeler",
                               agent_session="mcp-1", app="openswmm.mcp")
        self.assertEqual(history.journal_draft(), "Raised invert of J1; Allowed ponding")
        self.assertEqual(history.journal_undo("s1"), 2)
        self.assertEqual(history.journal_draft(), "Raised invert of J1")
        self.assertEqual(history.journal_redo("s1"), 2)
        self.assertEqual(history.journal_redo("s1"), 0)
        self.assertEqual(gpkg.query_int(
            "SELECT count(*) FROM prov_journal WHERE object_refs LIKE '%J1%'"), 1)
        with self.assertRaises(HistoryError) as caught:
            history.journal_append("s1", "x", author="")
        self.assertEqual(caught.exception.reason, "invalid")

        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        second = history.commit(history.journal_draft(), author="Ada Modeler")
        self.assertEqual(history.journal_draft(), "")
        self.assertEqual(gpkg.query_int(
            f"SELECT count(*) FROM prov_journal WHERE revision_id = '{second}'"), 2)

    def test_entries_stay_whole(self):
        path = self.project()
        gpkg, history = self.open(path)
        history.commit("Imported", author="Ada Modeler")
        history.journal_append("s1", "Raised J1; lowered J2", author="Ada Modeler",
                               object_refs=[{"kind": "node", "id": "J1"}])
        history.journal_append("s1", "Allowed ponding", author="Ada Modeler",
                               agent_session="mcp-1", app="openswmm.mcp")
        history.journal_append("s1", "Moved J1", author="Ada Modeler")
        history.journal_undo("s1")
        entries = history.journal()
        self.assertEqual([e.description for e in entries],
                         ["Raised J1; lowered J2", "Allowed ponding", "Moved J1"])
        self.assertEqual([e.undone for e in entries], [False, False, True])
        self.assertEqual(entries[0].actor, "Ada Modeler")
        self.assertIn('"J1"', entries[0].object_refs)
        self.assertEqual(entries[1].agent_session, "mcp-1")
        self.assertIsNone(entries[0].revision_id)
        self.assertRegex(entries[0].at, r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")

        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        second = history.commit("Ponding", author="Ada Modeler")
        self.assertEqual([e.seq for e in history.journal(second)], [1, 2])
        self.assertEqual([e.description for e in history.journal()], ["Moved J1"])


class TestPatches(HistoryCase):

    def test_text_file_inspect_and_filters(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        text = history.patch_text()
        self.assertTrue(text.startswith("SWMMPATCH 1\npatch-id:  "))
        self.assertIn("\n@ option ALLOW_PONDING modify\n", text)
        self.assertIn("\n  options.value        NO -> YES\n", text)
        second = history.commit("Allowed ponding", author="Ben Reviewer")

        patch = os.path.join(artifact_dir(self), "ponding.swmmpatch")
        history.patch_create(patch, first, "Baseline")
        info = inspect_patch(patch)
        self.assertTrue(info.verified)
        self.assertEqual(info.patch_id, text[23:87],
                         "the working copy's patch and the revision's patch have one body")
        self.assertEqual((info.title, info.author, info.agent),
                         ("Allowed ponding", "Ben Reviewer", ""))
        self.assertEqual((info.from_revision, info.to_revision), (first, second))
        self.assertEqual((info.schema, info.hash_version, info.units), ("1.4.0", 1, "US"))
        self.assertEqual((info.changes, info.modified, info.added), (1, 1, 0))

        # Filters, and a title and author of the caller's.
        self.assertIn("\nchanges:   0\n", history.patch_text(first, second, kinds=["node", "link"]))
        text = history.patch_text(first, second, ids=["ALLOW_PONDING"], title="Ponding only",
                                  author="Cy Checker", agent_session="mcp-2")
        self.assertIn("\ntitle:     Ponding only\nauthor:    Cy Checker\nagent:     mcp-2\n", text)
        self.assertIn("\nchanges:   1\n", text)

        with self.assertRaises(HistoryError) as caught:
            history.patch_text(first, "nowhere")
        self.assertEqual(caught.exception.reason, "not_found")
        bad = os.path.join(artifact_dir(self), "bad.swmmpatch")
        with open(bad, "w", encoding="utf-8") as f:
            f.write("SWMMPATCH 1\nmood:      calm\n")
        with self.assertRaises(HistoryError) as caught:
            inspect_patch(bad)
        self.assertEqual(caught.exception.reason, "invalid")
        self.assertIn("line 2: ", str(caught.exception))
        with self.assertRaises(HistoryError) as caught:
            inspect_patch(os.path.join(artifact_dir(self), "missing.swmmpatch"))
        self.assertEqual(caught.exception.reason, "error")


    def ponding_patch(self):
        """A patch that sets ALLOW_PONDING from NO to YES, made in its own project."""
        path = self.project("source.gpkg")
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        history.commit("Allowed ponding", author="Ada Modeler")
        patch = os.path.join(artifact_dir(self), "ponding.swmmpatch")
        history.patch_create(patch, first, "Baseline")
        gpkg.close()
        return patch

    def test_check_apply_and_apply_again(self):
        patch = self.ponding_patch()
        gpkg, history = self.open(self.project())
        report = history.check_patch(patch)
        self.assertEqual((report.clean, report.conflicts, report.written), (1, 0, 0))
        self.assertEqual(report.title, "Allowed ponding")
        change = report.changes[0]
        self.assertEqual((change.object_kind, change.object_id, change.table_name,
                          change.column_name, change.expected, change.patch,
                          change.status, change.action),
                         ("option", "ALLOW_PONDING", "options", "value", "NO", "YES", "clean",
                          "write"))
        self.assertEqual((change.matched_by, change.match_distance), ("id", None))

        report = history.apply_patch(patch, commit=True, author="Ben Reviewer", app="test")
        self.assertTrue(report.applied)
        self.assertEqual(report.written, 1)
        self.assertEqual(len(report.revision_id), 64)
        self.assertFalse(history.status().dirty)
        self.assertEqual([r.kind for r in history.log()][:2], ["patch", "import"])

        again = history.apply_patch(patch, commit=True, author="Ben Reviewer")
        self.assertFalse(again.applied)
        self.assertEqual((again.already, again.written), (1, 0))
        self.assertEqual(again.applied_in, report.revision_id)
        self.assertTrue(any("applied before" in w for w in again.warnings))

        back = history.apply_patch(patch, reverse=True, author="Ben Reviewer")
        self.assertTrue(back.applied)
        self.assertEqual(back.changes[0].patch, "NO")

    def test_three_way_needs_the_from_revision(self):
        patch = self.ponding_patch()
        gpkg, history = self.open(self.project())
        with self.assertRaises(HistoryError) as caught:
            history.check_patch(patch, mode="three_way")
        self.assertEqual(caught.exception.reason, "invalid")

        # The source project holds it: from its first revision, the patch applies again.
        gpkg, history = self.open(os.path.join(artifact_dir(self), "source.gpkg"))
        history.create("Before", history.log()[-1].revision_id)
        history.switch("Before")
        report = history.apply_patch(patch, mode="three_way", commit=True, author="Ada Modeler")
        self.assertTrue(report.applied)
        self.assertEqual(report.written, 1)
        self.assertEqual(history.log()[0].kind, "patch")

    def test_conflict_answers(self):
        patch = self.ponding_patch()
        path = self.project()
        gpkg, history = self.open(path)
        self.edit(gpkg, path, "UPDATE options SET value = 'no' WHERE simulation_id = 'default' "
                              "AND key = 'ALLOW_PONDING'")
        gpkg, history = self.open(path)
        report = history.apply_patch(patch)
        self.assertEqual((report.refused, report.conflicts, report.written),
                         ("conflict", 1, 0))
        self.assertEqual(report.changes[0].target, "no")
        with self.assertRaises(HistoryError) as caught:
            history.apply_patch(patch, mode="interactive", resolutions={5: "take"})
        self.assertEqual(caught.exception.reason, "invalid")
        with self.assertRaises(ValueError):
            history.apply_patch(patch, mode="interactive", resolutions={0: "merge"})
        report = history.apply_patch(patch, mode="interactive", resolutions={0: ("value", "YES")})
        self.assertTrue(report.applied)
        self.assertEqual((report.resolved, report.overwritten), (1, 1))
        self.assertEqual(report.changes[0].written, "YES")
        self.assertEqual(history.check_patch(patch).already, 1)

    def test_match_by_location(self):
        # The target names the source's first node MH-1, at the same place.
        solver = self.opened_solver()
        node = solver.nodes.get_id(0)
        solver.nodes.rename(node, "MH-1")
        target = os.path.join(artifact_dir(self), "target.gpkg")
        for stale in (target, target + "-wal", target + "-shm"):
            if os.path.exists(stale):
                os.remove(stale)
        solver.write_geopackage(target)

        path = self.project("source.gpkg")
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, "UPDATE nodes SET invert_elev = invert_elev - 0.5 WHERE "
                              f"simulation_id = 'default' AND node_id = '{node}'")
        gpkg, history = self.open(path)
        history.commit("Lowered", author="Ada Modeler")
        patch = os.path.join(artifact_dir(self), "lowered.swmmpatch")
        history.patch_create(patch, first, "Baseline")
        gpkg.close()

        gpkg, history = self.open(target)
        self.assertEqual(history.check_patch(patch).changes[0].matched_by, None)
        ids = os.path.join(artifact_dir(self), "ids.csv")
        report = history.check_patch(patch, match_tolerance=1.0, write_map=ids)
        change = report.changes[0]
        self.assertEqual((change.status, change.target_id, change.matched_by,
                          change.match_distance), ("clean", "MH-1", "location", 0.0))
        with open(ids, encoding="utf-8") as f:
            self.assertIn(f"\nnode,{node},MH-1\n", f.read())
        series = history.check_patch_series(patch, match_tolerance=1.0)
        self.assertEqual(series.patches[0].report.changes[0].matched_by, "location")

        report = history.apply_patch(patch, id_map=ids)
        self.assertTrue(report.applied)
        self.assertEqual((report.changes[0].matched_by, report.changes[0].match_distance),
                         ("map", None))
        with self.assertRaises(HistoryError) as caught:
            history.check_patch(patch, match_tolerance=-1.0)
        self.assertEqual(caught.exception.reason, "invalid")
        self.assertIn("match tolerance", str(caught.exception))

        # A second node where MH-1 lies: the match is ambiguous, and each candidate comes as
        # the ID map entry that picks it.
        gpkg.close()
        con = sqlite3.connect(target)
        try:
            columns = [row[1] for row in con.execute("PRAGMA table_info(nodes)") if not row[5]]
            values = ", ".join("'MH-2'" if c == "node_id" else c for c in columns)
            con.execute(f"INSERT INTO nodes ({', '.join(columns)}) SELECT {values} FROM nodes "
                        "WHERE simulation_id = 'default' AND node_id = 'MH-1'")
            con.commit()
        finally:
            con.close()
        gpkg, history = self.open(target)
        change = history.check_patch(patch, match_tolerance=1.0).changes[0]
        self.assertEqual(change.status, "conflict")
        self.assertEqual([(c.kind, c.source, c.target_id, c.distance) for c in change.candidates],
                         [("node", node, "MH-1", 0.0), ("node", node, "MH-2", 0.0)])
        self.assertEqual(history.check_patch(patch).changes[0].candidates, ())

    def test_apply_to_inp(self):
        patch = self.ponding_patch()
        inp = os.path.join(artifact_dir(self), "site_drainage.inp")
        shutil.copyfile(SITE_DRAINAGE_INP, inp)
        report = apply_patch_to_inp(inp, patch)
        self.assertTrue(report.applied)
        self.assertTrue(os.path.exists(inp + ".orig"))
        with open(inp, encoding="utf-8") as f:
            self.assertRegex(f.read(), r"ALLOW_PONDING\s+YES")
        with self.assertRaises(HistoryError) as caught:
            apply_patch_to_inp(os.path.join(artifact_dir(self), "missing.inp"), patch)
        self.assertEqual(caught.exception.reason, "invalid")


class TestPatchSeries(HistoryCase):

    PARTIAL_PONDING = ("UPDATE options SET value = 'PARTIAL' "
                       "WHERE simulation_id = 'default' AND key = 'ALLOW_PONDING'")

    def series(self):
        """Two revisions after the first, both of ALLOW_PONDING, written as a series."""
        path = self.project("source.gpkg")
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        history.commit("Allowed ponding", author="Ada Modeler")
        self.edit(gpkg, path, self.PARTIAL_PONDING)
        gpkg, history = self.open(path)
        history.commit("Partial ponding", author="Grace Hydro")
        folder = os.path.join(artifact_dir(self), "series")
        shutil.rmtree(folder, ignore_errors=True)
        made = history.patch_create_series(folder, first)
        with self.assertRaises(HistoryError) as caught:
            history.patch_create_series(folder, first)
        self.assertEqual(caught.exception.reason, "invalid")
        self.assertIn("holds patches already", str(caught.exception))
        gpkg.close()
        return folder, made

    def test_create_check_and_apply(self):
        folder, made = self.series()
        self.assertEqual((made.written, made.skipped, made.stopped_at, made.refused),
                         (2, 0, 0, None))
        self.assertEqual([(p.number, p.status, p.title, p.author, os.path.basename(p.path))
                          for p in made.patches],
                         [(1, "written", "Allowed ponding", "Ada Modeler",
                           "0001-allowed-ponding.swmmpatch"),
                          (2, "written", "Partial ponding", "Grace Hydro",
                           "0002-partial-ponding.swmmpatch")])
        self.assertIsNone(made.patches[0].report, "a created series checked nothing")

        gpkg, history = self.open(self.project())
        checked = history.check_patch_series(folder)
        self.assertEqual([p.status for p in checked.patches], ["clean", "clean"])
        change = checked.patches[1].report.changes[0]
        self.assertEqual((change.expected, change.patch), ("YES", "PARTIAL"),
                         "the second patch is checked against the first one's result")

        # Files in any order: the chain orders them.
        files = [p.path for p in made.patches][::-1]
        applied = history.apply_patch_series(files, author="Ben Reviewer", app="test")
        self.assertEqual((applied.written, applied.refused), (2, None))
        self.assertEqual([p.status for p in applied.patches], ["applied", "applied"])
        log = history.log()
        self.assertEqual([(r.kind, r.message, r.author) for r in log[:3]],
                         [("patch", "Partial ponding", "Ben Reviewer"),
                          ("patch", "Allowed ponding", "Ben Reviewer"),
                          ("import", log[2].message, "Ben Reviewer")])
        self.assertEqual(log[0].revision_id, applied.patches[1].revision_id)
        self.assertEqual([r.patch_author for r in log[:3]], ["Grace Hydro", "Ada Modeler", None])
        self.assertFalse(history.status().dirty)

        again = history.apply_patch_series(folder, author="Ben Reviewer")
        self.assertEqual(again.written, 0)
        self.assertEqual([p.status for p in again.patches], ["already", "already"])
        self.assertEqual(again.patches[0].report.applied_in, applied.patches[0].revision_id)

        back = history.apply_patch_series(folder, reverse=True, author="Ben Reviewer")
        self.assertEqual([p.title for p in back.patches], ["Partial ponding", "Allowed ponding"])
        self.assertEqual(history.log()[0].message, "Reverse patch: Allowed ponding")

    def test_a_refused_series_writes_nothing(self):
        folder, made = self.series()
        path = self.project()
        gpkg, history = self.open(path)
        self.edit(gpkg, path, self.PARTIAL_PONDING)
        gpkg, history = self.open(path)
        report = history.apply_patch_series(folder, author="Ben Reviewer")
        self.assertEqual((report.refused, report.stopped_at, report.written), ("conflict", 1, 0))
        self.assertEqual([p.status for p in report.patches], ["conflict", "not applied"])
        self.assertEqual(history.log(), [], "no revision was written")

        report = history.apply_patch_series(folder, mode="interactive", resolutions={0: "take"},
                                            author="Ben Reviewer")
        self.assertEqual((report.refused, report.written), (None, 2))

        first = made.patches[0].path
        with self.assertRaises(HistoryError) as caught:
            history.check_patch_series([first, first])
        self.assertEqual(caught.exception.reason, "invalid")
        self.assertIn("is the same patch as", str(caught.exception))
        with self.assertRaises(HistoryError) as caught:
            history.apply_patch_series(folder)
        self.assertEqual(caught.exception.reason, "invalid")
        with self.assertRaises(ValueError):
            history.check_patch_series(folder, mode="sideways")


class TestMerge(HistoryCase):

    STEP = ("UPDATE options SET value = '{}' "
            "WHERE simulation_id = 'default' AND key = 'VARIABLE_STEP'")

    def branches(self, ours_sql, theirs_sql):
        """Commit the example, then edit Alt one way and Baseline another."""
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        history.create("Alt")
        history.switch("Alt")
        self.edit(gpkg, path, theirs_sql)
        gpkg, history = self.open(path)
        alt = history.commit("Alt edit", author="Ada Modeler")
        history.switch("Baseline")
        self.edit(gpkg, path, ours_sql)
        gpkg, history = self.open(path)
        ours = history.commit("Baseline edit", author="Ada Modeler")
        return history, first, ours, alt

    def test_changes_on_both_sides_combine_into_a_merge_revision(self):
        history, first, ours, alt = self.branches(self.ALLOW_PONDING, self.STEP.format("0.5"))
        self.assertIsNone(history.merge("Baseline"))
        merge = history.merge("Alt")
        self.assertEqual((merge.ours, merge.theirs, merge.ancestor), (ours, alt, first))
        self.assertEqual((merge.open, merge.written, merge.refused, merge.conflicts),
                         (0, True, None, []))
        self.assertEqual(merge.report.written, 1)
        self.assertTrue(history.status().dirty)

        combined = history.commit(None, author="Ada Modeler")
        revision = history.log()[0]
        self.assertEqual((revision.revision_id, revision.kind, revision.parents, revision.message),
                         (combined, "merge", [ours, alt], "Combine Alt into Baseline"))
        self.assertEqual(sorted(c.object_id for c in history.compare(first, combined)),
                         ["ALLOW_PONDING", "VARIABLE_STEP"])
        with self.assertRaises(HistoryError) as caught:
            history.merge()
        self.assertEqual(caught.exception.reason, "not_found")

    def test_a_conflict_waits_for_its_answer(self):
        history, first, ours, alt = self.branches(self.STEP.format("0.6"),
                                                  self.STEP.format("0.5"))
        check = history.merge_check("Alt")
        self.assertEqual((check.open, check.written, check.refused), (1, False, "conflict"))
        with self.assertRaises(HistoryError) as caught:
            history.merge()
        self.assertEqual(caught.exception.reason, "not_found", "a check starts no merge")
        merge = history.merge("Alt")
        self.assertEqual((merge.open, merge.written, merge.refused), (1, False, "conflict"))
        self.assertEqual([c.seq for c in check.conflicts], [c.seq for c in merge.conflicts],
                         "a check numbers its conflicts as the merge does")
        conflict = merge.conflicts[0]
        self.assertEqual((conflict.object_kind, conflict.object_id, conflict.table_name,
                          conflict.column_name, conflict.ancestor, conflict.ours,
                          conflict.theirs, conflict.choice),
                         ("option", "VARIABLE_STEP", "options", "value", "0.75", "0.6", "0.5",
                          None))
        self.assertTrue(conflict.can_take and conflict.can_value)
        self.assertEqual(history.merge().conflicts, merge.conflicts)

        with self.assertRaises(HistoryError) as caught:
            history.commit("Too soon", author="Ada Modeler")
        self.assertEqual(caught.exception.reason, "conflict")
        with self.assertRaises(HistoryError) as caught:
            history.merge("Baseline")
        self.assertEqual(caught.exception.reason, "invalid")
        with self.assertRaises(ValueError):
            history.resolve(conflict.seq, "both")
        with self.assertRaises(HistoryError) as caught:
            history.resolve(conflict.seq + 100, "ours")
        self.assertEqual(caught.exception.reason, "invalid")

        merge = history.resolve(conflict.seq, ("value", "0.55"))
        self.assertEqual((merge.open, merge.written, merge.refused), (0, True, None))
        self.assertEqual((merge.conflicts[0].choice, merge.conflicts[0].value),
                         ("value", "0.55"))
        combined = history.commit("Met halfway", author="Ada Modeler")
        self.assertEqual(history.log()[0].parents, [ours, alt])
        step = [c for c in history.compare(ours, combined) if c.object_id == "VARIABLE_STEP"]
        self.assertEqual(step[0].new_value, "0.55")

    def test_switching_with_discard_gives_the_merge_up(self):
        history, first, ours, alt = self.branches(self.STEP.format("0.6"),
                                                  self.STEP.format("0.5"))
        history.merge("Alt")
        history.switch("Baseline", on_dirty="discard")
        with self.assertRaises(HistoryError) as caught:
            history.merge()
        self.assertEqual(caught.exception.reason, "not_found")
        self.assertEqual(history.status().base_revision_id, ours)


class TestUpdate(HistoryCase):

    STEP = TestMerge.STEP

    def scenarios(self, baseline_sql, alt_sql):
        """Commit the example, edit scenario Alt one way, then Baseline another; Baseline is
        open."""
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        history.create("Alt")
        history.switch("Alt")
        self.edit(gpkg, path, alt_sql)
        gpkg, history = self.open(path)
        alt = history.commit("Alt edit", author="Ada Modeler")
        history.switch("Baseline")
        self.edit(gpkg, path, baseline_sql)
        gpkg, history = self.open(path)
        fix = history.commit("Baseline fix", author="Ada Modeler")
        return history, first, fix, alt

    @staticmethod
    def head(history, name):
        return {ref.name: ref.revision_id for ref in history.refs()}[name]

    def test_rebase_carries_the_fix_and_undo_takes_it_back(self):
        history, first, fix, alt = self.scenarios(self.ALLOW_PONDING, self.STEP.format("0.5"))
        dry = history.update_from(dry_run=True)
        self.assertIsNone(dry.batch)
        self.assertEqual([(u.name, u.built_on, u.outcome, u.revision_id) for u in dry.scenarios],
                         [("Alt", first, "clean", None)])
        self.assertEqual(self.head(history, "Alt"), alt)

        result = history.update_from("Baseline", "Alt", author="Ada Modeler",
                                     app="test_history")
        self.assertEqual(result.batch, "update:1")
        alt_now = result.scenarios[0]
        self.assertEqual((alt_now.outcome, alt_now.reason), ("clean", None))
        self.assertEqual(self.head(history, "Alt"), alt_now.revision_id)
        change = alt_now.changes[0]
        self.assertEqual((change.object_id, change.status, change.ancestor, change.source,
                          change.scenario, change.choice),
                         ("VARIABLE_STEP", "clean", "0.75", "0.75", "0.5", None))
        revision = history.log("Alt")[0]
        self.assertEqual((revision.kind, revision.parents, revision.author, revision.message),
                         ("rebase", [fix], "Ada Modeler", "Rebase Alt onto Baseline"))
        self.assertEqual(sorted(c.object_id for c in history.compare(fix, alt_now.revision_id)),
                         ["VARIABLE_STEP"])
        self.assertEqual(history.update_from().scenarios[0].outcome, "up_to_date")

        history.update_undo()
        self.assertEqual(self.head(history, "Alt"), alt)
        with self.assertRaises(HistoryError) as caught:
            history.update_undo()
        self.assertEqual(caught.exception.reason, "not_found")
        with self.assertRaises(HistoryError) as caught:
            history.update_undo("update:1")
        self.assertEqual(caught.exception.reason, "invalid")

    def test_a_conflict_is_reported_then_answered(self):
        history, first, fix, alt = self.scenarios(self.STEP.format("0.6"),
                                                  self.STEP.format("0.5"))
        result = history.update_from(method="merge")
        self.assertIsNone(result.batch)
        alt_now = result.scenarios[0]
        self.assertEqual((alt_now.outcome, alt_now.revision_id), ("conflict", None))
        self.assertIn("conflicts have no answer", alt_now.reason)
        k = next(i for i, c in enumerate(alt_now.changes) if c.status == "conflict")
        conflict = alt_now.changes[k]
        self.assertEqual((conflict.object_id, conflict.ancestor, conflict.source,
                          conflict.scenario, conflict.choice),
                         ("VARIABLE_STEP", "0.75", "0.6", "0.5", None))
        self.assertTrue(conflict.can_keep and conflict.can_take and conflict.can_value)
        self.assertEqual(self.head(history, "Alt"), alt)

        with self.assertRaises(ValueError):
            history.update_from(method="squash")
        with self.assertRaises(ValueError):
            history.update_from(resolutions={("Alt", k): "both"})
        with self.assertRaises(HistoryError) as caught:
            history.update_from(method="merge", resolutions={("Alt", k + 100): "source"})
        self.assertEqual(caught.exception.reason, "invalid")
        with self.assertRaises(HistoryError) as caught:
            history.update_from("Nowhere")
        self.assertEqual(caught.exception.reason, "not_found")

        result = history.update_from(method="merge", author="Ada Modeler",
                                     resolutions={("Alt", k): ("value", "0.55")})
        alt_now = result.scenarios[0]
        self.assertEqual((result.batch, alt_now.outcome), ("update:1", "clean"))
        self.assertEqual((alt_now.changes[k].choice, alt_now.changes[k].value), ("value", "0.55"))
        revision = history.log("Alt")[0]
        self.assertEqual((revision.kind, revision.parents), ("merge", [alt, fix]))
        step = [c for c in history.compare(fix, alt_now.revision_id)
                if c.object_id == "VARIABLE_STEP"]
        self.assertEqual(step[0].new_value, "0.55")


class TestFollow(HistoryCase):

    STEP = TestMerge.STEP

    def test_a_baseline_commit_rebases_its_followers(self):
        path = self.project()
        gpkg, history = self.open(path)
        history.commit("Imported", author="Ada Modeler")
        history.create("Alt")
        history.create("Alt B")
        history.switch("Alt")
        self.edit(gpkg, path, self.STEP.format("0.5"))
        gpkg, history = self.open(path)
        alt = history.commit("Alt edit", author="Ada Modeler")
        history.set_follow("Alt", "Baseline")
        history.set_follow("Alt B", "Baseline")
        self.assertEqual({ref.name: ref.follows for ref in history.refs()},
                         {"Alt": "Baseline", "Alt B": "Baseline", "Baseline": None})
        nothing = history.follow_report()
        self.assertEqual((nothing.batch, nothing.scenarios), (None, []))

        history.switch("Baseline")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        fix = history.commit("Baseline fix", author="Ben Reviewer")
        result = history.follow_report()
        self.assertEqual(result.batch, "follow:1")
        self.assertEqual([(u.name, u.outcome) for u in result.scenarios],
                         [("Alt", "clean"), ("Alt B", "clean")])
        self.assertEqual(TestUpdate.head(history, "Alt B"), fix)
        revision = history.log("Alt")[0]
        self.assertEqual((revision.kind, revision.parents, revision.author),
                         ("rebase", [fix], "Ben Reviewer"))

        history.update_undo("follow:1")
        self.assertEqual(TestUpdate.head(history, "Alt"), alt)
        history.set_follow("Alt")
        self.assertIsNone({ref.name: ref.follows for ref in history.refs()}["Alt"])
        for scenario, source, reason in (("Alt", "Alt", "invalid"),
                                         ("Baseline", "Alt B", "invalid"),
                                         ("Nowhere", "Baseline", "not_found")):
            with self.assertRaises(HistoryError) as caught:
                history.set_follow(scenario, source)
            self.assertEqual(caught.exception.reason, reason, scenario)

    def test_a_scenario_is_renamed_and_deleted(self):
        _, history = self.open(self.project())
        history.commit("Imported", author="Ada Modeler")
        history.create("Alt")
        history.create("Alt B")
        history.set_follow("Alt B", "Alt")
        history.switch("Alt")
        history.rename("Alt", "Bigger trunk")
        self.assertEqual(history.status().scenario, "Bigger trunk")
        self.assertEqual({ref.name: ref.follows for ref in history.refs()},
                         {"Alt B": "Bigger trunk", "Baseline": None, "Bigger trunk": None})
        for call, reason in ((lambda: history.delete("Bigger trunk"), "invalid"),
                             (lambda: history.delete("Alt"), "not_found"),
                             (lambda: history.rename("Bigger trunk", "Alt B"), "exists")):
            with self.assertRaises(HistoryError) as caught:
                call()
            self.assertEqual(caught.exception.reason, reason)
        history.switch("Baseline")
        history.delete("Bigger trunk")
        self.assertEqual({ref.name: ref.follows for ref in history.refs()},
                         {"Alt B": None, "Baseline": None})


class TestDirty(HistoryCase):

    def test_an_edit_made_outside_the_engine_is_listed(self):
        path = self.project()
        gpkg, history = self.open(path)
        before = history.dirty()
        self.assertEqual(len(before), history.status().objects)
        self.assertEqual({o.change for o in before}, {"added"})
        history.commit("Imported", author="Ada Modeler")
        self.assertEqual(history.dirty(), [])

        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        [edited] = history.dirty()
        self.assertEqual((edited.object_kind, edited.object_id, edited.change,
                          edited.renamed_from, edited.tables),
                         ("option", "ALLOW_PONDING", "modified", None, ["options"]))
        self.assertRegex(edited.first_at, r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")
        self.assertEqual({(c.object_kind, c.object_id) for c in history.compare()},
                         {("option", "ALLOW_PONDING")})
        history.commit("Ponding", author="Ada Modeler")
        self.assertEqual(history.dirty(), [])


class TestPrune(HistoryCase):

    def test_an_old_revision_is_freed_and_then_refused(self):
        path = self.project()
        gpkg, history = self.open(path)
        history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        history.commit("Ponding", author="Ada Modeler")
        [first] = [r for r in history.log() if r.message == "Imported"]

        check = history.prune_check()
        self.assertEqual(check.snapshots, 1)
        self.assertEqual([r.revision_id for r in check.revisions], [first.revision_id])
        self.assertGreater(check.model_rows, 0)
        self.assertEqual(check.runs, [])
        self.assertIsNone(check.compacted_bytes)
        self.assertGreater(check.model_bytes, 0)
        self.assertEqual({k: n for k, n in check.kept.items() if n}, {"heads": 1})
        with self.assertRaises(ValueError):
            history.prune_check(runs_older_than_days=-1)

        self.assertEqual(history.prune(keep_models=True).snapshots, 0)
        done = history.prune()
        self.assertEqual([r.message for r in done.revisions], ["Imported"])
        with self.assertRaises(HistoryError) as caught:
            history.switch(first.revision_id)
        self.assertEqual(caught.exception.reason, "pruned")
        self.assertIn("was pruned on", str(caught.exception))
        self.assertEqual([r.message for r in history.log()], ["Ponding", "Imported"])
        self.assertEqual(history.prune(compact=True).snapshots, 0)


class TestProvenance(HistoryCase):

    def test_head_document(self):
        gpkg, history = self.open(self.project())
        path = os.path.join(artifact_dir(self), "head.prov.json")
        with self.assertRaises(HistoryError) as caught:
            history.export_prov(path)
        self.assertEqual(caught.exception.reason, "not_found")
        first = history.commit("Imported", author="Ada Modeler", agent_session="mcp-1",
                               app="openswmm.mcp")
        history.export_prov(path)
        with open(path, encoding="utf-8") as f:
            doc = json.load(f)
        self.assertEqual(list(doc), ["prefix", "activity", "entity", "agent", "used",
                                     "wasGeneratedBy", "wasDerivedFrom", "wasAssociatedWith",
                                     "actedOnBehalfOf"])
        self.assertEqual(list(doc["entity"]), [f"hcp:revision/{first}"])
        self.assertEqual(doc["agent"]["hcp:agent-session/mcp-1"], {"hcp:client": "openswmm.mcp"})
        self.assertEqual(doc["actedOnBehalfOf"]["d0"]["prov:responsible"],
                         "hcp:human/Ada%20Modeler")
        with self.assertRaises(HistoryError) as caught:
            history.export_prov(path, simulation_id="no such run")
        self.assertEqual(caught.exception.reason, "not_found")


class TestExport(HistoryCase):

    def test_export_inp(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        before = history.status()
        out = artifact_dir(self)
        imported, working = os.path.join(out, "imported.inp"), os.path.join(out, "working.inp")
        history.export_inp(imported, first)
        history.export_inp(working)
        self.assertEqual(history.status(), before)
        with open(imported, encoding="utf-8") as f:
            self.assertRegex(f.read(), r"\nALLOW_PONDING\s+NO\s")
        with open(working, encoding="utf-8") as f:
            self.assertRegex(f.read(), r"\nALLOW_PONDING\s+YES\s")
        missing = os.path.join(out, "missing.inp")
        if os.path.exists(missing):
            os.remove(missing)
        with self.assertRaises(HistoryError) as caught:
            history.export_inp(missing, "nowhere")
        self.assertEqual(caught.exception.reason, "not_found")
        self.assertFalse(os.path.exists(missing))


    def test_export_project(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        out = artifact_dir(self)
        whole, model = os.path.join(out, "whole.gpkg"), os.path.join(out, "model.gpkg")
        history.export_project(whole)
        history.export_project(model, history=False)
        self.assertEqual([r.revision_id for r in self.open(whole)[1].log()], [first])
        self.assertEqual(self.open(model)[1].status().base_revision_id, "")
        with self.assertRaises(ValueError):
            history.export_project(whole, runs="some")
        with self.assertRaises(HistoryError) as caught:
            history.export_project(path)
        self.assertEqual(caught.exception.reason, "invalid")

    def test_export_project_check(self):
        folder = artifact_dir(self)
        rain = "RG1 2026 1 1 0 0 0.5\nRG1 2026 1 1 1 0 0.0\n"
        with open(os.path.join(folder, "rain.dat"), "w", newline="\n") as f:
            f.write(rain)
        model = os.path.join(folder, "model.inp")
        with open(model, "w") as f:
            f.write("[OPTIONS]\nFLOW_UNITS CFS\nSTART_DATE 01/01/2026\nEND_DATE 01/02/2026\n\n"
                    "[RAINGAGES]\nG1 INTENSITY 1:00 1.0 FILE \"rain.dat\" RG1 IN\n\n"
                    "[JUNCTIONS]\nJ1 0 5\n\n[OUTFALLS]\nO1 0 FREE\n\n"
                    "[CONDUITS]\nC1 J1 O1 100 0.013 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 1 0 0 0\n")
        path = os.path.join(folder, "project.gpkg")
        if os.path.exists(path):
            os.remove(path)
        solver = Solver(model, os.path.join(folder, "model.rpt"), os.path.join(folder, "model.out"))
        solver.open()
        self.addCleanup(self._close_destroy, solver)
        solver.write_geopackage(path)
        _, history = self.open(path)
        before = history.export_project_check()
        self.assertEqual((before.scenarios, before.revisions, before.runs), (0, 0, 0))
        self.assertEqual(before.files, [ExportFile(name="rain.dat", stored=True, bytes=len(rain))])
        first = history.commit("Imported", author="Ada Modeler")
        history.tag("Issued", ref=first)
        report = history.export_project_check()
        self.assertIsInstance(report, ExportReport)
        self.assertEqual((report.scenarios, report.milestones, report.revisions), (1, 1, 1))
        self.assertEqual((report.runs, report.newest_runs), (0, 0))
        self.assertGreater(report.model_bytes, 0)
        self.assertGreater(report.history_bytes, 0)
        self.assertEqual((report.run_bytes, report.newest_run_bytes), (0, 0))


class TestAttachments(HistoryCase):

    def test_attach_list_and_replace(self):
        path = self.project()
        gpkg, history = self.open(path)
        first = history.commit("Imported", author="Ada Modeler")
        self.edit(gpkg, path, self.ALLOW_PONDING)
        gpkg, history = self.open(path)
        second = history.commit("Allow ponding", author="Ada Modeler")
        before = history.status()
        view = json.dumps({"layers": ["Junctions", "Conduits"], "extent": [0, 0, 10, 10]})
        history.attach("view", view, author="Ada Modeler", ref=first)
        history.attach("view", "{}", author="Ada Modeler")
        history.attach("view", '{"again": true}', author="Grace Hydro", ref="Baseline")
        history.attach("note", "", author="Ada Modeler")
        (only,) = history.attachments(first)
        self.assertEqual((only.revision_id, only.kind, only.content, only.actor),
                         (first, "view", view, "Ada Modeler"))
        self.assertRegex(only.created_at, r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")
        self.assertEqual([(a.revision_id, a.kind, a.content, a.actor)
                          for a in history.attachments()],
                         [(second, "note", "", "Ada Modeler"),
                          (second, "view", '{"again": true}', "Grace Hydro")])
        self.assertEqual([a.kind for a in history.attachments(second, kind="view")], ["view"])
        self.assertEqual(history.attachments(first, kind="note"), [])
        self.assertEqual(history.status(), before)
        cases = [(lambda: history.attach("", "{}", author="Ada Modeler"), "invalid"),
                 (lambda: history.attach("view", "{}", author=""), "invalid"),
                 (lambda: history.attach("view", "{}", author="Ada Modeler", ref="nowhere"),
                  "not_found"),
                 (lambda: history.attachments("nowhere"), "not_found")]
        for call, reason in cases:
            with self.assertRaises(HistoryError) as caught:
                call()
            self.assertEqual(caught.exception.reason, reason)


@unittest.skipUnless(os.path.exists(PRE_PROVENANCE_GPKG), "engine test data not present")
class TestAdopt(HistoryCase):

    def test_an_older_file_adopts_its_runs(self):
        path = os.path.join(artifact_dir(self), "pre_provenance.gpkg")
        for stale in (path, path + "-wal", path + "-shm"):
            if os.path.exists(stale):
                os.remove(stale)
        shutil.copyfile(PRE_PROVENANCE_GPKG, path)
        gpkg, history = self.open(path)
        run = gpkg.simulation_ids()[0]
        self.assertIsNone(history.run_revision(run))
        prov = os.path.join(artifact_dir(self), "run.prov.json")
        with self.assertRaises(HistoryError) as caught:
            history.export_prov(prov, simulation_id=run)
        self.assertEqual(caught.exception.reason, "not_found")
        self.assertEqual(history.adopt(), 3)
        history.export_prov(prov, simulation_id=run)
        with open(prov, encoding="utf-8") as f:
            doc = json.load(f)
        self.assertEqual(list(doc), ["prefix", "activity", "entity", "agent", "used",
                                     "wasAssociatedWith"])
        self.assertIn(f"hcp:attempt/{run}", doc["activity"])
        self.assertEqual(history.adopt(), 0)
        revision = history.run_revision(run)
        self.assertEqual(len(revision), 64)
        log = history.log(run)
        self.assertEqual(log[0].revision_id, revision)
        self.assertEqual(log[0].kind, "import")
        self.assertIn(run, log[0].runs)



class TestRunActor(HistoryCase):

    def test_a_run_records_who_started_it(self):
        from openswmm.engine import Solver
        from tests._paths import SITE_DRAINAGE_INP
        d = artifact_dir(self)
        results = os.path.join(d, "results.gpkg")
        for stale in (results, results + "-wal", results + "-shm"):
            if os.path.exists(stale):
                os.remove(stale)
        with open(SITE_DRAINAGE_INP, encoding="utf-8") as f:
            text = f.read()
        inp = os.path.join(d, "site_drainage.inp")
        with open(inp, "w", encoding="utf-8") as f:
            f.write(text.replace(
                "[OPTIONS]\n",
                "[OPTIONS]\nIO_OUTPUT_WRITER org.hydrocouple.openswmm.plugins.geopackage\n"
                f"IO_OUTPUT_PATH {results}\n", 1))
        s = Solver(inp, os.path.join(d, "site_drainage.rpt"), os.path.join(d, "site_drainage.out"))
        s.open()
        s.set_run_actor("Bea Runner", agent_session="s9", app="openswmm.mcp 0.4")
        s.initialize()
        s.start()
        for _ in s.steps():
            pass
        s.end()
        s.close()
        con = sqlite3.connect(results)
        try:
            rows = con.execute(
                "SELECT author, agent_session, app FROM simulations "
                "WHERE status IS NOT 'model' AND status IS NOT 'snapshot'").fetchall()
        finally:
            con.close()
        self.assertEqual(rows, [("Bea Runner", "s9", "openswmm.mcp 0.4")])


# A storage unit drained by a pump and an orifice, with no rules, for two hours at 10 s.
_CONTROLLED_MODEL = """[TITLE]
controlled from Python

[OPTIONS]
FLOW_UNITS CFS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2020
START_TIME 00:00:00
REPORT_START_DATE 01/01/2020
REPORT_START_TIME 00:00:00
END_DATE 01/01/2020
END_TIME 02:00:00
REPORT_STEP 00:05:00
ROUTING_STEP 10
VARIABLE_STEP 0
IO_OUTPUT_WRITER org.hydrocouple.openswmm.plugins.geopackage
IO_OUTPUT_PATH {results}

[STORAGE]
ST1 100 10 2 FUNCTIONAL 0 0 1000

[OUTFALLS]
O1 90 FREE
O2 90 FREE

[PUMPS]
P1 ST1 O1 PC1 OFF 0 0

[ORIFICES]
OR1 ST1 O2 BOTTOM 0 0.65 NO 0

[XSECTIONS]
OR1 CIRCULAR 1 0 0 0

[CURVES]
PC1 PUMP2 0 0
PC1 2 4
PC1 10 8

[INFLOWS]
ST1 FLOW "" FLOW 1.0 1.0 5

[COORDINATES]
ST1 0 0
O1 100 0
O2 0 100
"""


class TestControlRecord(HistoryCase):

    def test_a_run_keeps_what_python_set_and_what_drove_it(self):
        from openswmm.engine import ControlAction, GeoPackage, RunEvent, Solver
        d = artifact_dir(self)
        results = os.path.join(d, "results.gpkg")
        for stale in (results, results + "-wal", results + "-shm"):
            if os.path.exists(stale):
                os.remove(stale)
        inp = os.path.join(d, "controlled.inp")
        with open(inp, "w", encoding="utf-8") as f:
            f.write(_CONTROLLED_MODEL.format(results=results))
        # Deeper than the storage, so it never acts.
        rule = "RULE LATE\nIF NODE ST1 DEPTH > 20\nTHEN PUMP P1 STATUS = ON"
        s = Solver(inp, os.path.join(d, "controlled.rpt"), os.path.join(d, "controlled.out"))
        s.open()
        s.set_run_controller("tank-mpc", version="1.2.0", digest="3f2a9c1")
        s.initialize()
        s.start()
        for step, _ in enumerate(s.steps(), start=1):
            if step == 3:
                for _ in range(2):
                    s.links["P1"].target_setting = 1.0
            elif step == 6:
                for _ in range(2):
                    s.links["OR1"].target_setting = 0.4
            elif step == 8:
                s.controls.append(rule)
        s.end()
        s.close()

        con = sqlite3.connect(results)
        try:
            (run, name, version, digest, uri), = con.execute(
                "SELECT simulation_id, controller_name, controller_version, controller_digest, "
                "controller_uri FROM simulations "
                "WHERE status IS NOT 'model' AND status IS NOT 'snapshot'").fetchall()
        finally:
            con.close()
        self.assertEqual((name, version, digest, uri), ("tank-mpc", "1.2.0", "3f2a9c1", None))

        with GeoPackage(results) as g:
            actions = g.control_actions(run)
            events = g.run_events(run)
            self.assertEqual(g.control_actions("no such run"), [])
        self.assertTrue(all(isinstance(a, ControlAction) for a in actions))
        self.assertEqual(
            [(a.seq, a.link_id, a.source, a.rule_name, a.kind, a.before, a.after) for a in actions],
            [(1, "P1", "api", None, "target_setting", 0.0, 1.0),
             (2, "OR1", "api", None, "target_setting", 1.0, 0.4)])
        self.assertEqual([a.elapsed_seconds for a in actions], [30.0, 60.0])
        self.assertEqual(len(events), 1)
        self.assertIsInstance(events[0], RunEvent)
        self.assertEqual(events[0][:2], (1, 80.0))
        self.assertEqual(events[0][3:], ("swmm_control_add_rule", "LATE", None, rule))


class TestRunWriters(HistoryCase):

    def test_run_writers_keep_a_run_in_its_project(self):
        from openswmm.engine import Solver
        path = self.project()
        gpkg, history = self.open(path)
        history.enable()
        base = history.commit("Imported", author="Ada Modeler")
        gpkg.close()
        d = artifact_dir(self)
        geopackage = "org.hydrocouple.openswmm.plugins.geopackage"
        s = Solver(path, os.path.join(d, "project.rpt"), os.path.join(d, "project.out"),
                   plugin_lib=geopackage)
        s.open()
        s.set_run_writers(geopackage, geopackage, path)
        s.set_run_series("landuses")
        s.initialize()
        s.start()
        for _ in s.steps():
            pass
        s.end()
        s.report()
        s.close()
        gpkg, history = self.open(path)
        runs = gpkg.simulation_ids()
        self.assertEqual(len(runs), 1)
        self.assertEqual(history.run_revision(runs[0]), base)
        self.assertFalse(history.status().dirty)
        self.assertTrue(os.path.getsize(os.path.join(d, "project.out")) > 0)

    def test_a_run_keeps_its_series_in_hdf5(self):
        from openswmm.engine import Solver
        path = self.project()
        results = os.path.splitext(path)[0] + ".results"
        shutil.rmtree(results, ignore_errors=True)  # an earlier run of this test
        d = artifact_dir(self)
        geopackage = "org.hydrocouple.openswmm.plugins.geopackage"
        hdf5 = "org.hydrocouple.openswmm.plugins.hdf5"
        for writer in (geopackage, hdf5):
            s = Solver(path, os.path.join(d, "project.rpt"), os.path.join(d, "project.out"),
                       plugin_lib=geopackage)
            s.open()
            s.set_run_writers(writer, geopackage, path)
            s.initialize()
            s.start()
            for _ in s.steps():
                pass
            s.end()
            s.report()
            s.close()
        files = os.listdir(results)
        self.assertEqual(len(files), 1)
        gpkg, _ = self.open(path)
        in_hdf5 = files[0][:-len(".h5")]
        in_project, = [run for run in gpkg.simulation_ids() if run != in_hdf5]
        for run in (in_project, in_hdf5):
            self.assertGreater(len(gpkg.result_times(run)), 0)
        self.assertEqual(list(gpkg.result_times(in_project)), list(gpkg.result_times(in_hdf5)))
        self.assertIsNone(gpkg.run_surface_file(in_hdf5))  # the model has no mesh
        nodes = gpkg.result_objects(in_project, "NODE")
        self.assertEqual(gpkg.result_objects(in_hdf5, "NODE"), nodes)
        last = len(gpkg.result_times(in_hdf5)) - 1
        self.assertEqual(list(gpkg.read_result_step(in_project, "NODE", "depth", last)),
                         list(gpkg.read_result_step(in_hdf5, "NODE", "depth", last)))
        size = os.path.getsize(os.path.join(results, files[0]))
        report = self.open(path)[1].export_project_check()
        self.assertEqual((report.result_file_bytes, report.newest_result_file_bytes), (size, size))
        with_files = os.path.join(d, "with_files")
        without = os.path.join(d, "without_files")
        for folder, kept in ((with_files, True), (without, False)):
            shutil.rmtree(folder, ignore_errors=True)
            os.makedirs(folder)
            copy = os.path.join(folder, "copy.gpkg")
            self.open(path)[1].export_project(copy, result_files=kept)
            self.assertEqual(os.path.exists(os.path.join(folder, "copy.results")), kept)
            self.assertIn(in_hdf5, self.open(copy)[0].simulation_ids())

    def test_a_plain_run_writes_an_hdf5_file(self):
        from openswmm.engine import Solver
        d = artifact_dir(self)
        model = os.path.join(d, "model.inp")
        with open(model, "w") as f:
            f.write("[OPTIONS]\nFLOW_UNITS CMS\nSTART_DATE 01/01/2026\nEND_DATE 01/02/2026\n"
                    "REPORT_STEP 01:00:00\n\n[JUNCTIONS]\nJ1 0 5\n\n[OUTFALLS]\nO1 0 FREE\n\n"
                    "[CONDUITS]\nC1 J1 O1 100 0.013 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 1 0 0 0\n\n"
                    "[INFLOWS]\nJ1 FLOW \"\" FLOW 1 1 0.2\n\n[REPORT]\nNODES ALL\nLINKS ALL\n")
        results = os.path.join(d, "results.h5")
        s = Solver(model, os.path.join(d, "model.rpt"), os.path.join(d, "model.out"))
        s.open()
        s.set_run_writers("org.hydrocouple.openswmm.plugins.hdf5", None, results)
        s.initialize()
        s.start()
        for _ in s.steps():
            pass
        s.end()
        s.report()
        s.close()
        gpkg, _ = self.open(results)
        run, = gpkg.simulation_ids()
        self.assertEqual(len(gpkg.result_times(run)), 24)
        self.assertEqual([o[0] if isinstance(o, tuple) else o
                          for o in gpkg.result_objects(run, "NODE")][:1], ["J1"])
        self.assertGreater(max(gpkg.read_result_step(run, "NODE", "depth", 23)), 0.0)


if __name__ == "__main__":
    unittest.main()
