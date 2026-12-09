"""
openswmm.legacy
===============

Legacy EPA SWMM 5.x Python bindings (Cython).

Subpackages
-----------
engine
    Solver lifecycle, simulation stepping, object get/set values.
output
    Binary ``.out`` result file reader.
"""

# An external-engine build (it has openswmm/_external_engine.py) runs inside a host application
# with the host's engine and ships no legacy packages. openswmm.output and openswmm.solver import
# this package first, so one check covers all three.
try:
    from openswmm import _external_engine
except ImportError:  # a self-contained build
    _external_engine = None
if _external_engine is not None:
    raise ImportError(
        "openswmm.legacy, openswmm.output and openswmm.solver are not part of this openswmm "
        "build: it runs inside a host application, with the host's engine, and ships no legacy "
        "packages. Read results with openswmm.engine.Results and run models with "
        "openswmm.engine.Solver."
    )
