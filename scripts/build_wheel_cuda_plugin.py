#!/usr/bin/env python3
"""Build the CUDA surface-solver plugin that the Linux x86_64 and Windows wheels carry.

A wheel build has one GPU backend, and the engine refuses a plugin whose
compiler, flags or engine headers differ from its own (cmake/GpuContract.cmake).
So the plugin is built from a second configure of the same ``python/`` project
the wheels are built from, in the same container or on the same runner, and only
the plugin target is compiled. The wheel builds then install the staged files
beside the engine: they read the directory from OPENSWMM_GPU_EXTRA_PLUGIN_DIR
(python/CMakeLists.txt).

Compiling CUDA needs the compiler, not a GPU. ``--cuda-version`` installs it from
NVIDIA's redistributable archives, each checked against the SHA-256 of NVIDIA's
release manifest; without it the CUDA Toolkit must already be installed::

    python scripts/build_wheel_cuda_plugin.py --cuda-version 13.5.1 --stage /opt/openswmm-cuda-plugin

The interpreter that runs this needs Cython and NumPy (the ``python/`` project
configures with them), and ``cmake`` and ``ninja`` must be on PATH. On Windows
the newest Visual Studio's x64 compiler is used, as the wheel builds use it.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
REDIST = "https://developer.download.nvidia.com/compute/cuda/redist"
#: The compiler, the headers and code generators it runs, the runtime link
#: libraries and the CCCL headers Kokkos includes.
COMPONENTS = ("cuda_nvcc", "cuda_crt", "libnvvm", "libnvptxcompiler", "cuda_cudart", "cccl")
WINDOWS = sys.platform == "win32"


def run(command: list[str], env: dict[str, str] | None = None) -> None:
    print(">>> " + " ".join(str(c) for c in command), flush=True)
    subprocess.run(command, check=True, env=env)


def fetch(url: str) -> bytes:
    for attempt in (1, 2, 3):
        try:
            with urllib.request.urlopen(url, timeout=300) as response:
                return response.read()
        except OSError as error:
            if attempt == 3:
                raise
            print(f"attempt {attempt} of 3 failed: {url}: {error}", file=sys.stderr, flush=True)
            time.sleep(20)
    raise AssertionError("unreachable")


def default_cuda_root(version: str) -> Path:
    series = ".".join(version.split(".")[:2])
    if WINDOWS:
        # Where the Kokkos port looks: vcpkg clears CUDA_PATH from its builds on Windows.
        return Path(rf"C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v{series}")
    return Path(f"/usr/local/cuda-{series}")


def unpack(archive: Path, root: Path) -> None:
    """Unpack *archive* into *root* without the one folder every member sits in."""

    def inner(name: str) -> str | None:
        rest = name.replace("\\", "/").split("/", 1)
        if len(rest) < 2 or not rest[1]:
            return None
        if ".." in rest[1].split("/") or rest[1].startswith("/"):
            raise SystemExit(f"{archive.name}: unsafe member {name}")
        return rest[1]

    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as source:
            for info in source.infolist():
                name = inner(info.filename)
                if name is None or info.is_dir():
                    continue
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                with source.open(info) as data, open(target, "wb") as out:
                    shutil.copyfileobj(data, out)
    else:
        with tarfile.open(archive) as source:
            members = []
            for member in source.getmembers():
                name = inner(member.name)
                if name is None:
                    continue
                member.name = name
                if member.islnk():  # a hard link names its target by the full member path
                    member.linkname = inner(member.linkname) or member.linkname
                members.append(member)
            source.extractall(root, members=members, filter="tar")


def install_compiler(version: str, root: Path, downloads: Path) -> None:
    nvcc = root / "bin" / ("nvcc.exe" if WINDOWS else "nvcc")
    if nvcc.exists():
        print(f"CUDA compiler already at {root}")
        return
    if platform.machine().lower() not in ("x86_64", "amd64"):
        raise SystemExit(f"no CUDA archives are used for {platform.machine()}")
    key = "windows-x86_64" if WINDOWS else "linux-x86_64"
    manifest = json.loads(fetch(f"{REDIST}/redistrib_{version}.json"))
    downloads.mkdir(parents=True, exist_ok=True)
    root.mkdir(parents=True, exist_ok=True)
    for component in COMPONENTS:
        entry = manifest.get(component, {}).get(key)
        if not entry:
            raise SystemExit(f"CUDA {version} has no {key} archive for {component}")
        archive = downloads / Path(entry["relative_path"]).name
        data = fetch(f"{REDIST}/{entry['relative_path']}")
        if hashlib.sha256(data).hexdigest() != entry["sha256"]:
            raise SystemExit(f"{archive.name}: SHA-256 differs from NVIDIA's release manifest")
        archive.write_bytes(data)
        print(f"{component} {manifest[component]['version']}: {len(data) / 1e6:.1f} MB", flush=True)
        unpack(archive, root)
        archive.unlink()
    if not WINDOWS and not (root / "lib64").exists():
        (root / "lib64").symlink_to("lib")  # nvcc links from lib64; the archives hold lib
    if not nvcc.exists():
        raise SystemExit(f"the archives left no {nvcc}")


def msvc_environment(env: dict[str, str]) -> dict[str, str]:
    """*env* as a Visual Studio x64 developer prompt has it: Ninja and nvcc need cl on PATH."""
    if not WINDOWS or shutil.which("cl"):
        return env
    program_files = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(program_files) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    studio = subprocess.run(
        [str(vswhere), "-latest", "-products", "*", "-property", "installationPath",
         "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64"],
        check=True, capture_output=True, text=True,
    ).stdout.strip()
    vcvars = Path(studio) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.is_file():
        raise SystemExit(f"no Visual Studio C++ tools found (looked for {vcvars})")
    listing = subprocess.run(
        f'call "{vcvars}" >nul && set', shell=True, check=True, capture_output=True, text=True, env=env,
    ).stdout
    # Names in upper case, as a copy of os.environ has them on Windows (PATH, not Path).
    loaded = {
        name.upper(): value
        for name, value in (line.split("=", 1) for line in listing.splitlines() if "=" in line)
        if name  # cmd lists per-drive directories as "=C:=..."
    }
    # vcvars64 points VCPKG_ROOT at the vcpkg that ships with Visual Studio.
    if "VCPKG_ROOT" in env:
        loaded["VCPKG_ROOT"] = env["VCPKG_ROOT"]
    else:
        loaded.pop("VCPKG_ROOT", None)
    return loaded


def build(backend: str, stage: Path, build_dir: Path, cuda_root: Path | None) -> None:
    env = msvc_environment(dict(os.environ))
    # This tree builds the plugin; it must not pick up plugins staged for the wheel builds.
    env.pop("OPENSWMM_WHEEL_GPU_PLUGIN_DIR", None)
    if cuda_root is not None:
        env["CUDA_PATH"] = str(cuda_root)
        env["PATH"] = str(cuda_root / "bin") + os.pathsep + env["PATH"]
        run([str(cuda_root / "bin" / ("nvcc.exe" if WINDOWS else "nvcc")), "--version"], env)
    features = "2d;gpu" if backend == "omp" else f"2d;gpu-{backend}"
    target = f"openswmm_gpu_{backend}"
    run(
        [
            "cmake", "-S", str(REPO / "python"), "-B", str(build_dir), "-G", "Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DPython_EXECUTABLE={sys.executable}",
            f"-DVCPKG_MANIFEST_FEATURES={features}",
            f"-DOPENSWMM_GPU_BACKEND={backend}",
            "-DOPENSWMM_GPU_PLUGIN_INSTALL_DESTINATION=.",
        ],
        env,
    )
    run(["cmake", "--build", str(build_dir), "--target", target], env)
    if stage.exists():
        shutil.rmtree(stage)
    # The plugin directory's own install rules: the plugin, and the CUDA runtime
    # library where the plugin links it as a shared library.
    gpu_dir = build_dir / "parent_build" / "src" / "engine" / "2d" / "gpu"
    run(["cmake", "--install", str(gpu_dir), "--config", "Release", "--prefix", str(stage)], env)
    staged = sorted(p.name for p in stage.iterdir()) if stage.is_dir() else []
    print(f"staged in {stage}: {', '.join(staged) or 'nothing'}")
    if not any(target in name for name in staged):
        raise SystemExit(f"{stage} holds no {target} plugin")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--stage", required=True, type=Path, help="directory to stage the plugin in")
    parser.add_argument("--build-dir", type=Path, default=REPO / "build" / "wheel-cuda-plugin")
    parser.add_argument("--cuda-version", help="install this CUDA compiler first, e.g. 13.5.1")
    parser.add_argument("--cuda-root", type=Path, help="CUDA Toolkit folder; default: the usual one")
    parser.add_argument("--backend", default="cuda", help="plugin backend (omp checks this script without CUDA)")
    args = parser.parse_args()

    cuda_root = args.cuda_root
    if args.cuda_version:
        cuda_root = cuda_root or default_cuda_root(args.cuda_version)
        install_compiler(args.cuda_version, cuda_root, args.build_dir / "cuda-archives")
    build(args.backend, args.stage.resolve(), args.build_dir.resolve(), cuda_root)
    return 0


if __name__ == "__main__":
    sys.exit(main())
