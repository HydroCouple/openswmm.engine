"""Rainfall by region tag and bulk rainfall forcing on the 2D mesh (issue #411).

Inputs and outputs are written to ``output/`` beside this file for review.

@author: Caleb Buahin
"""

from __future__ import annotations

import os
import unittest

import numpy as np

try:
    import openswmm.engine._2d  # noqa: F401
except ImportError as _exc:  # pragma: no cover - environment dependent
    raise unittest.SkipTest(f"requires compiled engine: {_exc}")

from openswmm.engine import EngineError, ForcingPersist, Rainfall2DRow, Solver

_OUT_DIR = os.path.join(os.path.dirname(__file__), "output")
_MM_HR = 0.001 / 3600.0

_DECK = """[OPTIONS]
FLOW_UNITS CMS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2026
END_DATE 01/01/2026
END_TIME 00:10:00
ROUTING_STEP 5
[RAINGAGES]
A INTENSITY 1:00 1.0 TIMESERIES TA
B INTENSITY 1:00 1.0 TIMESERIES TB
[TIMESERIES]
TA 0:00 10
TB 0:00 40
[2D_OPTIONS]
RAINFALL_MODE NONE
[2D_VERTICES]
0 0 0
20 0 0
20 20 0
0 20 0
10 10 0
[2D_TRIANGLES]
0 1 4 0.03 0 URBAN
1 2 4 0.03 0 URBAN
2 3 4 0.03 0 PARK
3 0 4 0.03 0
"""


class TestRainfall2D(unittest.TestCase):
    def _open(self, name):
        os.makedirs(_OUT_DIR, exist_ok=True)
        base = os.path.join(_OUT_DIR, name)
        with open(base + ".inp", "w", encoding="utf-8") as f:
            f.write(_DECK)
        solver = Solver(base + ".inp", base + ".rpt", base + ".out")
        solver.open()
        self.addCleanup(solver.close)
        return solver

    def _start(self, solver):
        solver.initialize()
        solver.start()
        solver.step()
        solver.step()

    def test_tags_assign_gages(self):
        s = self._open("rainfall_tags")
        tags = s.surface2d.rainfall_tags
        self.assertEqual(len(tags), 0)
        tags["URBAN"] = Rainfall2DRow(gage=1, factor=0.8)
        tags["PARK"] = {"gage": "A"}
        with self.assertRaises(KeyError):
            tags["PARK"] = ("NOGAGE", 1.0)
        tags["OTHER"] = Rainfall2DRow(0)
        del tags["OTHER"]
        self.assertEqual(dict(tags), {"URBAN": (1, 0.8), "PARK": (0, 1.0)})
        with self.assertRaises(KeyError):
            tags["OTHER"]
        self._start(s)
        np.testing.assert_allclose(
            s.surface2d.get_rainfall_bulk(), np.array([32, 32, 10, 0]) * _MM_HR, atol=1e-12)
        with self.assertRaises(EngineError):
            tags["PARK"] = Rainfall2DRow(0)

    def test_bulk_forcing(self):
        s = self._open("rainfall_bulk")
        self._start(s)
        mesh, hold = s.surface2d, ForcingPersist.PERSIST
        mesh.force_rainfall_bulk([1e-6, 2e-6, 3e-6, 4e-6], persist=hold)
        mesh.force_rainfall_bulk(np.array([9e-6]), [2], persist=hold)
        s.step()
        s.step()
        np.testing.assert_allclose(mesh.get_rainfall_bulk(), [1e-6, 2e-6, 9e-6, 4e-6], rtol=1e-12)
        with self.assertRaises(ValueError):
            mesh.force_rainfall_bulk([1e-6])
        with self.assertRaises(ValueError):
            mesh.force_rainfall_bulk([1e-6, 1e-6], [0])
        with self.assertRaises(EngineError):
            mesh.force_rainfall_bulk([1e-6], [4])


if __name__ == "__main__":
    unittest.main()
