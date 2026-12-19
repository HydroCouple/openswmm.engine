#!/usr/bin/env python3
"""Audit drift between the OpenSWMM C engine public API and the Cython bindings.

Compares the C functions/enums exported from ``include/openswmm/engine/*.h``
against the ``cdef`` declarations in the Cython ``.pxd`` files and the
``IntEnum`` mirrors in ``_enums.py``.

Three reports are produced:

* **functions** -- ``SWMM_ENGINE_API`` C functions not declared in any ``.pxd``.
* **enums**     -- ``typedef enum SWMM_*`` types with no Python ``IntEnum``.
* **surfaced**  -- declared-in-pxd functions never referenced from a ``.pyx``
                   (a weaker signal -- may be wrapped via helper/bulk paths).

Run from anywhere::

    python python/scripts/api_drift_audit.py            # human summary
    python python/scripts/api_drift_audit.py --json      # machine readable
    python python/scripts/api_drift_audit.py --strict    # exit 1 if any gaps

This is the canonical "A1" tool referenced by the API-update plan; re-run it
after wrapping work to confirm the gap set has shrunk to the intentional set.
"""
from __future__ import annotations

import argparse
import io
import tokenize
import json
import hashlib
import re
import sys
from collections import defaultdict
from pathlib import Path

# repo root = two levels up from this file (python/scripts/ -> python/ -> repo)
REPO = Path(__file__).resolve().parents[2]
HEADERS = REPO / "include" / "openswmm" / "engine"
ENGINE = REPO / "python" / "openswmm" / "engine"

# Internal/impl headers carry no public ABI -- exclude from the audit.
HEADER_EXCLUDE = {
    "openswmm_engine_impl.h",
    "openswmm_engine_internal.h",
    "openswmm_engine_export.h",
    "openswmm_abi_tag.h",
}


def public_api_fingerprint(headers: Path = HEADERS) -> str:
    """Hash the public header inventory exactly as cmake/EngineAbi.cmake does.

    Header contents are intentionally conservative: changes to declarations,
    enums, structures, macros or comments all invalidate the previous identity.
    Generated ABI/export headers and private implementation headers are excluded.
    """
    paths = [path for path in headers.glob("*.h") if path.name not in HEADER_EXCLUDE]
    sdk = headers.parent / "plugin_sdk"
    paths.extend(path for path in sdk.rglob("*") if path.suffix in {".h", ".hpp"})
    inventory = "".join(
        f"{path.relative_to(headers.parents[1]).as_posix()}\n{hashlib.sha256(path.read_bytes()).hexdigest()}\n"
        for path in sorted(paths)
    )
    if not inventory:
        raise ValueError(f"No public engine headers in {headers}")
    return hashlib.sha256(inventory.encode("utf-8")).hexdigest()

# C function: anything tagged SWMM_ENGINE_API, function name is the identifier
# immediately preceding the opening paren (declaration may span lines).
_FUNC_RE = re.compile(
    r"SWMM_ENGINE_API\b[^;{]*?\b(swmm_[A-Za-z0-9_]+)\s*\(",
    re.DOTALL,
)
_ENUM_RE = re.compile(r"typedef\s+enum\s+(SWMM_[A-Za-z0-9_]+)")
# pxd / pyx: any swmm_* token that is being called/declared (followed by paren).
_PXD_FUNC_RE = re.compile(r"\b(swmm_[A-Za-z0-9_]+)\s*\(")
_PY_ENUM_RE = re.compile(r"^class\s+([A-Za-z0-9_]+)\s*\(\s*IntEnum\s*\)", re.M)


def _read(p: Path) -> str:
    return p.read_text(encoding="utf-8", errors="replace")


def collect_c_functions() -> dict[str, str]:
    """Return {function_name: header_basename} for every public C function."""
    funcs: dict[str, str] = {}
    for h in sorted(HEADERS.glob("openswmm_*.h")):
        if h.name in HEADER_EXCLUDE:
            continue
        text = re.sub(r"/\*.*?\*/|//[^\n]*", "", _read(h), flags=re.S)
        for m in _FUNC_RE.finditer(text):
            funcs.setdefault(m.group(1), h.name)
    return funcs


def collect_c_enums() -> dict[str, str]:
    enums: dict[str, str] = {}
    for h in sorted(HEADERS.glob("openswmm_*.h")):
        if h.name in HEADER_EXCLUDE:
            continue
        for m in _ENUM_RE.finditer(_read(h)):
            enums.setdefault(m.group(1), h.name)
    return enums


# These have Python-native replacements rather than missing wrappers, or serve host applications only.
KNOWN_UNBOUND = frozenset({
    "swmm_get_current_time",    # Solver.current_datetime
    "swmm_coupling_set_source", # scalar C convenience; Python uses identical atomic set_sources
    "swmm_coupling_advance_to", # C alias of swmm_engine_advance_to used by Solver.advance_to
    "swmm_lid_get_pavement",    # LIDs.get_pavement reads all seven values via the _ex form
    "swmm_passive_exchange_leg_v1",     # PassiveExchange.leg reads the v2 record (adds stage)
    "swmm_passive_exchange_attempt_v1", # PassiveExchange.attempt reads the v2 record (adds stage)
    # GPU device selection is a process-wide control for host applications (the GUI's device
    # picker). Python chooses the device with OPENSWMM_GPU_DEVICE before the first run.
    "swmm_gpu_set_device",      # Python sets OPENSWMM_GPU_DEVICE
    "swmm_gpu_get_device",      # Python reads OPENSWMM_GPU_DEVICE
    "swmm_gpu_device_count",    # device listing for the GUI's device picker
    "swmm_gpu_device_info",     # device listing for the GUI's device picker
    "swmm_gpu_active_device",   # device listing for the GUI's device picker
    "swmm_get_error_location_at", # input row of an error, for hosts that open it; Solver.errors has the text
})


def executable_cython(text: str, *, declarations: bool = False) -> str:
    """Keep code or extern declarations, excluding comments/string literals.

    Shared .pxd helpers contain executable code and must count as uses.
    Tokenization preserves indentation, including multiline docstrings.
    """
    lines = text.splitlines(keepends=True)
    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        if token.type not in (tokenize.COMMENT, tokenize.STRING):
            continue
        (first, left), (last, right) = token.start, token.end
        for row in range(first - 1, last):
            lo = left if row == first - 1 else 0
            hi = right if row == last - 1 else len(lines[row].rstrip("\r\n"))
            lines[row] = lines[row][:lo] + " " * (hi - lo) + lines[row][hi:]
    out, in_extern, level = [], False, 0
    for line in lines:
        stripped = line.strip()
        indent = len(line) - len(line.lstrip())
        if re.match(r"cdef\s+extern\b", stripped):
            in_extern, level = True, indent
            continue
        if in_extern and stripped and indent <= level:
            in_extern = False
        if in_extern == declarations:
            out.append(line)
    return "".join(out)


_SWMM_TOKEN = re.compile(r"\b(swmm_[a-z0-9_]+)\b")
_CDEF_EXTERN = re.compile(r"cdef\s+extern\b")
_CLASS_RE = re.compile(r"^(?P<i>\s*)(?:cdef\s+)?class\s+(?P<name>\w+)")
_DEF_RE = re.compile(r"^(?P<i>\s*)(?:cdef|cpdef|def)\s+(?:[\w\.\[\], \*]+?\s+)??(?P<name>\w+)\s*\(")


def pyx_callgraph() -> dict[str, set[tuple[str, str, str]]]:
    """Return {c_symbol: {(module, class, method), ...}} from real call sites."""
    c_to_py: dict[str, set[tuple[str, str, str]]] = defaultdict(set)
    for pyx in sorted([*ENGINE.glob("*.pyx"), *ENGINE.glob("*.pxd")]):
        module = pyx.stem
        scopes: list[tuple[int, str, str]] = []   # (indent, kind, name)
        in_extern = False
        extern_indent = 0
        for raw in executable_cython(pyx.read_text(encoding="utf-8")).splitlines():
            code = raw.split("#", 1)[0]
            if not code.strip():
                continue
            indent = len(code) - len(code.lstrip())
            if _CDEF_EXTERN.match(code.strip()):
                in_extern = True
                extern_indent = indent
                continue
            if in_extern:
                if indent <= extern_indent:
                    in_extern = False
                else:
                    continue
            cm = _CLASS_RE.match(code)
            if cm:
                ci = len(cm.group("i"))
                while scopes and scopes[-1][0] >= ci:
                    scopes.pop()
                scopes.append((ci, "class", cm.group("name")))
                continue
            dm = _DEF_RE.match(code)
            if dm:
                di = len(dm.group("i"))
                while scopes and scopes[-1][0] >= di:
                    scopes.pop()
                scopes.append((di, "def", dm.group("name")))
                continue
            calls = _SWMM_TOKEN.findall(code)
            if not calls:
                continue
            # attribute to the innermost def scope; enclosing class = nearest
            # class scope beneath it.
            cur_def = next((s for s in reversed(scopes) if s[1] == "def"), None)
            cur_cls = next((s for s in reversed(scopes) if s[1] == "class"), None)
            method = cur_def[2] if cur_def else "<module>"
            cls = cur_cls[2] if cur_cls else ""
            for sym in calls:
                c_to_py[sym].add((module, cls, method))
    return c_to_py


def collect_pxd_functions() -> set[str]:
    """Declarations in .pxd files and inline .pyx extern blocks."""
    names = set()
    for src in [*ENGINE.glob("*.pxd"), *ENGINE.glob("*.pyx")]:
        names.update(_PXD_FUNC_RE.findall(executable_cython(_read(src), declarations=True)))
    return names


def collect_pyx_tokens() -> set[str]:
    """Executable references, including helper functions in shared .pxd files."""
    names = set()
    for src in [*ENGINE.glob("*.pyx"), *ENGINE.glob("*.pxd")]:
        names.update(re.findall(r"\b(swmm_[A-Za-z0-9_]+)\b", executable_cython(_read(src))))
    return names


def collect_py_enums() -> set[str]:
    text = _read(ENGINE / "_enums.py")
    # normalise to the SWMM_<Name> form for comparison (strip the SWMM_ prefix
    # from the C side, compare on the bare CamelCase tail).
    return set(_PY_ENUM_RE.findall(text))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--json", action="store_true", help="emit JSON")
    ap.add_argument("--out", help="write JSON report to this path instead of stdout")
    ap.add_argument("--strict", action="store_true", help="exit 1 if gaps found")
    ap.add_argument("--coverage", action="store_true", help="include per-header counts and C-to-Python member mapping in --json")
    ap.add_argument("--abi-manifest", type=Path,
                    help="also verify an engine-abi.json against the current public headers; stale ABI metadata fails the audit")
    args = ap.parse_args()

    c_funcs = collect_c_functions()
    pxd = collect_pxd_functions()
    pyx = collect_pyx_tokens()
    c_enums = collect_c_enums()
    py_enums = collect_py_enums()

    missing_decl = {fn: hdr for fn, hdr in c_funcs.items() if fn not in pxd}
    declared_unsurfaced = sorted(
        fn for fn in (set(c_funcs) & pxd) if fn not in pyx
    )
    # enum compare: C "SWMM_ForcingType" -> tail "ForcingType"
    enum_tails = {name: name[len("SWMM_"):] for name in c_enums}
    missing_enums = {
        name: c_enums[name]
        for name, tail in enum_tails.items()
        if tail not in py_enums
    }

    unbound = sorted(set(c_funcs) - pyx - KNOWN_UNBOUND)
    report = {
        "totals": {
            "c_functions": len(c_funcs),
            "pxd_declared": len(pxd),
            "c_enums": len(c_enums),
            "py_enums": len(py_enums),
        },
        "unbound_without_exemption": unbound,
        "intentional_exclusions": sorted(KNOWN_UNBOUND),
        "functions_missing_from_pxd": dict(sorted(missing_decl.items())),
        "declared_but_unsurfaced_in_pyx": declared_unsurfaced,
        "enums_missing_from_python": dict(sorted(missing_enums.items())),
    }
    abi_matches = True
    if args.abi_manifest:
        published = json.loads(args.abi_manifest.read_text(encoding="utf-8"))
        current = public_api_fingerprint()
        abi_matches = published.get("apiHeadersSha256") == current
        report["abi"] = {"manifest": str(args.abi_manifest), "tag": published.get("tag"),
                         "apiHeadersSha256": current, "matches": abi_matches}
    if args.coverage:
        graph = pyx_callgraph()
        report['function_bindings'] = {
            name: {'header': header,
                   'status': 'intentional' if name in KNOWN_UNBOUND else 'bound' if name in pyx else 'missing',
                   'python_members': ['.'.join(part for part in member if part)
                                      for member in sorted(graph.get(name, ()))]}
            for name, header in sorted(c_funcs.items())
        }
        report['header_coverage'] = {
            header: {'functions': sum(h == header for h in c_funcs.values()),
                     'bound': sum(h == header and name in pyx for name, h in c_funcs.items()),
                     'intentional': sum(h == header and name in KNOWN_UNBOUND for name, h in c_funcs.items())}
            for header in sorted(set(c_funcs.values()))
        }

    if args.out:
        lines = []
        by_hdr: dict[str, list[str]] = {}
        for fn, hdr in missing_decl.items():
            by_hdr.setdefault(hdr, []).append(fn)
        lines.append("== per-header missing-from-pxd counts ==")
        for hdr in sorted(by_hdr):
            lines.append(f"{len(by_hdr[hdr]):4d}  {hdr}")
        lines.append("")
        lines.append("== missing functions EXCLUDING 2d + callbacks ==")
        for hdr in sorted(by_hdr):
            if hdr in ("openswmm_2d.h", "openswmm_callbacks.h"):
                continue
            for fn in sorted(by_hdr[hdr]):
                lines.append(f"{hdr}: {fn}")
        lines.append("")
        lines.append(f"== enums missing from python ({len(missing_enums)}) ==")
        for name, hdr in sorted(missing_enums.items()):
            lines.append(f"{name}  ({hdr})")
        lines.append("")
        lines.append("== totals ==")
        lines.append(f"c_functions={len(c_funcs)} pxd={len(pxd)} "
                     f"missing={len(missing_decl)} "
                     f"c_enums={len(c_enums)} py_enums={len(py_enums)}")
        Path(args.out).write_text("\n".join(lines) + "\n", encoding="utf-8")
    elif args.json:
        print(json.dumps(report, indent=2))
    else:
        t = report["totals"]
        print(f"C functions: {t['c_functions']}  |  pxd-declared: {t['pxd_declared']}")
        print(f"C enums: {t['c_enums']}  |  python IntEnums: {t['py_enums']}")
        print()
        print(f"== Functions in headers but MISSING from .pxd ({len(missing_decl)}) ==")
        by_hdr: dict[str, list[str]] = {}
        for fn, hdr in sorted(missing_decl.items()):
            by_hdr.setdefault(hdr, []).append(fn)
        for hdr in sorted(by_hdr):
            print(f"  [{hdr}]")
            for fn in by_hdr[hdr]:
                print(f"      {fn}")
        print()
        print(f"== Enums in headers but MISSING from _enums.py ({len(missing_enums)}) ==")
        for name, hdr in sorted(missing_enums.items()):
            print(f"  {name}   ({hdr})")
        print()
        print(f"== Declared in .pxd but NOT referenced in any .pyx ({len(declared_unsurfaced)}) ==")
        print("   (excludes comments, strings and extern declarations; includes .pxd helpers)")
        for fn in declared_unsurfaced:
            print(f"      {fn}")

    gaps = bool(unbound or missing_enums)
    if not abi_matches or (args.strict and gaps):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
