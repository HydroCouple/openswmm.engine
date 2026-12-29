#!/usr/bin/env python3
"""The platforms the Deployment and Unit Testing workflows run on, as step outputs.

    python3 .github/scripts/ci_platforms.py --full true >> "$GITHUB_OUTPUT"

A pull request uses the platforms marked ``pull_request``: the hosted macOS runners are too few
to give every push all of them. Everything runs for a tag, main, a manual run, and a pull request
that carries the label ``full-ci``; add it before a release (docs/releases/README.md).

Prints ``full`` and one JSON matrix each for the engine archives (``build``), the Python wheels
and their smoke test (``wheels``), and the C++ unit tests (``unit``).
"""
from __future__ import annotations

import argparse
import json

# check_os: the runner that unpacks the HydroCouple component archive and runs it.
BUILD = [
    # Not ubuntu-latest: from 26.04 its GCC targets x86-64-v3, so the archive would not run on
    # a processor without AVX2 and FMA, nor on a Linux with an older glibc.
    {"os": "ubuntu-24.04", "alias": "Linux-x64", "cmake_preset": "Linux",
     "cuda_preset": "Linux-cuda", "shell_ext": ".sh", "vcpkg_triplet": "x64-linux",
     "cmake_osx_arch": "", "check_os": "ubuntu-24.04", "pull_request": True},
    # macos-26: the SDK the Metal toolchain is built and checked with (macos_metal.yml).
    # The component archive is checked on an older macOS than the one that built it.
    {"os": "macos-26", "alias": "macOS-arm64", "cmake_preset": "Darwin", "shell_ext": ".sh",
     "vcpkg_triplet": "arm64-osx", "cmake_osx_arch": "arm64", "check_os": "macos-15"},
    {"os": "macos-15-intel", "alias": "macOS-x64", "cmake_preset": "Darwin", "shell_ext": ".sh",
     "vcpkg_triplet": "x64-osx", "cmake_osx_arch": "x86_64", "check_os": "macos-15-intel"},
    {"os": "windows-latest", "alias": "Windows-x64", "cmake_preset": "Windows",
     "cuda_preset": "Windows-cuda", "shell_ext": ".bat", "vcpkg_triplet": "x64-windows",
     "cmake_osx_arch": "", "check_os": "windows-2025", "pull_request": True},
]

# plugin: the GPU plugin the wheel carries, which the smoke test looks for.
WHEELS = [
    {"os": "ubuntu-24.04", "plugin": "cuda", "pull_request": True},  # Linux x86_64
    {"os": "ubuntu-24.04-arm"},                                      # Linux aarch64 (native, no QEMU)
    {"os": "windows-2025", "plugin": "cuda", "pull_request": True},  # Windows x86_64
    {"os": "macos-15"},                                              # macOS arm64
    {"os": "macos-15-intel"},                                        # macOS x86_64
    # macOS 26+ arm64: the same wheels with the Apple GPU worker, tagged macosx_26_0 (the worker
    # runtime's floor). pip on macOS 26+ prefers them; older Macs keep the macos-15 wheels.
    {"os": "macos-26", "metal": True, "plugin": "omp"},
]

UNIT = [
    {"os": "ubuntu-latest", "alias": "Linux-x64", "cmake_preset": "Linux", "shell_ext": ".sh",
     "vcpkg_triplet": "x64-linux", "cmake_osx_arch": "", "pull_request": True},
    {"os": "macos-latest", "alias": "macOS-arm64", "cmake_preset": "Darwin", "shell_ext": ".sh",
     "vcpkg_triplet": "arm64-osx", "cmake_osx_arch": "arm64", "pull_request": True},
    # About three hours on this runner, the longest job of all.
    {"os": "macos-15-intel", "alias": "macOS-x64", "cmake_preset": "Darwin", "shell_ext": ".sh",
     "vcpkg_triplet": "x64-osx", "cmake_osx_arch": "x86_64"},
    {"os": "windows-latest", "alias": "Windows-x64", "cmake_preset": "Windows",
     "shell_ext": ".bat", "vcpkg_triplet": "x64-windows", "cmake_osx_arch": "",
     "pull_request": True},
]


def choose(platforms: list[dict], full: bool) -> list[dict]:
    """The platforms this run uses, without the marker that chose them."""
    return [{key: value for key, value in p.items() if key != "pull_request"}
            for p in platforms if full or p.get("pull_request")]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--full", choices=["true", "false"], required=True)
    full = parser.parse_args().full == "true"
    print(f"full={str(full).lower()}")
    for name, platforms in (("build", BUILD), ("wheels", WHEELS), ("unit", UNIT)):
        print(f"{name}={json.dumps(choose(platforms, full))}")


if __name__ == "__main__":
    main()
