"""[2D_REFINEMENT] through the Python bindings: the refinement forest a mesher
builds the tree with, and the rows a model carries.

Plan 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19, phase A2'. A forest is
built from a base mesh, refined, its new midpoints raised, and its closure
and rows written as a model; the model opens with the rows, passes the
attach-and-closure check, and writes the section back. Rows set through the
API behave the same; a tampered triangle list is reported.

Outputs land in ``tests/_artifacts/<test id>/`` for review (project
convention — no hidden temp files).
"""

from __future__ import annotations

import os
import unittest

import numpy as np

from openswmm.engine import HAS_2D, Solver

from ._paths import artifact_dir

if HAS_2D:
    from openswmm.engine import RefinementForest

_HEAD = """\
[OPTIONS]
FLOW_UNITS           CMS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2026
START_TIME           00:00:00
END_DATE             01/01/2026
END_TIME             00:02:00
REPORT_STEP          00:01:00
ROUTING_STEP         1

[JUNCTIONS]
J1      0.0   1.0       0          0         0

[OUTFALLS]
O1     -0.5    FREE  NO

[CONDUITS]
C1      J1    O1  30.0    0.013      0         0          0

[XSECTIONS]
C1      CIRCULAR  0.3    0      0      0      1

[2D_OPTIONS]
MOMENTUM_EQUATION FULL_SWE
REPORT_2D        NO
"""


def _base():
    x = np.array([0, 10, 20, 0, 10, 20], dtype=float)
    y = np.array([0, 0, 0, 10, 10, 10], dtype=float)
    z = np.ones(6)
    tri = np.array([[0, 1, 4], [0, 4, 3], [1, 2, 5], [1, 5, 4]], dtype=np.int32)
    return x, y, z, tri


def _deck(closure, section, swap=None):
    lines = [_HEAD, "\n[2D_VERTICES]\n"]
    for xv, yv, zv in zip(closure.x, closure.y, closure.z):
        lines.append(f"{float(xv)!r} {float(yv)!r} {float(zv)!r}\n")
    lines.append("\n[2D_TRIANGLES]\n")
    tri = closure.triangles.copy()
    if swap is not None:
        tri[[swap[0], swap[1]]] = tri[[swap[1], swap[0]]]
    for a, b, c in tri:
        lines.append(f"{a} {b} {c} 0.03\n")
    if section:
        lines.append("\n" + section)
    return "".join(lines)


@unittest.skipUnless(HAS_2D, "engine built without the 2D module")
class RefinementForestTests(unittest.TestCase):
    def setUp(self):
        self.out = artifact_dir(self)

    def _write(self, name, text):
        path = os.path.join(self.out, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        return path

    def _open(self, inp):
        s = Solver(inp, inp + ".rpt", inp + ".out")
        s.open()
        return s

    def test_forest_refines_and_writes_rows(self):
        x, y, z, tri = _base()
        f = RefinementForest(x, y, z, tri)
        self.assertEqual((f.vertex_count, f.node_count, f.leaf_count), (6, 4, 4))
        self.assertEqual(list(f.leaves()), [0, 1, 2, 3])
        self.assertEqual(f.refine([0, 3]), 2)
        self.assertEqual((f.vertex_count, f.node_count, f.leaf_count), (11, 12, 10))
        node = f.node(0)
        self.assertEqual((node.v1, node.v2, node.v3, node.level, node.is_leaf), (0, 1, 4, 0, False))
        vx, vy, vz = f.vertices()
        self.assertEqual(len(vx), 11)
        mid = [v for v in range(6, 11) if vx[v] == 10.0 and vy[v] == 5.0]
        self.assertEqual(len(mid), 1)
        f.set_vertex_z(mid[0], 1.02)
        self.assertAlmostEqual(f.terrain_error(0), 0.02, places=12)
        self.assertEqual(f.terrain_error(1), 0.0)
        closure = f.closure()
        self.assertEqual(closure.triangles.shape, (12, 3))
        self.assertEqual(int(closure.green.sum()), 4)
        self.assertEqual(closure.z[mid[0]], 1.02)
        base, split = f.rows()
        np.testing.assert_array_equal(base, tri)
        self.assertEqual(split.shape, (2, 4))
        section = f.section()
        self.assertTrue(section.startswith("[2D_REFINEMENT]\n"))
        self.assertEqual(section.count("SPLIT"), 2 + 1)  # two rows and the header comment
        with self.assertRaises(ValueError):
            RefinementForest(x, y, z, np.array([[0, 1, 9]], dtype=np.int32))

    def test_model_carries_and_checks_the_rows(self):
        x, y, z, tri = _base()
        f = RefinementForest(x, y, z, tri)
        f.refine([0, 3])
        closure, section = f.closure(), f.section()
        base, split = f.rows()

        inp = self._write("tree.inp", _deck(closure, section))
        s = self._open(inp)
        try:
            b, sp = s.surface2d.refinement_rows()
            np.testing.assert_array_equal(b, base)
            np.testing.assert_array_equal(sp, split)
            valid, why = s.surface2d.refinement_check()
            self.assertTrue(valid, why)
            self.assertEqual(why, "")
            saved = os.path.join(self.out, "tree.written.inp")
            s.write(saved)
        finally:
            s.close()
        with open(saved, encoding="utf-8") as fh:
            self.assertIn(section, fh.read())

        plain = self._write("plain.inp", _deck(closure, ""))
        s = self._open(plain)
        try:
            b, sp = s.surface2d.refinement_rows()
            self.assertEqual((b.shape, sp.shape), ((0, 3), (0, 4)))
            valid, why = s.surface2d.refinement_check()
            self.assertFalse(valid)
            self.assertIn("no [2D_REFINEMENT] rows", why)
            s.surface2d.set_refinement(base, split)
            b, sp = s.surface2d.refinement_rows()
            np.testing.assert_array_equal(b, base)
            np.testing.assert_array_equal(sp, split)
            self.assertTrue(s.surface2d.refinement_check()[0])
            s.surface2d.set_refinement([], [])
            self.assertEqual(s.surface2d.refinement_rows()[0].shape, (0, 3))
        finally:
            s.close()

        swapped = self._write("swapped.inp", _deck(closure, section, swap=(2, 3)))
        s = self._open(swapped)
        try:
            valid, why = s.surface2d.refinement_check()
            self.assertFalse(valid)
            self.assertIn("triangle 2 ", why)
        finally:
            s.close()


if __name__ == "__main__":
    unittest.main()
