"""ModelEditor.change_flow_units: a dry run, a convert and a keep (2026-12-16).

Convert restates every number in the new units, so a length reads back in
meters and a CFS -> CMS -> CFS round trip returns the authored value. Keep
changes only the option: the stored number is re-read in the new units.
TimeSeries.quantity reads the consumer lookup the convert uses (2026-12-17).

Outputs go to ``tests/_artifacts/`` for review.
"""

from __future__ import annotations

import os
import shutil
import unittest

try:
    from openswmm.engine import BadParamError, FlowUnits, ModelEditor, SeriesQuantity, Solver
except ImportError as _exc:  # pragma: no cover - environment dependent
    raise unittest.SkipTest(f"requires compiled engine: {_exc}")

from tests._paths import SITE_DRAINAGE_INP, artifact_dir


class TestChangeFlowUnits(unittest.TestCase):
    def _solver(self) -> Solver:
        inp = os.path.join(artifact_dir(self), "model.inp")
        shutil.copyfile(SITE_DRAINAGE_INP, inp)
        solver = Solver(inp, inp[:-4] + ".rpt", inp[:-4] + ".out")
        solver.open()
        self.addCleanup(solver.close)
        return solver

    def test_dry_run_changes_nothing(self):
        solver = self._solver()
        invert = solver.nodes[0].invert_elev
        result = ModelEditor(solver).change_flow_units(FlowUnits.CMS, dry_run=True)
        self.assertEqual(result.status, 0)
        self.assertGreater(result.values_changed, 0)
        self.assertEqual(len(result.sections), result.sections_changed)
        self.assertEqual(solver.flow_units, FlowUnits.CFS)
        self.assertEqual(solver.nodes[0].invert_elev, invert)

    def test_unknown_units_code_raises_after_another_change(self):
        # The engine keeps the detail rows of the change before, which made the
        # refusal come back as a result listing that change's sections.
        solver = self._solver()
        editor = ModelEditor(solver)
        node = solver.nodes[0]
        self.assertTrue(editor.change_flow_units(FlowUnits.CMS, dry_run=True).sections)
        for code in (-1, 6, 99):
            for dry_run in (True, False):
                with self.assertRaises(BadParamError):
                    editor.change_flow_units(code, dry_run=dry_run)
        self.assertEqual(solver.flow_units, FlowUnits.CFS)
        self.assertIsInstance(node.invert_elev, float)  # a refusal leaves views usable

    def test_convert_there_and_back(self):
        solver = self._solver()
        invert = solver.nodes[0].invert_elev
        editor = ModelEditor(solver)
        result = editor.change_flow_units(FlowUnits.CMS)
        self.assertEqual(result.status, 0)
        self.assertFalse(result.reloaded)
        self.assertEqual(solver.flow_units, FlowUnits.CMS)
        self.assertAlmostEqual(solver.nodes[0].invert_elev, invert * 0.3048, places=12)
        editor.change_flow_units(FlowUnits.CFS)
        self.assertEqual(solver.nodes[0].invert_elev, invert)

    def test_keep_rereads_the_number(self):
        solver = self._solver()
        invert = solver.nodes[0].invert_elev
        result = ModelEditor(solver).change_flow_units(FlowUnits.CMS, convert=False)
        self.assertEqual(result.status, 0)
        self.assertTrue(result.reloaded)
        self.assertEqual(solver.flow_units, FlowUnits.CMS)
        self.assertEqual(solver.nodes[0].invert_elev, invert)

    def test_series_quantity_follows_its_users(self):
        tables = self._solver().tables
        # 2-yr feeds a VOLUME rain gage; 10-yr is in the model but nothing uses it.
        self.assertEqual(tables.as_timeseries("2-yr").quantity, SeriesQuantity.RAIN_DEPTH)
        self.assertEqual(tables.as_timeseries("10-yr").quantity, SeriesQuantity.UNUSED)


if __name__ == "__main__":
    unittest.main()
