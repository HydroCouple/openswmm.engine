"""Build the external-engine wheel of openswmm and give it a local version.

The wheel is for an application that embeds Python and already loads the
engine (SWMMVis). Its extensions use the engine image the host loaded, and it
ships no engine and no legacy library (``OPENSWMM_EXTERNAL_ENGINE``, see
``python/CMakeLists.txt``). No repair tool runs: delocate, auditwheel and
delvewheel copy the engine into the wheel under a new name, and the host would
then hold two engines.

The version gets the local label ``abi.<API headers hash>.<build hash>`` (12
hex digits each) from the engine's ABI tag, for example
``6.0.0a4+abi.2fa95757e40e.6f8f4e25fadd``. Requirements on ``openswmm`` accept
it, and a constraints file can pin this exact build.

Usage::

    OPENSWMM_ENGINE_INSTALL_PREFIX=<engine install> \\
        python python/scripts/build_external_engine_wheel.py <output folder>

Run it with the interpreter the wheel is for, with the build requirements
installed in it (the build uses ``--no-build-isolation``). ``CMAKE_ARGS``
passes extra CMake settings as usual. The CMake build folder is
``python/build/<wheel tag>-external-engine``, apart from the regular build's.
"""
from __future__ import annotations

import argparse
import base64
import csv
import hashlib
import io
import re
import subprocess
import sys
import time
import zipfile
from pathlib import Path

PYTHON_DIR = Path(__file__).resolve().parents[1]
MARKER = "openswmm/_external_engine.py"


def build(out: Path) -> Path:
    """Build the unstamped wheel into out and return it."""
    started = time.time()
    subprocess.run([sys.executable, "-m", "pip", "wheel", str(PYTHON_DIR), "--no-build-isolation",
                    "--no-deps", "-w", str(out), "-v",
                    "-C", "cmake.define.OPENSWMM_EXTERNAL_ENGINE=ON",
                    "-C", "build-dir=build/{wheel_tag}-external-engine"], check=True)
    built = [w for w in out.glob("openswmm-*.whl")
             if "+" not in w.name and w.stat().st_mtime >= started - 1]
    if len(built) != 1:
        raise SystemExit(f"expected one new wheel in {out}, found {built}")
    return built[0]


def local_label(abi_tag: str) -> str:
    headers, build_hash = abi_tag.split(":")[1:3]
    return f"abi.{headers[:12]}.{build_hash[:12]}"


def stamp(wheel: Path) -> Path:
    """Write a copy of wheel whose version carries the ABI label; return it."""
    with zipfile.ZipFile(wheel) as source:
        if MARKER not in source.namelist():
            raise SystemExit(f"{wheel.name} is not an external-engine build: no {MARKER}")
        # The marker is written by file(CONFIGURE), which on Windows ends its lines with CRLF.
        tag = re.search(r'^ENGINE_ABI_TAG = "([^"]+)"\r?$', source.read(MARKER).decode(), re.M).group(1)
        dist_info = next(n.split("/")[0] for n in source.namelist()
                         if n.split("/")[0].endswith(".dist-info"))
        name, version = dist_info[: -len(".dist-info")].split("-", 1)
        stamped = f"{version}+{local_label(tag)}"
        new_info = f"{name}-{stamped}.dist-info"
        entries = []
        for info in source.infolist():
            if info.filename == f"{dist_info}/RECORD":
                continue
            data = source.read(info)
            if info.filename == f"{dist_info}/METADATA":
                data, count = re.subn(rb"^Version: .*$", f"Version: {stamped}".encode(), data,
                                      count=1, flags=re.M)
                assert count == 1, "METADATA has no Version"
            path = info.filename
            if path.startswith(dist_info + "/"):
                path = new_info + path[len(dist_info):]
            entries.append((path, info, data))

    record = io.StringIO()
    writer = csv.writer(record, lineterminator="\n")
    for path, _, data in entries:
        digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
        writer.writerow([path, f"sha256={digest}", len(data)])
    writer.writerow([f"{new_info}/RECORD", "", ""])

    target = wheel.with_name(wheel.name.replace(f"{name}-{version}-", f"{name}-{stamped}-", 1))
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as out:
        for path, info, data in entries:
            item = zipfile.ZipInfo(path, info.date_time)
            item.external_attr = info.external_attr
            item.compress_type = zipfile.ZIP_DEFLATED
            out.writestr(item, data)
        out.writestr(f"{new_info}/RECORD", record.getvalue())
    return target


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("output", type=Path, help="folder for the wheel")
    output = parser.parse_args().output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    unstamped = build(output)
    stamped = stamp(unstamped)
    unstamped.unlink()
    print(stamped)


if __name__ == "__main__":
    main()
