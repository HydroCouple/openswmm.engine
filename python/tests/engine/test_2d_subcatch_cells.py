"""Subcatchments that deliver their runoff to 2D cells ([2D_SUBCATCHMENT_CELL_MAP]).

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

from openswmm.engine import EngineError, Solver
from openswmm.engine._2d import Surface2D

_OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "output")
_SQUARES = [(i, j) for j in range(3) for i in range(3) if (i, j) != (1, 1)]
_VX = np.array([10.0 * i for _ in range(4) for i in range(4)])
_VY = np.array([10.0 * j for j in range(4) for _ in range(4)])
_CELLS = np.array([c for i, j in _SQUARES for v in [4 * j + i]
                   for c in ((v, v + 1, v + 5, -1), (v, v + 5, v + 4, -1))])
_ROOF = [(10, 10), (20, 10), (20, 20), (10, 20)]


def _deck():
    vertices = "\n".join(f"{x:g} {y:g} 0" for x, y in zip(_VX, _VY))
    cells = "\n".join(f"{a} {b} {c} 0.03" for a, b, c, _ in _CELLS)
    outline = "\n".join(f"R1 {x} {y}" for x, y in _ROOF)
    return f"""[OPTIONS]
FLOW_UNITS CMS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2026
END_DATE 01/01/2026
END_TIME 01:00:00
WET_STEP 00:01:00
ROUTING_STEP 5

[RAINGAGES]
RG1 INTENSITY 0:05 1.0 TIMESERIES TS1

[TIMESERIES]
TS1 0:00 50
TS1 0:30 0

[SUBCATCHMENTS]
R1 RG1 J1 0.01 100 10 1 0

[SUBAREAS]
R1 0.012 0.1 1.0 2.5 25 OUTLET

[INFILTRATION]
R1 75 12 4 7 0

[JUNCTIONS]
J1 0 2

[OUTFALLS]
O1 -1 FREE NO

[CONDUITS]
C1 J1 O1 10 0.013 0 0

[XSECTIONS]
C1 CIRCULAR 1 0 0 0

[2D_OPTIONS]
RAINFALL_MODE NONE

[2D_VERTICES]
{vertices}

[2D_TRIANGLES]
{cells}

[POLYGONS]
{outline}
"""


class TestSubcatchCells(unittest.TestCase):
    def _open(self, name):
        os.makedirs(_OUT, exist_ok=True)
        base = os.path.join(_OUT, name)
        with open(base + ".inp", "w") as f:
            f.write(_deck())
        solver = Solver(base + ".inp", base + ".rpt", base + ".out")
        solver.open()
        self.addCleanup(solver.close)
        return solver

    def test_set_read_clear(self):
        s = self._open("subcatch_cells")
        mesh = s.surface2d
        self.assertIsNone(mesh.get_subcatch_cells("R1"))
        mesh.set_subcatch_cells("R1", [3, 5], [0.25, 0.75])
        self.assertEqual(mesh.get_subcatch_cells(0), [(3, 0.25), (5, 0.75)])
        self.assertEqual(mesh.subcatch_cell_rows(), [(0, 3, 0.25), (0, 5, 0.75)])
        self.assertIsNone(s.subcatchments["R1"].outlet)
        with self.assertRaises(EngineError):
            mesh.set_subcatch_cells("R1", [3, 5], [0.25, 0.25])
        with self.assertRaises(ValueError):
            mesh.set_subcatch_cells("R1", [3, 5], [1.0])
        with self.assertRaises(KeyError):
            mesh.set_subcatch_cells("NOPE")
        s.subcatchments["R1"].set_outlet_node("J1")
        self.assertIsNone(mesh.get_subcatch_cells("R1"))
        mesh.set_subcatch_cells("R1")
        self.assertEqual(mesh.get_subcatch_cells("R1"), [])
        self.assertEqual([row[:2] for row in mesh.subcatch_cell_rows()], [(0, None)])
        mesh.clear_subcatch_cells("R1")
        self.assertIsNone(mesh.get_subcatch_cells("R1"))

    def test_runoff_reaches_the_mesh(self):
        s = self._open("subcatch_cells_run")
        s.surface2d.set_subcatch_cells("R1")
        s.initialize()
        s.start()
        for _ in range(240):
            s.step()
        self.assertGreater(s.surface2d.get_depths().sum(), 0.0)

    def test_preview(self):
        roof, meshed = Surface2D.hole_cells(_VX, _VY, _CELLS, [_ROOF, [(1, 1), (5, 1), (5, 5)]])
        self.assertEqual(roof.perimeter, 40.0)
        self.assertEqual(len(roof.cells), 4)
        np.testing.assert_allclose(roof.fractions, 0.25)
        self.assertEqual((meshed.hole, len(meshed.cells)), (-1, 0))


if __name__ == "__main__":
    unittest.main()
