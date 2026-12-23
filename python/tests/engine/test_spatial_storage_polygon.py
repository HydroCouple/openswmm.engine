"""``Spatial.storage_polygon`` / ``set_storage_polygon`` — a storage unit's
``[Polygons]`` footprint (``swmm_spatial_get/set_storage_polygon(_count)``):
empty when none, round-trips a ring, an empty array removes it, and a node
that is not a storage unit is refused. The fixture is written to the
reviewable per-test artifact directory (CLAUDE.md §4.1)."""

import os
import unittest

import numpy as np

from openswmm.engine import EngineError, Solver

from tests._paths import artifact_dir


class TestStoragePolygon(unittest.TestCase):
    def _write_inp(self):
        path = os.path.join(artifact_dir(self), "storage.inp")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(
                "[TITLE]\nStorage footprint fixture\n\n"
                "[OPTIONS]\nFLOW_UNITS CMS\nSTART_DATE 01/01/2020\nEND_DATE 01/01/2020\n"
                "ROUTING_STEP 60\n\n"
                "[JUNCTIONS]\n;;Name Elev MaxDepth InitDepth SurDepth Aponded\nJ1 10 3 0 0 0\n\n"
                "[STORAGE]\n;;Name Elev MaxDepth InitDepth Shape A1 A2 A0 SurDepth Fevap\n"
                "SU1 5 4 0 FUNCTIONAL 0 0 100 0 0\n\n"
                "[OUTFALLS]\n;;Name Elev Type\nO1 0 FREE\n\n"
                "[CONDUITS]\n;;Name From To Length Rough InOff OutOff\n"
                "C1 J1 SU1 100 0.013 0 0\nC2 SU1 O1 100 0.013 0 0\n\n"
                "[XSECTIONS]\nC1 CIRCULAR 1 0 0 0\nC2 CIRCULAR 1 0 0 0\n\n"
                "[COORDINATES]\nJ1 0 0\nSU1 100 0\nO1 200 0\n")
        return path

    def _solver(self):
        d = artifact_dir(self)
        s = Solver(self._write_inp(), os.path.join(d, "storage.rpt"), os.path.join(d, "storage.out"))
        self.addCleanup(self._close_destroy, s)
        s.open()
        return s

    @staticmethod
    def _close_destroy(s):
        try:
            s.close()
        except Exception:
            pass
        s.destroy()

    def test_round_trip_and_removal(self):
        s = self._solver()
        self.assertEqual(s.spatial.storage_polygon("SU1").shape, (0, 2))
        ring = np.array([[90.0, -5.0], [110.0, -5.0], [110.0, 5.0], [90.0, 5.0]])
        s.spatial.set_storage_polygon("SU1", ring)
        back = s.spatial.storage_polygon("SU1")
        self.assertEqual(back.dtype, np.float64)
        np.testing.assert_allclose(back, ring)
        self.assertTrue(back.flags.owndata or back.base is not ring, "an owned copy")
        s.spatial.set_storage_polygon("SU1", np.empty((0, 2)))
        self.assertEqual(s.spatial.storage_polygon("SU1").shape, (0, 2))

    def test_non_storage_node_is_refused(self):
        s = self._solver()
        ring = [[0.0, 0.0], [1.0, 0.0], [1.0, 1.0]]
        with self.assertRaises(EngineError):
            s.spatial.set_storage_polygon("J1", ring)
        self.assertEqual(s.spatial.storage_polygon("SU1").shape, (0, 2), "nothing changed")


if __name__ == "__main__":
    unittest.main()
