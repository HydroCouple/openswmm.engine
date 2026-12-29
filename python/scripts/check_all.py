#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""
Every Python API contract check that CI runs, in one command.

Run it before opening a pull request that changes a public header, a
``.pxd``/``.pyx``/``.pyi`` file, ``_enums.py`` or ``catalog_overrides.json``.
The ``contracts`` job of ``.github/workflows/python_contracts.yml`` runs this
same script, so a clean run here means that job passes. Every check runs, also
after one fails, and a summary lists them all.

Text only: no compiled engine is needed, only ``pytest``.

Usage (from anywhere)::

    python python/scripts/check_all.py
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

PYTHON_DIR = Path(__file__).resolve().parents[1]
REPO = PYTHON_DIR.parent

# (name, arguments after the interpreter, working directory)
CHECKS: list[tuple[str, list[str], Path]] = [
    ("Native API reachability",
     ["python/scripts/api_drift_audit.py", "--strict"], REPO),
    ("Generated catalog freshness",
     ["python/scripts/gen_catalog.py", "--check"], REPO),
    ("Engine feature gaps (header documentation against the bindings)",
     ["python/scripts/engine_feature_gaps.py", "--check"], REPO),
    ("The stub surface is implemented",
     ["python/scripts/python_surface.py", "--check"], REPO),
    ("Enums, stubs and Cython contracts",
     ["-m", "pytest", "tests/test_api_coverage.py", "tests/test_enum_drift.py",
      "tests/test_solver_pxd_attrs.py", "tests/test_catalog.py", "-q"], PYTHON_DIR),
]


def main() -> int:
    on_github = os.environ.get("GITHUB_ACTIONS") == "true"
    failed: list[tuple[str, int]] = []
    for name, args, cwd in CHECKS:
        print(f"::group::{name}" if on_github else f"\n=== {name}", flush=True)
        code = subprocess.run([sys.executable, *args], cwd=cwd).returncode
        if on_github:
            print("::endgroup::", flush=True)
        if code:
            failed.append((name, code))
            if on_github:
                print(f"::error title=Python API contracts::{name} failed (exit {code})", flush=True)

    print("\nPython API contracts:")
    for name, _, _ in CHECKS:
        code = dict(failed).get(name)
        print(f"  {'FAIL' if code else 'pass'}  {name}" + (f" (exit {code})" if code else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
