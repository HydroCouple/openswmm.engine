#!/usr/bin/env python3
"""Check that packaged GPU plugins were built for the engine they sit beside.

The engine loads a GPU plugin only when the plugin's build contract equals its
own: a hash of the compiler, its flags and the engine headers, followed by the
build configuration (cmake/GpuContract.cmake). A plugin from another compiler or
other flags is refused at run time and the model runs on the CPU, with nothing
at build time to say so.

This reads the contract out of the engine library and out of every
``openswmm_gpu_<backend>`` plugin in a directory, wheel, zip or tar archive,
without loading any of them, so it runs where there is no GPU and no driver::

    python scripts/check_gpu_plugin_contract.py dist/openswmm-*.whl --require cuda
    python scripts/check_gpu_plugin_contract.py build/*.zip --require omp --require cuda

Exit status 1 when a required plugin is missing, the engine library is missing,
or a plugin's contract differs from the engine's.
"""
from __future__ import annotations

import argparse
import re
import sys
import tarfile
import zipfile
from pathlib import Path

CONTRACT = re.compile(rb"[0-9a-f]{64}-(?:Release|Debug|RelWithDebInfo|MinSizeRel)")
ENGINE = re.compile(r"^(lib)?openswmm\.engine(-[0-9a-f]{8,})?(\.\d+)*\.(so|dylib|dll)(\.\d+)*$")
PLUGIN = re.compile(r"^(lib)?openswmm_gpu_([a-z0-9]+)\.(so|dylib|dll)$")


def binaries(source: Path):
    """Yield (name, bytes) of the engine libraries and GPU plugins in *source*."""

    def wanted(name: str) -> bool:
        base = name.replace("\\", "/").rsplit("/", 1)[-1]
        return bool(ENGINE.match(base) or PLUGIN.match(base))

    if source.is_dir():
        for path in sorted(source.rglob("*")):
            if path.is_file() and not path.is_symlink() and wanted(path.name):
                yield str(path.relative_to(source)), path.read_bytes()
    elif zipfile.is_zipfile(source):
        with zipfile.ZipFile(source) as archive:
            for info in archive.infolist():
                # A symbolic link is stored as a tiny file holding its target.
                if not info.is_dir() and wanted(info.filename) and (info.external_attr >> 28) != 0xA:
                    yield info.filename, archive.read(info)
    elif tarfile.is_tarfile(source):
        with tarfile.open(source) as archive:
            for member in archive:
                if member.isfile() and wanted(member.name):
                    yield member.name, archive.extractfile(member).read()
    else:
        raise SystemExit(f"{source}: not a directory, zip, wheel or tar archive")


def check(source: Path, required: list[str]) -> list[str]:
    """Problems found in *source*; prints each binary's contract."""
    engines: dict[str, set[bytes]] = {}
    plugins: dict[str, dict[str, set[bytes]]] = {}
    for name, data in binaries(source):
        found = set(CONTRACT.findall(data))
        base = name.replace("\\", "/").rsplit("/", 1)[-1]
        plugin = PLUGIN.match(base)
        if plugin:
            plugins.setdefault(plugin.group(2), {})[name] = found
        else:
            engines[name] = found
        print(f"  {name}: {', '.join(sorted(c.decode() for c in found)) or 'no contract'}")

    problems = [f"no openswmm_gpu_{b} plugin" for b in required if b not in plugins]
    expected = set().union(*engines.values()) if engines else set()
    if not engines:
        problems.append("no engine library")
    elif len(expected) != 1:
        problems.append(f"the engine library holds {len(expected)} contracts, not 1")
    else:
        for backend, files in sorted(plugins.items()):
            for name, found in files.items():
                if found != expected:
                    problems.append(
                        f"{name} was not built for this engine: the engine would refuse it "
                        f"and run on the CPU (openswmm_gpu_{backend})"
                    )
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("sources", nargs="+", type=Path)
    parser.add_argument(
        "--require", action="append", default=[], metavar="BACKEND",
        help="fail when no openswmm_gpu_<BACKEND> plugin is present (repeatable)",
    )
    args = parser.parse_args()
    failed = False
    for source in args.sources:
        print(f"{source}")
        for problem in check(source, args.require):
            failed = True
            print(f"::error::{source.name}: {problem}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
