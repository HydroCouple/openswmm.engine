"""``Pollutant.inflow_conc`` — the ``[POLLUTANTS]`` Cinflow column
(``swmm_pollutant_get/set_inflow_conc``): read, set, refuse a negative value,
and settable while the simulation runs."""

import os
import unittest

from openswmm.engine import BadParamError, Solver

from tests._paths import SITE_DRAINAGE_INP, artifact_dir


class TestPollutantInflowConc(unittest.TestCase):
    def _solver(self):
        d = artifact_dir(self)
        s = Solver(SITE_DRAINAGE_INP, os.path.join(d, "model.rpt"), os.path.join(d, "model.out"))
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

    def test_read_set_and_refuse_negative(self):
        s = self._solver()
        self.assertGreater(len(s.pollutants), 0, "the fixture carries pollutants")
        p = s.pollutants[0]
        self.assertIsInstance(p.inflow_conc, float)
        self.assertGreaterEqual(p.inflow_conc, 0.0)
        p.inflow_conc = 12.5
        self.assertEqual(p.inflow_conc, 12.5)
        with self.assertRaises(BadParamError):
            p.inflow_conc = -1.0
        self.assertEqual(p.inflow_conc, 12.5, "a refused value stores nothing")

    def test_settable_while_running(self):
        s = self._solver()
        s.initialize()
        s.start()
        s.step()
        p = s.pollutants[0]
        p.inflow_conc = 3.0
        self.assertEqual(p.inflow_conc, 3.0)
        s.step()
        self.assertEqual(p.inflow_conc, 3.0)
        s.end()


if __name__ == "__main__":
    unittest.main()
