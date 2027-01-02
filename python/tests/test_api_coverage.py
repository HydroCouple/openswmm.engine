"""C API ↔ Cython binding coverage drift test.

Per :file:`docs/C_API_BINDINGS_MCP_IMPROVEMENT_PLAN.md` §Phase 6.1 — assert
that every ``SWMM_ENGINE_API`` symbol declared in
``include/openswmm/engine/*.h`` is actually **used** (called, or passed as a
function pointer) from the Cython ``.pyx`` sources under
``python/openswmm/engine/``.

Coverage semantics (tightened 2026-07-06)
-----------------------------------------
A symbol counts as *bound* only when it appears in a ``.pyx`` **outside** of a
``cdef extern`` declaration block and outside of comments — i.e. there is a
real call site or function-pointer reference in the Python-facing layer.

This is deliberately stricter than "referenced anywhere in ``.pxd`` / ``.pyx``":
a symbol declared ``cdef extern`` in a ``.pxd`` (or in a ``.pyx`` extern block)
but never actually invoked is **not** reachable from Python, and the older
reference-anywhere rule would silently pass it. (This is exactly how
``swmm_get_current_time`` slipped through — declared in ``_common.pxd`` but
never called; the capability is served by ``Solver.current_datetime``.)

The test does **not** import the compiled extension — it is a pure-text
analysis that runs even in environments where the C extension has not
been built (CI source-only jobs, IDE linting, etc.).

If you intentionally add a new C symbol that does not need a Python
binding (e.g. an experimental / internal helper, or a facility superseded
by a Python idiom), add its name to ``KNOWN_UNBOUND`` below with a one-line
justification.  The set's only job is to prevent **accidental** binding gaps
— every entry here is a conscious choice, not a TODO.
"""

from __future__ import annotations

import re
import unittest
from unittest import mock
from pathlib import Path


# ---------------------------------------------------------------------------
# Repository layout
# ---------------------------------------------------------------------------
# This file lives at ``python/tests/test_api_coverage.py``.  The C headers
# live at ``include/openswmm/engine/*.h`` two directories up; the Cython
# sources at ``python/openswmm/engine/*.{pxd,pyx}``.

_TESTS_DIR = Path(__file__).resolve().parent
_PYTHON_DIR = _TESTS_DIR.parent
_REPO_ROOT = _PYTHON_DIR.parent

_HEADER_GLOB = _REPO_ROOT / "include" / "openswmm" / "engine"
_CYTHON_DIR = _PYTHON_DIR / "openswmm" / "engine"


# ---------------------------------------------------------------------------
# Allowlist of symbols intentionally not *used* by Cython.
#
# Each entry is justified.  When binding any of these, just remove the line —
# the test will then enforce that the binding stays in place.  When adding
# brand-new C symbols that should be bound, the test will fail until you
# either add the binding or extend this allowlist (with justification).
#
# Keep this in sync with the ``intentional`` rows in
# ``plans/parity/overrides.tsv``.
# ---------------------------------------------------------------------------
import importlib.util
_spec = importlib.util.spec_from_file_location(
    "_api_drift_audit", _PYTHON_DIR / "scripts/api_drift_audit.py")
_audit = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_audit)
KNOWN_UNBOUND = _audit.KNOWN_UNBOUND
collect_c_functions = _audit.collect_c_functions
collect_pyx_tokens = _audit.collect_pyx_tokens
collect_pxd_functions = _audit.collect_pxd_functions
executable_cython = _audit.executable_cython


# Regex to extract C API symbol names from header declarations.  A declaration
# begins with the ``SWMM_ENGINE_API`` export macro and may span multiple lines
# up to the terminating ``;``.  Matching the ``swmm_xxx(`` token on the joined
# declaration correctly captures pointer-returning functions such as
# ``SWMM_ENGINE_API const char* swmm_error_message(int code);`` that a
# return-type-anchored pattern would miss.
_EXPORT_PREFIX = "SWMM_ENGINE_API"
_C_FUNC_TOKEN = re.compile(r"\b(swmm_[a-z0-9_]+)\s*\(")

# Any ``swmm_*`` identifier.
_SWMM_TOKEN = re.compile(r"\b(swmm_[a-z0-9_]+)\b")

# Start of a ``cdef extern`` declaration block (its body declares — does not
# call — C symbols, so it must be excluded from the "used" scan).
_CDEF_EXTERN = re.compile(r"cdef\s+extern\b")


def _collect_c_symbols() -> set[str]:
    return set(collect_c_functions())


def _collect_pyx_uses() -> set[str]:
    return collect_pyx_tokens()


def _collect_pxd_decls() -> set[str]:
    return collect_pxd_functions()


def test_collector_distinguishes_declarations_comments_and_helpers():
    source = '\n'.join([
        '"""swmm_doc_only()"""',
        '# swmm_comment_only()',
        'cdef extern from "swmm_header.h":',
        '    int swmm_decl_only(int x)',
        '',
        'cdef inline int helper():',
        '    return swmm_real_call(1)',
        'callback = swmm_function_pointer',
        'text = "swmm_string_only()"',
    ])
    uses = set(_SWMM_TOKEN.findall(executable_cython(source)))
    assert uses == {"swmm_real_call", "swmm_function_pointer"}
    decls = set(_SWMM_TOKEN.findall(executable_cython(source, declarations=True)))
    assert decls == {"swmm_decl_only"}


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------


class TestApiCoverage(unittest.TestCase):
    """Drift guards for the C API ↔ Cython binding surface."""

    def test_detailed_coverage_report_accounts_for_every_public_function(self):
        import contextlib
        import io
        import json
        from unittest.mock import patch
        output = io.StringIO()
        with patch('sys.argv', ['api_drift_audit.py', '--json', '--coverage']), contextlib.redirect_stdout(output):
            self.assertEqual(_audit.main(), 0)
        report = json.loads(output.getvalue())
        bindings = report['function_bindings']
        self.assertEqual(set(bindings), set(collect_c_functions()))
        for name, binding in bindings.items():
            self.assertIn(binding['status'], {'bound', 'intentional'})
            if binding['status'] == 'bound':
                self.assertTrue(binding['python_members'], name)
        self.assertEqual(sum(row['functions'] for row in report['header_coverage'].values()), len(bindings))

    def test_callgraph_tracks_helpers_and_member_scopes(self):
        from unittest.mock import patch
        from tests._paths import artifact_dir

        sources = Path(artifact_dir(self))
        (sources / "_wrapper.pyx").write_text(
            '\n'.join([
                '"""class Fake: swmm_doc_only()"""',
                'cdef extern from "header.h":',
                '    int swmm_decl_only(int x)',
                '',
                'cdef class Probe:',
                '    def read(self):',
                '        # swmm_comment_only()',
                '        text = "swmm_string_only()"',
                '        callback = swmm_function_pointer',
                '        return swmm_real_call(1)',
            ]), encoding="utf-8",
        )
        (sources / "_helper.pxd").write_text(
            'cdef inline int helper():\n    return swmm_helper_call(1)\n',
            encoding="utf-8",
        )
        with patch.object(_audit, "ENGINE", sources):
            graph = _audit.pyx_callgraph()
        self.assertEqual(graph, {
            "swmm_real_call": {("_wrapper", "Probe", "read")},
            "swmm_function_pointer": {("_wrapper", "Probe", "read")},
            "swmm_helper_call": {("_helper", "", "helper")},
        })

    def test_extraction_finds_a_large_surface(self):
        """Sanity: if either side returns near-zero symbols the regexes
        have broken and the rest of this file is silently meaningless."""
        c_symbols = _collect_c_symbols()
        pyx_uses = _collect_pyx_uses()
        # Soft floors — the project has hundreds of API symbols.  These
        # numbers are well below current counts (~823 C / ~819 used at time
        # of writing) so a routine refactor won't trip them, but a broken
        # regex extracting 0 or 5 symbols will.
        self.assertGreater(len(c_symbols), 400, (
            f"Only {len(c_symbols)} C API symbols extracted — regex broken?"))
        self.assertGreater(len(pyx_uses), 400, (
            f"Only {len(pyx_uses)} Cython uses extracted — regex broken?"))

    def test_every_c_symbol_is_used_or_allowlisted(self):
        """The headline drift assertion.

        Every ``SWMM_ENGINE_API`` symbol must either have a real use site in
        a ``.pyx`` (call or function-pointer reference) or be explicitly
        listed in ``KNOWN_UNBOUND`` with a justification.

        A ``cdef extern`` declaration alone does **not** count — the symbol
        must actually be invoked.
        """
        c_symbols = _collect_c_symbols()
        pyx_uses = _collect_pyx_uses()
        unbound = c_symbols - pyx_uses - KNOWN_UNBOUND
        if unbound:
            joined = "\n  - " + "\n  - ".join(sorted(unbound))
            self.fail(
                f"{len(unbound)} C API symbol(s) are declared but never "
                f"called from any `.pyx` and are not in the allowlist:{joined}"
                "\n\nEither add a call site in the appropriate `.pyx` wrapper "
                "(a `cdef extern` declaration in `_common.pxd` is not enough "
                "on its own), or extend `KNOWN_UNBOUND` in "
                "test_api_coverage.py with a one-line justification.")

    def test_allowlist_does_not_contain_phantoms(self):
        """If an allowlisted symbol no longer exists in the headers (e.g.
        it was renamed or removed), the test should flag it so the
        allowlist stays clean."""
        c_symbols = _collect_c_symbols()
        phantoms = KNOWN_UNBOUND - c_symbols
        if phantoms:
            joined = "\n  - " + "\n  - ".join(sorted(phantoms))
            self.fail(
                f"{len(phantoms)} allowlisted symbol(s) do not exist in "
                f"any header — please remove them from "
                f"``KNOWN_UNBOUND``:{joined}")

    def test_allowlist_does_not_shadow_used_symbols(self):
        """If a symbol on the allowlist actually IS used, the allowlist
        entry is misleading — flag it so the entry is removed.

        This catches the case where someone binds a symbol but forgets to
        remove its allowlist entry."""
        pyx_uses = _collect_pyx_uses()
        shadowed = KNOWN_UNBOUND & pyx_uses
        if shadowed:
            joined = "\n  - " + "\n  - ".join(sorted(shadowed))
            self.fail(
                f"{len(shadowed)} symbol(s) on the allowlist are actually "
                f"used — please remove them from ``KNOWN_UNBOUND``:"
                f"{joined}")


# ---------------------------------------------------------------------------
# A diagnostic that's useful to inspect manually:
#
#   python -m unittest tests.test_api_coverage.TestPrintSummary -v
#
# ...prints how many symbols on each side and how many are used.  Not a
# regression assertion; just a friendly diagnostic.  It also surfaces any
# ``.pxd``-declared-but-never-called symbols, which are the class of latent
# gap the tightened rule now catches.
# ---------------------------------------------------------------------------


class TestPrintSummary(unittest.TestCase):
    def test_print_summary(self):
        """Diagnostic dump (always passes)."""
        c_symbols = _collect_c_symbols()
        pyx_uses = _collect_pyx_uses()
        pxd_decls = _collect_pxd_decls()
        used = c_symbols & pyx_uses
        unbound = c_symbols - pyx_uses
        unjustified = unbound - KNOWN_UNBOUND
        declared_not_called = (c_symbols & pxd_decls) - pyx_uses
        print()
        print(f"  C API symbols (SWMM_ENGINE_API): {len(c_symbols):>4}")
        print(f"  Cython .pyx uses:                {len(pyx_uses):>4}")
        print(f"  Used (intersection):             {len(used):>4}")
        print(f"  Unbound total:                   {len(unbound):>4}")
        print(f"    of which allowlisted:          {len(KNOWN_UNBOUND):>4}")
        print(f"    of which unjustified:          {len(unjustified):>4}")
        print(f"  Declared in .pxd but not called: {len(declared_not_called):>4}")


# ---------------------------------------------------------------------------
# Public surface: every member declared in a .pyi stub is implemented in the
# matching .pyx/.py class (directly or through a base class). Other bindings
# (the WebAssembly package) mirror the API from the stubs, so a stub member
# with no implementation would be copied as a phantom.
# ---------------------------------------------------------------------------
_surface_spec = importlib.util.spec_from_file_location(
    "_python_surface", _PYTHON_DIR / "scripts/python_surface.py")
_surface = importlib.util.module_from_spec(_surface_spec)
_surface_spec.loader.exec_module(_surface)


class TestPublicSurface(unittest.TestCase):
    def test_every_stub_member_is_implemented(self):
        missing = _surface.check()
        self.assertEqual(missing, [], "stub members without an implementation:\n  - "
                         + "\n  - ".join(missing))

    def test_surface_covers_the_main_classes(self):
        surface = _surface.collect()
        self.assertIn("Solver", surface["_solver"]["classes"])
        self.assertIn("step", surface["_solver"]["classes"]["Solver"]["members"])
        self.assertIn("__len__", surface["_nodes"]["classes"]["Nodes"]["members"])


# ---------------------------------------------------------------------------
# Engine input features vs C API: every section/option key the parsers accept
# is reachable through some C function, or its absence is justified in
# scripts/engine_feature_gaps_allow.json. Text only.
# ---------------------------------------------------------------------------
_gaps_spec = importlib.util.spec_from_file_location(
    "_engine_feature_gaps", _PYTHON_DIR / "scripts/engine_feature_gaps.py")
_gaps = importlib.util.module_from_spec(_gaps_spec)
_gaps_spec.loader.exec_module(_gaps)


class TestEngineFeatureGaps(unittest.TestCase):
    def test_every_gap_is_justified(self):
        problems = _gaps.check()
        self.assertEqual(problems, [], "\n  - ".join(["engine feature gaps:"] + problems))

    def test_gate_reports_unlisted_and_stale_entries(self):
        allow = _gaps.load_allow()
        dropped = sorted(allow)[0]
        trimmed = {k: v for k, v in allow.items() if k != dropped}
        trimmed["G1:NO_SUCH_SECTION"] = "stale on purpose"
        original = _gaps.load_allow
        _gaps.load_allow = lambda: trimmed
        try:
            problems = _gaps.check()
        finally:
            _gaps.load_allow = original
        self.assertIn(f"unjustified gap: {dropped}", problems)
        self.assertIn("stale allow-list entry: G1:NO_SUCH_SECTION", problems)

    def test_stored_legacy_option_uses_existing_extension_api(self):
        option = _gaps.option_keys()["OPTIONS"]["SLOPE_WEIGHTING"]
        self.assertIn("ext_options", option["fields"])
        self.assertTrue(option["reachable"])
        self.assertEqual(option["via"], "swmm_options_get/set_ext")

    def test_extension_storage_does_not_hide_an_unexposed_field(self):
        parser = _gaps.SRC / "input" / "handlers" / "OptionsHandler.cpp"
        fixture = '''
            if (key == "STORED_COMPAT") {
                opt.ext_options[key] = val;
            } else if (key == "NEW_UNEXPOSED_FIELD") {
                opt.audit_only_unexposed_field = 1;
            }
        '''
        original = _gaps._text
        with mock.patch.object(_gaps, "_text", side_effect=lambda path:
                               fixture if path == parser else original(path)):
            keys = _gaps.option_keys()["OPTIONS"]
        self.assertTrue(keys["STORED_COMPAT"]["reachable"])
        self.assertFalse(keys["NEW_UNEXPOSED_FIELD"]["reachable"])

    def test_extension_storage_requires_both_api_paths(self):
        original = _gaps._function_body
        for missing in ("swmm_options_get_ext", "swmm_options_set_ext"):
            with self.subTest(missing=missing):
                with mock.patch.object(_gaps, "_function_body", side_effect=lambda text, name:
                                       "" if name == missing else original(text, name)):
                    option = _gaps.option_keys()["OPTIONS"]["SLOPE_WEIGHTING"]
                self.assertFalse(option["reachable"])

    def test_every_parsed_section_is_mapped(self):
        unmapped = [r["section"] for r in _gaps.analyse()["sections"] if r["class"] == "UNMAPPED"]
        self.assertEqual(unmapped, [])


class TestOptionKeyList(unittest.TestCase):
    """``kStandardOptionKeys`` (enumerated by ``swmm_options_key_at``) lists the first key of
    every ``swmm_options_get`` branch, in branch order, so option iteration never drifts."""

    def test_key_list_matches_getter_branches(self):
        src = (_REPO_ROOT / "src" / "engine" / "core" / "openswmm_model_impl.cpp").read_text(
            encoding="utf-8")
        body = src[src.index("SWMM_ENGINE_API int swmm_options_get(SWMM_Engine engine"):
                   src.index("SWMM_ENGINE_API int swmm_options_set(SWMM_Engine engine")]
        branches = [re.findall(r'"([A-Z0-9_]+)"', cond)[0] for cond in re.findall(
            r'if\s*\(\s*(k\s*==\s*"[A-Z0-9_]+"(?:\s*\|\|\s*k\s*==\s*"[A-Z0-9_]+")*)', body)]
        start = src.index("kStandardOptionKeys[] = {")
        listed = re.findall(r'"([A-Z0-9_]+)"', src[start:src.index("};", start)])
        # One branch answers for every [REPORT] SERIES family.
        header = (_REPO_ROOT / "src" / "engine" / "core" / "ResultSeries.hpp").read_text(
            encoding="utf-8")
        start = header.index("kSeriesFamilies[] = {")
        families = re.findall(r'"([A-Z]+)"', header[start:header.index("};", start)])
        self.assertEqual([k for k in listed if k.startswith("RPT_SERIES_")],
                         ["RPT_SERIES_" + family for family in families])
        listed = [k for k in listed if not k.startswith("RPT_SERIES_")]
        self.assertGreater(len(branches), 90)
        self.assertEqual(listed, branches)


def _fixed_text_buffers() -> dict[str, int]:
    """``{"<module>.pyx::<function>::<buffer>": line}`` for every ``cdef char x[N]``."""
    found: dict[str, int] = {}
    for pyx in sorted((_PYTHON_DIR / "openswmm" / "engine").glob("*.pyx")):
        lines = pyx.read_text(encoding="utf-8").split("\n")
        for i, line in enumerate(lines):
            m = re.match(r"(\s*)cdef char (\w+)\[\w+\]", line)
            if not m:
                continue
            function = "?"
            for prev in reversed(lines[:i]):
                d = re.match(r"(\s*)(?:cpdef|cdef|def)\s+(?:[\w*]+\s+)*(\w+)\s*\(", prev)
                if d and len(d.group(1)) < len(m.group(1)):
                    function = d.group(2)
                    break
            found[f"{pyx.name}::{function}::{m.group(2)}"] = i + 1
    return found


class TestFixedBuffers(unittest.TestCase):
    """Native text getters silently truncate; bindings read them through growing buffers
    (``_read_engine_*`` or ``_TextBufs`` in ``_common.pxd``). A fixed ``char[N]`` is allowed
    only where ``scripts/fixed_buffer_allow.json`` gives the reason it cannot lose data."""

    def test_every_fixed_buffer_is_justified(self):
        import json

        allow = json.loads((_PYTHON_DIR / "scripts" / "fixed_buffer_allow.json").read_text(
            encoding="utf-8"))
        found = _fixed_text_buffers()
        unjustified = sorted(f"{k} (line {v})" for k, v in found.items() if k not in allow)
        stale = sorted(k for k in allow if k not in found)
        self.assertEqual(unjustified, [], "fixed text buffers: use a growing reader")
        self.assertEqual(stale, [], "allow-list entries with no matching buffer")
