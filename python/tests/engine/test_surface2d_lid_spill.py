"""``Surface2D.get_node_spill_withheld_bulk`` and ``get_node_lid_state(s)``
(``swmm_2d_get_node_spill_withheld_bulk``, ``swmm_node_get_2d_lid_state(+_bulk)``)
against the complete 2D example model; skips when the build lacks 2D."""

from __future__ import annotations

import os
import unittest

import numpy as np

try:
    import openswmm.engine._2d  # noqa: F401
except ImportError as _exc:  # pragma: no cover - environment dependent
    raise unittest.SkipTest(f"requires compiled engine with 2D: {_exc}")

from openswmm.engine import BadIndexError, EngineError, Solver  # noqa: E402

from tests._paths import TESTS_DIR, artifact_dir  # noqa: E402

TWOD_EXAMPLE_INP = os.path.join(os.path.dirname(os.path.dirname(TESTS_DIR)),
                                "examples", "2d_complete_example.inp")


class TestSurface2dLidAndSpill(unittest.TestCase):
    def _running(self):
        d = artifact_dir(self)
        s = Solver(TWOD_EXAMPLE_INP, os.path.join(d, "twod.rpt"), os.path.join(d, "twod.out"))
        self.addCleanup(self._close_destroy, s)
        s.open()
        s.initialize()
        s.start()
        s.step()
        return s

    @staticmethod
    def _close_destroy(s):
        try:
            s.close()
        except Exception:
            pass
        s.destroy()

    def test_spill_withheld_bulk_is_one_value_per_node(self):
        s = self._running()
        withheld = s.surface2d.get_node_spill_withheld_bulk()
        self.assertEqual(withheld.dtype, np.float64)
        self.assertEqual(withheld.shape, (len(s.nodes),))
        self.assertTrue(np.all(withheld >= 0.0))
        # A fresh buffer each call: writing to one result does not change the next.
        withheld[0] = 123.0
        self.assertNotEqual(s.surface2d.get_node_spill_withheld_bulk()[0], 123.0)

    def test_lid_states_per_node_and_singly(self):
        s = self._running()
        states = s.surface2d.get_node_lid_states()
        self.assertEqual(states.shape, (len(s.nodes),))
        self.assertTrue(set(np.unique(states)) <= {0, 1, 2})
        for idx in range(len(s.nodes)):
            state, blown, remaining = s.surface2d.get_node_lid_state(idx)
            self.assertEqual(state, states[idx])
            self.assertGreaterEqual(blown, 0.0)
            self.assertGreaterEqual(remaining, -1.0)
            if state != 2:
                self.assertEqual(blown, 0.0)
        with self.assertRaises((BadIndexError, EngineError)):
            s.surface2d.get_node_lid_state(len(s.nodes))


if __name__ == "__main__":
    unittest.main()
