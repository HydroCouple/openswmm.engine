"""Bindings added by the December 2026 API gap review.

``Solver.open_error_locations`` (``swmm_get_error_location_at``), the GPU
device functions (``swmm_gpu_*``) and ``backend_info()`` records,
``Solver.plugins_count/plugin_get/plugin_set/plugin_remove``,
``Solver.request_cancel()`` (``swmm_engine_request_cancel``) from the stepping
thread, from another thread and from a ``run_with_callback`` callback, and the
``capabilities()`` keys that publish the backends. Every file is written to
the reviewable per-test artifact directory (CLAUDE.md §4.1).
"""

import json
import os
import threading
import unittest
from datetime import timedelta
from pathlib import Path

from openswmm.engine import (
    BackendInfo, BackendSolver, BadParamError, EngineError, EngineState, ErrorCode, GpuDevice,
    InputError,
    Solver, abi_tag, backend_info, capabilities, compatibility_key, gpu_active_device, gpu_device,
    gpu_devices, gpu_set_device, plugin_search_path_add, run_with_callback,
)

from tests._paths import SITE_DRAINAGE_INP, artifact_dir


class _Case(unittest.TestCase):
    def _solver(self, inp, stem="model"):
        d = artifact_dir(self)
        return Solver(inp, os.path.join(d, stem + ".rpt"), os.path.join(d, stem + ".out"))

    @staticmethod
    def _close_destroy(s):
        try:
            s.close()
        except Exception:
            pass
        s.destroy()

    def _running(self):
        s = self._solver(SITE_DRAINAGE_INP)
        self.addCleanup(self._close_destroy, s)
        s.open()
        s.initialize()
        s.start()
        return s


class TestOpenErrorLocations(_Case):
    def _write_broken_inp(self):
        """A subcatchment draining to an undefined node (ERROR 209), the same
        fixture test_lenient_open.py uses."""
        path = os.path.join(artifact_dir(self), "broken.inp")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(
                "[TITLE]\nError location fixture\n\n"
                "[OPTIONS]\nFLOW_UNITS CFS\nSTART_DATE 01/01/2020\nEND_DATE 01/01/2020\n\n"
                "[JUNCTIONS]\nJ1 0 4\n\n[OUTFALLS]\nO1 0 FREE\n\n"
                "[CONDUITS]\nC1 J1 O1 100 0.01 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 1 0 0 0\n\n"
                "[SUBCATCHMENTS]\nS1 RG1 UNDEFINED_ND 1 50 100 0.5 0\n\n"
                "[SUBAREAS]\nS1 0.01 0.1 0.05 0.05 25 OUTLET\n\n[INFILTRATION]\nS1 3.0 0.5 4\n\n"
                "[RAINGAGES]\nRG1 INTENSITY 1:00 1.0 TIMESERIES TS1\n\n"
                "[TIMESERIES]\nTS1 01/01/2020 00:00 0.0\n")
        return path

    def test_clean_model_has_no_locations(self):
        s = self._solver(SITE_DRAINAGE_INP)
        self.addCleanup(self._close_destroy, s)
        s.set_lenient_open(True)
        s.open()
        self.assertEqual(s.open_error_locations, [])

    def test_locations_pair_with_open_errors(self):
        s = self._solver(self._write_broken_inp())
        self.addCleanup(self._close_destroy, s)
        s.set_lenient_open(True)
        s.open()
        self.assertEqual(s.state, EngineState.OPENED)
        locations = s.open_error_locations
        self.assertGreaterEqual(len(locations), 1)
        self.assertEqual([e.message for e in locations], s.open_errors)
        for entry in locations:
            self.assertIsInstance(entry, InputError)
            self.assertIsInstance(entry.section, str)
            self.assertGreaterEqual(entry.line, 0)
            if entry.line:
                self.assertTrue(entry.section, "a located row names its section")
        rows = [e for e in locations if e.line]
        self.assertTrue(rows, "the undefined-outlet error is read from a [SUBCATCHMENTS] row")
        self.assertEqual(rows[0].section, "SUBCATCHMENTS")
        self.assertEqual(json.loads(json.dumps(rows[0]._asdict()))["line"], rows[0].line)


class TestBackendsAndGpuDevices(_Case):
    def test_backend_info_is_a_record(self):
        info = backend_info(BackendSolver.FV_NETWORK, "CPU")
        self.assertIsInstance(info, BackendInfo)
        self.assertTrue(info.usable)
        self.assertEqual(info.reason, "")
        self.assertIsInstance(info.device_mem_bytes, int)
        with self.assertRaises(EngineError):
            backend_info(99, "CPU")

    def test_device_choice_round_trip(self):
        before = gpu_device()
        self.assertIsInstance(before, int)
        self.addCleanup(gpu_set_device, before)
        gpu_set_device(-1)
        # The environment variable, when set, overrides the stored choice.
        if "OPENSWMM_GPU_DEVICE" not in os.environ:
            self.assertEqual(gpu_device(), -1)
        with self.assertRaises(EngineError) as caught:
            gpu_set_device(-2)
        self.assertEqual(caught.exception.code_enum, ErrorCode.BADPARAM)

    def test_device_listing(self):
        for backend in ("OMP", "CUDA", "HIP", "SYCL"):
            devices = gpu_devices(backend)
            self.assertIsInstance(devices, list)
            for i, dev in enumerate(devices):
                self.assertIsInstance(dev, GpuDevice)
                self.assertEqual(dev.index, i)
                self.assertIsInstance(dev.usable, bool)
                self.assertTrue(dev.usable or dev.reason, "an unusable device says why")
            self.assertGreaterEqual(gpu_active_device(backend), -1)
        # The listing agrees with the backend probe: a usable OMP backend has its one device.
        if backend_info(BackendSolver.FV_NETWORK, "OMP").usable:
            self.assertEqual(len(gpu_devices("OMP")), 1)
        with self.assertRaises(EngineError):
            gpu_devices("CPU")

    def test_plugin_search_path_takes_a_folder(self):
        # A folder is accepted, as text or as a path, and twice; what is not a folder is refused.
        folder = Path(__file__).resolve().parent
        here = Path(__file__).resolve()
        plugin_search_path_add(folder)
        plugin_search_path_add(str(folder))
        for bad in ("", folder / "no-such-folder", here):
            with self.assertRaises(BadParamError):
                plugin_search_path_add(bad)
        # An engine created afterwards still opens: the folder holds no plugin library.
        s = self._solver(SITE_DRAINAGE_INP, "plugin_search_path")
        try:
            s.open()
        finally:
            self._close_destroy(s)

    def test_capabilities_publish_backends(self):
        caps = capabilities()
        self.assertEqual(caps["abi_tag"], abi_tag())
        self.assertEqual(caps["compatibility_key"], compatibility_key())
        api, _, toolchain = compatibility_key().rpartition(":")
        self.assertRegex(api, r"^openswmm-engine-compat/1:[0-9a-f]{64}$")
        self.assertRegex(toolchain, r"^[a-z0-9_.+-]+$")
        self.assertEqual(set(caps["backends"]), {"fv_network", "surface_2d"})
        self.assertEqual(set(caps["backends"]["fv_network"]), {"CPU", "OMP", "CUDA", "HIP", "SYCL", "METAL"})
        self.assertTrue(caps["backends"]["fv_network"]["CPU"]["usable"])
        self.assertEqual(set(caps["gpu_devices"]), {"OMP", "CUDA", "HIP", "SYCL"})
        json.dumps(caps)  # JSON types only


class TestSolverPlugins(_Case):
    def test_plugin_rows_round_trip(self):
        s = self._solver(SITE_DRAINAGE_INP)
        self.addCleanup(self._close_destroy, s)
        s.open()
        base = s.plugins_count()
        s.plugin_set("my_plugin", "--level 2")
        self.assertEqual(s.plugins_count(), base + 1)
        self.assertEqual(s.plugin_get(base), ("my_plugin", "--level 2"))
        s.plugin_set("my_plugin", "--level 3")       # same key: args replaced, no new row
        self.assertEqual(s.plugins_count(), base + 1)
        self.assertEqual(s.plugin_get(base)[1], "--level 3")
        s.plugin_remove("my_plugin")
        self.assertEqual(s.plugins_count(), base)
        s.plugin_remove("my_plugin")                 # idempotent


class TestRequestCancel(_Case):
    def test_next_step_is_cancelled_once_and_the_run_can_go_on(self):
        s = self._running()
        first = s.step()
        self.assertGreater(first, timedelta(0))
        s.request_cancel()
        with self.assertRaises(EngineError) as caught:
            s.step()
        self.assertEqual(caught.exception.code_enum, ErrorCode.CANCELLED)
        self.assertEqual(s.state, EngineState.RUNNING, "a cancel does not change the state")
        # The request was consumed: stepping resumes, and the run ends normally.
        self.assertGreater(s.step(), first)
        s.end()
        s.report()
        self.assertEqual(s.state, EngineState.ENDED)

    def test_stride_honours_a_cancel_from_another_thread(self):
        s = self._running()
        s.step()
        worker = threading.Thread(target=s.request_cancel)
        worker.start()
        worker.join()
        with self.assertRaises(EngineError) as caught:
            s.stride(10)
        self.assertEqual(caught.exception.code_enum, ErrorCode.CANCELLED)
        s.end()

    def test_a_registered_progress_callback_returning_false_cancels_the_next_step(self):
        s = self._running()
        fractions = []

        def stop(frac):
            fractions.append(frac)
            return False

        s.set_progress_callback(stop)
        s.step()                                 # fires the callback, which requests the cancel
        self.assertEqual(len(fractions), 1)
        with self.assertRaises(EngineError) as caught:
            s.step()
        self.assertEqual(caught.exception.code_enum, ErrorCode.CANCELLED)
        s.set_progress_callback(None)
        s.step()                                 # the request was consumed; the run goes on
        s.end()

    def test_a_progress_callback_returning_false_cancels_a_run(self):
        d = artifact_dir(self)
        rpt, out = os.path.join(d, "cancelled.rpt"), os.path.join(d, "cancelled.out")
        seen = []

        def stop_at_once(frac):
            seen.append(frac)
            return False

        with self.assertRaises(EngineError) as caught:
            run_with_callback(SITE_DRAINAGE_INP, rpt, out, stop_at_once)
        self.assertEqual(caught.exception.code_enum, ErrorCode.CANCELLED)
        self.assertEqual(len(seen), 1, "the run stopped at the step after the first callback")
        self.assertTrue(os.path.exists(rpt), "the accepted steps were finalized and reported")

    def test_a_callback_returning_none_runs_to_the_end(self):
        d = artifact_dir(self)
        fractions = []
        run_with_callback(SITE_DRAINAGE_INP, os.path.join(d, "full.rpt"),
                          os.path.join(d, "full.out"), fractions.append)
        self.assertGreater(len(fractions), 1)
        self.assertAlmostEqual(max(fractions), 1.0, places=2)


if __name__ == "__main__":
    unittest.main()
