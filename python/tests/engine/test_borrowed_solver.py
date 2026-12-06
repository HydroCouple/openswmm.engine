"""A Solver can borrow an engine that a C host owns (``Solver.from_handle``).

The host here is plain C through ctypes, the way SWMMVis holds its model
engine. A borrowed solver reads and edits the host's model but cannot change
its lifecycle or replace its callbacks; ``close()`` only lets go of it, and
every view minted from it goes stale. It answers only on the thread that
borrowed it. Outputs go to ``tests/_artifacts/`` for review.
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import ctypes as ct
from datetime import timedelta
import gc
import os
import unittest

try:
    import openswmm.engine._solver as _extension
    from openswmm.engine import EngineState, Solver, SplitFrame
    from openswmm.engine._exceptions import BadHandleError, LifecycleError, StaleObjectError
except ImportError as _exc:  # pragma: no cover - environment dependent
    raise unittest.SkipTest(f"requires compiled engine: {_exc}")

from tests._capi import load_engine_api
from tests._paths import SITE_DRAINAGE_INP, artifact_dir

_API = load_engine_api(_extension)
_H = ct.c_void_p
_STEP_END = ct.CFUNCTYPE(None, _H, ct.c_double, ct.c_double, ct.c_void_p)


def _fn(name, *argtypes, restype=ct.c_int):
    fn = getattr(_API, name)
    fn.argtypes, fn.restype = list(argtypes), restype
    return fn


_create = _fn("swmm_engine_create", restype=_H)
_open = _fn("swmm_engine_open", _H, ct.c_char_p, ct.c_char_p, ct.c_char_p, ct.c_char_p)
_initialize = _fn("swmm_engine_initialize", _H)
_start = _fn("swmm_engine_start", _H, ct.c_int)
_step = _fn("swmm_engine_step", _H, ct.POINTER(ct.c_double))
_end = _fn("swmm_engine_end", _H)
_close = _fn("swmm_engine_close", _H)
_destroy = _fn("swmm_engine_destroy", _H, restype=None)
_get_state = _fn("swmm_engine_get_state", _H, ct.POINTER(ct.c_int))
_node_count = _fn("swmm_node_count", _H)
_set_step_end = _fn("swmm_set_step_end_callback", _H, _STEP_END, ct.c_void_p)


class _Host:
    """A C host that creates, opens, runs and destroys its own engine."""

    def __init__(self, case: unittest.TestCase, name: str = "host") -> None:
        folder = artifact_dir(case)
        self.address = _create()
        assert self.address, "swmm_engine_create failed"
        rc = _open(self.address, os.fsencode(SITE_DRAINAGE_INP),
                   os.fsencode(os.path.join(folder, f"{name}.rpt")),
                   os.fsencode(os.path.join(folder, f"{name}.out")), None)
        assert rc == 0, f"swmm_engine_open returned {rc}"
        case.addCleanup(self.destroy)

    def state(self) -> EngineState:
        value = ct.c_int(0)
        assert _get_state(self.address, ct.byref(value)) == 0
        return EngineState(value.value)

    def node_count(self) -> int:
        return _node_count(self.address)

    def run(self, steps: int) -> None:
        assert _initialize(self.address) == 0
        assert _start(self.address, 1) == 0
        elapsed = ct.c_double(0.0)
        for _ in range(steps):
            assert _step(self.address, ct.byref(elapsed)) == 0
        assert _end(self.address) == 0

    def destroy(self) -> None:
        if self.address:
            _close(self.address)
            _destroy(self.address)
            self.address = None


def _in_other_thread(fn):
    """Run fn on a new thread; return its exception, or None."""
    def call():
        try:
            fn()
        except BaseException as error:  # noqa: BLE001 - returned to the test
            return error
        return None
    with ThreadPoolExecutor(max_workers=1) as pool:
        return pool.submit(call).result()


class TestBorrowedSolver(unittest.TestCase):
    def borrow(self, host: _Host) -> Solver:
        solver = Solver.from_handle(host.address)
        self.addCleanup(solver.close)
        return solver

    def test_reads_and_edits_the_host_model(self):
        host = _Host(self)
        solver = self.borrow(host)
        self.assertEqual(solver.handle, host.address)
        self.assertEqual(solver.state, EngineState.OPENED)
        self.assertEqual(len(solver.nodes), host.node_count())
        node = solver.nodes["J1"]
        self.assertEqual(node.invert_elev, 4973.0)
        node.invert_elev = 4972.5
        solver.close()
        again = self.borrow(host)
        self.assertEqual(again.nodes["J1"].invert_elev, 4972.5)

    def test_lifecycle_calls_are_refused(self):
        host = _Host(self)
        solver = self.borrow(host)
        folder = artifact_dir(self)
        iface = os.path.join(folder, "runoff.iface")
        refused = {
            "create": solver.create,
            "set_lenient_open": solver.set_lenient_open,
            "open": solver.open,
            "open_metadata": solver.open_metadata,
            "open_simulation_period": solver.open_simulation_period,
            "initialize": solver.initialize,
            "start": solver.start,
            "advance_to": lambda: solver.advance_to(60.0),
            "step": solver.step,
            "stride": lambda: solver.stride(1),
            "steps": lambda: next(solver.steps()),
            "until": lambda: solver.until(timedelta(hours=1)),
            "end": solver.end,
            "report": solver.report,
            "destroy": solver.destroy,
            "run": solver.run,
            # G-0011: every other call that moves the host's simulated time.
            "coupling.advance_to": lambda: solver.coupling.advance_to(60.0),
            "split.evaluate": lambda: solver.split.evaluate(0, SplitFrame()),
            "checkpoints.start_session": solver.checkpoints.start_session,
            "checkpoints.restore": lambda: solver.checkpoints.restore(
                os.path.join(folder, "checkpoint.bin")),
            "__enter__": solver.__enter__,
            "open_runoff_interface_write": lambda: solver.open_runoff_interface_write(iface),
            "open_runoff_interface_read": lambda: solver.open_runoff_interface_read(iface),
            "save_runoff_step": lambda: solver.save_runoff_step(1.0),
            "read_runoff_step": solver.read_runoff_step,
            "close_runoff_interface": solver.close_runoff_interface,
        }
        for name, call in refused.items():
            with self.subTest(name):
                with self.assertRaises(LifecycleError) as caught:
                    call()
                self.assertIn("borrowed", str(caught.exception))
        self.assertEqual(host.state(), EngineState.OPENED)
        self.assertFalse(os.path.exists(iface))
        self.assertEqual(len(solver.nodes), host.node_count())

    def test_callback_setters_are_refused_and_the_host_keeps_its_slots(self):
        host = _Host(self)
        calls = []
        host_callback = _STEP_END(lambda engine, sim_time, dt, user: calls.append(dt))
        self.assertEqual(_set_step_end(host.address, host_callback, None), 0)
        solver = self.borrow(host)
        surface = Solver()
        refused = {
            "set_phase_callback": solver.set_phase_callback,
            "set_step_begin_callback": solver.set_step_begin_callback,
            "set_step_end_callback": solver.set_step_end_callback,
            "set_warning_callback": solver.set_warning_callback,
            "set_progress_callback": solver.set_progress_callback,
            "split.set_callback": solver.split.set_callback,
            "material_split.set_transport": solver.material_split.set_transport,
        }
        for name, setter in refused.items():
            for value in (lambda *args: None, None):
                with self.subTest(name, value=value), self.assertRaises(LifecycleError) as caught:
                    setter(value)
                self.assertIn("borrowed", str(caught.exception))
        with self.assertRaises(LifecycleError):
            solver.material_split.bind(surface)
        solver.close()
        host.run(steps=3)
        self.assertEqual(len(calls), 3)

    def test_close_lets_go_and_invalidates_views(self):
        host = _Host(self)
        solver = self.borrow(host)
        nodes = solver.nodes
        node = nodes["J1"]
        surface = solver.surface2d
        generation = solver.generation
        count = len(nodes)
        solver.close()
        self.assertGreater(solver.generation, generation)
        self.assertEqual(host.state(), EngineState.OPENED)
        self.assertEqual(host.node_count(), count)
        with self.assertRaises(BadHandleError):
            _ = solver.handle
        with self.assertRaises(BadHandleError):
            len(nodes)
        with self.assertRaises(StaleObjectError):
            _ = node.invert_elev
        with self.assertRaises(StaleObjectError):
            _ = surface.is_active
        solver.close()  # idempotent
        host.run(steps=2)

    def test_host_replaces_its_engine(self):
        host = _Host(self, "first")
        solver = self.borrow(host)
        node = solver.nodes["J1"]
        solver.close()  # the host lets its borrowers go before it destroys the engine
        host.destroy()
        with self.assertRaises(BadHandleError):
            _ = solver.state
        with self.assertRaises(StaleObjectError):
            _ = node.invert_elev
        replacement = _Host(self, "second")
        again = self.borrow(replacement)
        self.assertEqual(again.nodes["J1"].invert_elev, 4973.0)

    def test_bound_to_the_borrowing_thread(self):
        host = _Host(self)
        solver = self.borrow(host)
        for name, call in {"handle": lambda: solver.handle,
                           "nodes": lambda: len(solver.nodes),
                           "state": lambda: solver.state,
                           "close": solver.close}.items():
            with self.subTest(name):
                error = _in_other_thread(call)
                self.assertIsInstance(error, LifecycleError)
                self.assertIn("thread", str(error))
        self.assertEqual(len(solver.nodes), host.node_count())
        solver.close()

        # Borrowed on a worker thread (a run thread, for example): only that thread may use it.
        with ThreadPoolExecutor(max_workers=1) as worker:
            there = worker.submit(Solver.from_handle, host.address).result()
            self.assertEqual(worker.submit(lambda: len(there.nodes)).result(), host.node_count())
            with self.assertRaises(LifecycleError):
                len(there.nodes)
            with self.assertRaises(LifecycleError):
                there.close()
            worker.submit(there.close).result()

    def test_one_python_owner_per_engine(self):
        host = _Host(self)
        first = self.borrow(host)
        with self.assertRaises(LifecycleError):
            Solver.from_handle(host.address)
        first.close()
        second = self.borrow(host)
        self.assertEqual(len(second.nodes), host.node_count())

        owned = Solver(SITE_DRAINAGE_INP, os.path.join(artifact_dir(self), "owned.rpt"),
                       os.path.join(artifact_dir(self), "owned.out"))
        owned.open()
        self.addCleanup(owned.destroy)
        with self.assertRaises(LifecycleError):
            Solver.from_handle(owned.handle)

    def test_garbage_collection_leaves_the_host_engine(self):
        host = _Host(self)
        solver = Solver.from_handle(host.address)
        del solver
        gc.collect()
        self.assertEqual(host.state(), EngineState.OPENED)
        host.run(steps=2)

    def test_bad_addresses_are_refused(self):
        with self.assertRaises(BadHandleError):
            Solver.from_handle(0)
        with self.assertRaises(TypeError):
            Solver.from_handle("0x1")

    def test_owns_true_adopts_the_engine(self):
        address = _create()
        folder = artifact_dir(self)
        self.assertEqual(_open(address, os.fsencode(SITE_DRAINAGE_INP),
                               os.fsencode(os.path.join(folder, "adopted.rpt")),
                               os.fsencode(os.path.join(folder, "adopted.out")), None), 0)
        solver = Solver.from_handle(address, owns=True)
        self.addCleanup(solver.destroy)
        solver.initialize()
        solver.start()
        self.assertGreater(solver.step(), timedelta(0))
        solver.end()
        solver.report()
        solver.close()
        solver.destroy()
        self.assertGreater(os.path.getsize(os.path.join(folder, "adopted.rpt")), 0)


if __name__ == "__main__":
    unittest.main()
