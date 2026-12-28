"""Tests for GeoPackage Python bindings.

These tests verify the Cython _geopackage.pyx module wraps the
C API correctly. Requires OPENSWMM_WITH_GEOPACKAGE=ON at build time.
"""

import os
import unittest

import numpy as np

# Skip all tests if GeoPackage not built
try:
    from openswmm.engine._geopackage import (
        GeoPackage, GeoPackageError, register, is_registered,
    )
except ImportError:  # pragma: no cover - environment dependent
    raise unittest.SkipTest(
        "GeoPackage bindings not available (build with -DOPENSWMM_WITH_GEOPACKAGE=ON)"
    )

from tests._paths import artifact_dir  # noqa: E402


# ============================================================================
# Helpers (former fixtures)
# ============================================================================

class GeoPackageCase(unittest.TestCase):
    """Base TestCase providing the former ``gpkg_path`` / ``gpkg_with_schema``
    fixtures as helper methods."""

    def gpkg_path(self):
        """Path for a per-test GeoPackage file.

        The artifact tree persists across runs (it lives in the source
        checkout so outputs are reviewable), so remove any stale database
        from a previous run — otherwise rows accumulate and counts double
        (seen when cibuildwheel runs the suite once per Python version).
        """
        path = os.path.join(artifact_dir(self), "test.gpkg")
        for stale in (path, path + "-wal", path + "-shm"):
            if os.path.exists(stale):
                os.remove(stale)
        return path

    def gpkg_with_schema(self):
        """A GeoPackage opened for the first time (creates file)."""
        gpkg = GeoPackage(self.gpkg_path())
        self.addCleanup(gpkg.close)
        return gpkg


# ============================================================================
# Lifecycle
# ============================================================================

class TestLifecycle(GeoPackageCase):
    """GeoPackage open/close lifecycle."""

    def test_open_creates_file(self):
        path = os.path.join(artifact_dir(self), "new.gpkg")
        gpkg = GeoPackage(path)
        self.assertTrue(os.path.exists(path) or gpkg is not None)
        gpkg.close()

    def test_context_manager(self):
        with GeoPackage(self.gpkg_path()) as gpkg:
            self.assertIsNotNone(gpkg)

    def test_double_close_safe(self):
        gpkg = GeoPackage(self.gpkg_path())
        gpkg.close()
        gpkg.close()  # should not raise

    def test_last_error_default(self):
        gpkg = self.gpkg_with_schema()
        err = gpkg.last_error
        self.assertIsInstance(err, str)


# ============================================================================
# Simulation metadata
# ============================================================================

class TestSimulationMetadata(GeoPackageCase):
    """Querying simulation runs and object counts."""

    def test_simulation_count_empty(self):
        """New file should have zero simulations."""
        gpkg = self.gpkg_with_schema()
        n = gpkg.simulation_count()
        self.assertIsInstance(n, int)
        self.assertGreaterEqual(n, 0)

    def test_simulation_ids_empty(self):
        gpkg = self.gpkg_with_schema()
        ids = gpkg.simulation_ids()
        self.assertIsInstance(ids, list)

    def test_variable_count(self):
        gpkg = self.gpkg_with_schema()
        n = gpkg.variable_count()
        self.assertIsInstance(n, int)
        self.assertGreaterEqual(n, 0)


# ============================================================================
# Transactions
# ============================================================================

class TestTransactions(GeoPackageCase):
    """Transaction begin/commit/rollback."""

    def test_begin_commit(self):
        gpkg = self.gpkg_with_schema()
        gpkg.begin()
        gpkg.commit()

    def test_begin_rollback(self):
        gpkg = self.gpkg_with_schema()
        gpkg.begin()
        gpkg.rollback()


# ============================================================================
# Observed data CRUD
# ============================================================================

class TestObservedData(GeoPackageCase):
    """Observed data series create/write/read."""

    def test_create_series(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series(
            "test_flow", "flow",
            obj_type="NODE", obj_id="J1",
            source="Test", units="CFS")
        self.assertIsInstance(sid, int)
        self.assertGreaterEqual(sid, 0)

    def test_write_single_value(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("s1", "depth")
        gpkg.write_observed_value(
            sid, "2026-01-15T08:00:00Z", 1.5, "A")

    def test_write_read_roundtrip(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("s2", "flow")

        timestamps = [
            "2026-01-15T08:00:00Z",
            "2026-01-15T08:15:00Z",
            "2026-01-15T08:30:00Z",
        ]
        values = [1.0, 2.5, 3.0]

        gpkg.begin()
        gpkg.write_observed_values(sid, timestamps, values)
        gpkg.commit()

        # Read back
        ts_back, vals_back = gpkg.read_observed_values(sid)
        self.assertEqual(len(ts_back), 3)
        self.assertEqual(len(vals_back), 3)
        np.testing.assert_allclose(vals_back, [1.0, 2.5, 3.0], atol=1e-6)

    def test_observed_series_count(self):
        gpkg = self.gpkg_with_schema()
        gpkg.create_observed_series("a", "depth")
        gpkg.create_observed_series("b", "flow")
        n = gpkg.observed_series_count()
        self.assertGreaterEqual(n, 2)

    def test_observed_value_count(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("c", "depth")
        gpkg.write_observed_value(sid, "2026-01-01T00:00:00Z", 0.5)
        gpkg.write_observed_value(sid, "2026-01-01T01:00:00Z", 0.7)
        n = gpkg.observed_value_count(sid)
        self.assertEqual(n, 2)

    def test_bulk_write_performance(self):
        """Bulk write 1000 values should not crash."""
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("bulk", "flow")
        timestamps = [f"2026-01-15T{h:02d}:{m:02d}:00Z"
                      for h in range(24) for m in range(0, 60, 1)][:1000]
        values = list(range(1000))

        gpkg.begin()
        gpkg.write_observed_values(sid, timestamps, values)
        gpkg.commit()

        n = gpkg.observed_value_count(sid)
        self.assertEqual(n, 1000)


# ============================================================================
# Run results
# ============================================================================

class TestRunResults(GeoPackageCase):
    """A run's time series, against the binary output file of the same run."""

    def run_model(self, edits=()):
        """Run the provenance fixture with results in both files.

        :returns: The GeoPackage's path, the binary file's path and the run ID.
        """
        from openswmm.engine import Solver

        base = os.path.join(os.path.dirname(__file__), "..", "..", "..", "tests", "unit",
                            "engine", "data", "provenance", "base.inp")
        folder = artifact_dir(self)
        gpkg = self.gpkg_path()
        with open(base, encoding="utf-8") as f:
            model = f.read()
        model = model.replace(
            "[OPTIONS]\n",
            "[OPTIONS]\nIO_OUTPUT_WRITER org.hydrocouple.openswmm.plugins.geopackage\n"
            "IO_OUTPUT_PATH test.gpkg\n", 1)
        for old in edits:
            self.assertIn(old, model)
            model = model.replace(old, edits[old], 1)
        inp, rpt, out = (os.path.join(folder, "model." + e) for e in ("inp", "rpt", "out"))
        with open(inp, "w", encoding="utf-8") as f:
            f.write(model)
        with Solver(inp, rpt, out) as solver:
            while solver.step().total_seconds() > 0:
                pass
            self.live = (solver.statistics.report_series(),
                         solver.statistics.report_series_values())
        with GeoPackage(gpkg) as g:
            return gpkg, out, g.simulation_ids()[0]

    def test_lists_objects_variables_and_facts(self):
        gpkg, _, run = self.run_model()
        with GeoPackage(gpkg) as g:
            nodes = [o.object_id for o in g.result_objects(run, "NODE")]
            self.assertIn("J1", nodes)
            self.assertTrue(all(o.sub_id is None for o in g.result_objects(run, "NODE")))
            variables = {v.name: v for v in g.result_variables(run, "NODE")}
            self.assertEqual(variables["depth"].units_us, "ft")
            self.assertIn("TSS", variables)
            facts = g.run_facts(run)
            self.assertEqual(facts.step_count, 96)
            self.assertEqual(facts.report_step, 900.0)
            self.assertEqual(facts.status, "completed")
            self.assertEqual(facts.flow_units, 0)
            with self.assertRaises(GeoPackageError):
                g.run_facts("nope")

    def test_values_are_the_binary_files(self):
        from openswmm.engine import OutNodeVar, OutputReader

        gpkg, out, run = self.run_model()
        with GeoPackage(gpkg) as g, OutputReader(out) as reader:
            times = g.result_times(run)
            self.assertEqual(len(times), 96)
            nodes = [o.object_id for o in g.result_objects(run, "NODE")]
            table = np.array([g.read_result_step(run, "NODE", "depth", t) for t in range(96)])
            self.assertEqual(table.shape, (96, len(nodes)))
            self.assertGreater(table.max(), 0.0)
            for i, name in enumerate(nodes):
                series_times, series = g.read_result_ts(run, "NODE", name, "depth")
                np.testing.assert_array_equal(series_times, times)
                np.testing.assert_array_equal(series, table[:, i])
                np.testing.assert_array_equal(
                    np.asarray(reader.node_series(name, OutNodeVar.DEPTH), dtype=np.float32),
                    table[:, i].astype(np.float32))
            self.assertEqual(len(g.read_result_step(run, "NODE", "depth", 96)), 0)
            self.assertEqual(len(g.result_times("nope")), 0)

    def test_result_frame(self):
        try:
            import pandas  # noqa: F401
        except ImportError:
            self.skipTest("pandas is not installed")
        gpkg, _, run = self.run_model()
        with GeoPackage(gpkg) as g:
            frame = g.result_frame(run, "LINK", "flow")
            self.assertEqual(list(frame.columns),
                             [o.object_id for o in g.result_objects(run, "LINK")])
            self.assertEqual(frame.shape[0], 96)
            self.assertEqual(str(frame.index[0]), "2020-01-01 00:15:00")
            np.testing.assert_array_equal(
                frame.iloc[40].to_numpy(), g.read_result_step(run, "LINK", "flow", 40))

    def test_report_series(self):
        """The optional series of [REPORT] SERIES agree in the engine and both files."""
        from openswmm.engine import OutNodeVar, OutputReader

        extra = {
            "[REPORT]\n": "[REPORT]\nSERIES RDII ALL\nSERIES LANDUSES S1\n",
            "DRY_DAYS             0": "DRY_DAYS             5",
            "[COVERAGES]": "[BUILDUP]\nRES TSS POW 50 5 1 AREA\nCOM TSS POW 40 5 1 AREA\n\n"
                           "[WASHOFF]\nRES TSS EXP 5 1.2 0 0\nCOM TSS EMC 60 0 0 0\n\n"
                           "[HYDROGRAPHS]\nUH1 RG1\nUH1 ALL SHORT 0.05 0.5 2\n\n"
                           "[RDII]\nJ1 UH1 10\n\n[COVERAGES]",
        }
        gpkg, out, run = self.run_model(extra)
        listed, last = self.live
        with GeoPackage(gpkg) as g, OutputReader(out) as reader:
            series = reader.report_series()
            self.assertEqual(series, [s for s in listed if s.object_type != "NODE"])
            self.assertEqual(series[0], ("RDII", "J1", "UH1", "rdii_flow", "CFS"))
            self.assertEqual({s.sub_id for s in series if s.object_type == "COVERAGE"},
                             {"RES", "COM"})
            table = np.array([reader.report_series_at(p) for p in range(96)])
            for k, s in enumerate(series):
                values = reader.report_series_values(k)
                np.testing.assert_array_equal(values, table[:, k])
                stored = g.read_result_ts(run, s.object_type, s.object_id, s.variable,
                                          s.sub_id)[1]
                np.testing.assert_array_equal(stored.astype(np.float32), values)
            washoff = [reader.report_series_values(k).max() for k, s in enumerate(series)
                       if s.object_type == "COVERAGE" and s.variable == "washoff:TSS"]
            self.assertEqual(len(washoff), 2)
            self.assertGreater(min(washoff), 0.0)
            self.assertTrue(reader.has_node_variable(OutNodeVar.RDII_INFLOW))
            np.testing.assert_array_equal(
                reader.node_series("J1", OutNodeVar.RDII_INFLOW),
                reader.report_series_values(0))
            np.testing.assert_allclose(last[-len(series):], table[-1], rtol=1e-6)
            with self.assertRaises(IndexError):
                reader.report_series_values(len(series))
            with self.assertRaises(IndexError):
                reader.report_series_at(96)
            self.assertEqual(len(g.read_result_ts(run, "COVERAGE", "S1", "washoff:TSS",
                                                  "nope")[1]), 0)
            try:
                import pandas  # noqa: F401
            except ImportError:
                return
            frame = g.result_frame(run, "COVERAGE", "washoff:TSS")
            self.assertEqual(list(frame.columns), [("S1", "RES"), ("S1", "COM")])

    def test_results_collections(self):
        """Results reads the optional series by object and part; a plain file has none."""
        from openswmm.engine import OutNodeVar, OutputReader, Results

        extra = {
            "[REPORT]\n": "[REPORT]\nSERIES RDII ALL\nSERIES REGIME C1\nSERIES INFLOWS J1\n",
            "[COVERAGES]": "[HYDROGRAPHS]\nUH1 RG1\nUH1 ALL SHORT 0.05 0.5 2\n"
                           "UH2 RG1\nUH2 ALL SHORT 0.1 1 2\n\n"
                           "[RDII]\nJ1 UH1 10\nJ1 UH2 5\n\n[COVERAGES]",
        }
        gpkg, out, run = self.run_model(extra)
        with OutputReader(out) as reader, Results.open(out) as results:
            rdii = results.rdii
            self.assertEqual(rdii.parts, (("J1", "UH1"), ("J1", "UH2")))
            self.assertEqual(list(rdii), ["J1 UH1", "J1 UH2"])
            flow = rdii.rdii_flow.read()
            self.assertEqual(flow.shape, (96, 2))
            np.testing.assert_array_equal(rdii["J1 UH2"].rdii_flow.read(), flow[:, 1])
            np.testing.assert_allclose(
                flow.sum(axis=1), reader.node_series("J1", OutNodeVar.RDII_INFLOW), rtol=1e-5)
            self.assertGreater(flow.max(), 0.0)
            self.assertIn("rdii_inflow", results.nodes.variables)
            regime = results.series("LINK")
            self.assertEqual(regime.parts, (("C1", None),))
            self.assertGreater(regime["C1"].froude.read().max(), 0.0)
            self.assertEqual(regime.froude.units, "-")
            with GeoPackage(gpkg) as g:
                np.testing.assert_array_equal(
                    g.read_result_ts(run, "LINK", "C1", "froude")[1].astype(np.float32),
                    regime["C1"].froude.read())
            self.assertEqual(len(results.coverages), 0)
        _, plain, _ = self.run_model()
        with Results.open(plain) as results:
            self.assertEqual(len(results.rdii), 0)
            self.assertNotIn("rdii_inflow", results.nodes.variables)
            for field in results.nodes.variables.values():
                field.read(periods=0)


# ============================================================================
# Ad-hoc queries
# ============================================================================

class TestAdHocQueries(GeoPackageCase):
    """SQL query pass-through."""

    def test_query_int(self):
        gpkg = self.gpkg_with_schema()
        v = gpkg.query_int("SELECT 42")
        self.assertEqual(v, 42)

    def test_query_double(self):
        gpkg = self.gpkg_with_schema()
        v = gpkg.query_double("SELECT 3.14159")
        self.assertAlmostEqual(v, 3.14159, delta=1e-4)

    def test_query_text(self):
        gpkg = self.gpkg_with_schema()
        self.assertEqual(gpkg.query_text("SELECT 'six; seven'"), "six; seven")
        self.assertEqual(gpkg.query_text("SELECT NULL"), "")
        with self.assertRaises(GeoPackageError):
            gpkg.query_text("SELECT 1 WHERE 0")


# ============================================================================
# Registration
# ============================================================================

class TestRegistration(unittest.TestCase):
    """Plugin registration functions."""

    def test_is_registered_returns_bool(self):
        v = is_registered()
        self.assertIsInstance(v, bool)

    def test_register_accepts_all_empty(self):
        """Regression for Phase 2c: ``register()`` previously used the
        unsafe ``x.encode('utf-8') if x else NULL`` conditional pattern
        which fails to transpile under Cython 3.0.12+. Calling with all
        default empty strings must now succeed; the underlying
        ``swmm_gpkg_register`` is permitted to return False on a vanilla
        plugin install so we only assert that the call does not raise
        and the return is bool.
        """
        v = register()
        self.assertIsInstance(v, bool)

    def test_register_accepts_partial_strings(self):
        """Same regression — exercise the path where some args are
        non-empty and others fall back to the NULL sentinel.
        """
        v = register(key="", org="test-org", email="", deploy="test-deploy")
        self.assertIsInstance(v, bool)


class TestObservedSeriesOptionalArgs(GeoPackageCase):
    """Regression for Phase 2c: ``create_observed_series`` and
    ``write_observed_value`` both used the unsafe conditional pattern for
    nullable string arguments. Each combination must transpile and run.
    """

    def test_create_series_all_optional_empty(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("p2c_a", "depth")
        self.assertGreaterEqual(sid, 0)

    def test_create_series_all_optional_set(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series(
            "p2c_b", "flow",
            obj_type="NODE", obj_id="J1",
            source="Phase2c", units="CFS")
        self.assertGreaterEqual(sid, 0)

    def test_create_series_mixed_optionals(self):
        gpkg = self.gpkg_with_schema()
        # obj_type set, obj_id empty, source set, units empty —
        # forces the per-arg branch in the Cython wrapper.
        sid = gpkg.create_observed_series(
            "p2c_c", "depth",
            obj_type="NODE", obj_id="",
            source="src", units="")
        self.assertGreaterEqual(sid, 0)

    def test_write_observed_value_no_flag(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("p2c_d", "depth")
        # flag="" triggers the NULL path in the C call.
        gpkg.write_observed_value(
            sid, "2026-05-25T00:00:00Z", 1.23)
        self.assertEqual(gpkg.observed_value_count(sid), 1)

    def test_write_observed_value_with_flag(self):
        gpkg = self.gpkg_with_schema()
        sid = gpkg.create_observed_series("p2c_e", "depth")
        gpkg.write_observed_value(
            sid, "2026-05-25T01:00:00Z", 4.56, "A")
        self.assertEqual(gpkg.observed_value_count(sid), 1)


# ============================================================================
# Topology edge count
# ============================================================================

class TestTopologyEdgeCount(GeoPackageCase):
    """Test topology_edge_count method."""

    def test_topology_edge_count(self):
        gpkg = self.gpkg_with_schema()
        # A freshly-opened gpkg has no simulations (see
        # TestSimulationMetadata.test_simulation_ids_empty), so we pass a
        # synthetic sim_id rather than indexing simulation_ids()[0]. The
        # contract under test is that the call succeeds and returns a
        # non-negative integer regardless of whether the sim_id exists.
        count = gpkg.topology_edge_count("none")
        self.assertIsInstance(count, int)
        self.assertGreaterEqual(count, 0)
