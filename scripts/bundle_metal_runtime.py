#!/usr/bin/env python3
"""Make an installed Apple GPU face worker run without the toolchain that built it.

The worker (openswmm_metal_faces) loads the AdaptiveCpp runtime, which loads its backends and JIT
translators at run time, and those load LLVM and zstd from the build machine. This script copies
everything outside the system that the worker and the backends load into OpenSWMMMetal/lib beside
the worker, keeps AdaptiveCpp's hipSYCL/ layout (its backend discovery depends on it), rewrites each
load to @loader_path, removes the build machine's rpaths, copies the Metal device library and signs
every changed binary ad hoc. The installed worker is edited in place; running it again is harmless.

The license texts go to OpenSWMMMetal/licenses/<component>/: each bundled library's own (found in
its directory or up to two above it, as in a Homebrew keg) and the files passed with --licenses
(AdaptiveCpp, metal-cpp and the Kokkos fork, whose texts sit in their source trees). A listed file
that does not exist is reported and skipped.

openswmm.gui/scripts/bundle_metal_worker.py stages a worker from an engine install into the app
with the same layout, so it accepts a worker this script has bundled.

    bundle_metal_runtime.py <installed openswmm_metal_faces> [--licenses "<file>;<file>..."]
    bundle_metal_runtime.py --check <openswmm_metal_faces in a package or install>

--check audits a bundled worker without changing it: every load outside the system is an
@loader_path name that resolves inside the bundle, no binary keeps an rpath, every signature verifies,
the Metal device library is there, and so are the license texts of AdaptiveCpp, metal-cpp, the
Kokkos fork, LLVM and zstd.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

LOAD_COMMANDS = {"LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
                 "LC_LOAD_UPWARD_DYLIB", "LC_LAZY_LOAD_DYLIB"}
# AdaptiveCpp initializes its host backend too, so both backends are staged.
BACKENDS = ("librt-backend-omp.dylib", "librt-backend-metal.dylib")
DEVICE_LIBRARY = "libkernel-sscp-metal-full.bc"


def commands(binary):
    """Return the dylib load names and the LC_RPATH entries of an arm64 Mach-O file."""
    text = subprocess.check_output(["otool", "-arch", "arm64", "-l", str(binary)], text=True)
    loads, rpaths, command = [], [], ""
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("cmd "):
            command = line[4:]
        elif command in LOAD_COMMANDS and line.startswith("name "):
            loads.append(line[5:].rsplit(" (offset ", 1)[0])
        elif command == "LC_RPATH" and line.startswith("path "):
            rpaths.append(line[5:].rsplit(" (offset ", 1)[0])
    return loads, rpaths


def resolve(name, loader, rpaths, worker):
    """Find the file a load name refers to, as dyld would for this loader."""
    def expand(path):
        return Path(path.replace("@loader_path", str(loader.parent))
                    .replace("@executable_path", str(worker.parent)))

    if name.startswith("@rpath/"):
        for path in rpaths:
            candidate = expand(path) / name[len("@rpath/"):]
            if candidate.is_file():
                return candidate
    else:
        path = expand(name)
        if path.is_file():
            return path
    raise RuntimeError(f"{loader}: cannot resolve {name}")


def license_dir(library):
    """Return the nearest directory holding a library's license text, and a component name."""
    for directory in (library.parent, library.parent.parent, library.parent.parent.parent):
        texts = [path for path in directory.iterdir()
                 if path.is_file() and path.name.upper().startswith(("LICENSE", "COPYING", "NOTICE"))]
        if texts:
            # A Homebrew keg is Cellar/<formula>/<version>: name it by the formula.
            name = directory.parent.name if directory.parent.parent.name == "Cellar" else directory.name
            return name, texts
    return None, []


def copy_licenses(sources, explicit, destination):
    found = {}
    for library in sources:
        name, texts = license_dir(library)
        if name:
            found.setdefault(name, set()).update(texts)
    for text in explicit:
        text = Path(text)
        if text.is_file():
            found.setdefault(text.resolve().parent.name, set()).add(text.resolve())
        else:
            print(f"bundle_metal_runtime: no license text at {text}")
    for name, texts in sorted(found.items()):
        (destination / name).mkdir(parents=True, exist_ok=True)
        for text in texts:
            shutil.copyfile(text, destination / name / text.name)
    return sorted(found)


def bundle(worker, licenses=()):
    worker = Path(os.path.abspath(worker))
    worker_loads, worker_paths = commands(worker)
    runtime = next((name for name in worker_loads if name.endswith("/libacpp-rt.dylib")), None)
    if runtime is None:
        raise RuntimeError(f"{worker} does not load libacpp-rt.dylib")
    lib = resolve(runtime, worker, worker_paths, worker).parent.resolve()
    dest = worker.parent / "OpenSWMMMetal" / "lib"
    plugins = Path("hipSYCL")
    pending = [(worker, worker)] + [(lib / plugins / name, dest / plugins / name)
                                    for name in BACKENDS]
    staged = {}
    while pending:
        src, target = pending.pop()
        src = src.resolve(strict=True)
        if target in staged:
            if staged[target] != src:
                raise RuntimeError(f"Conflicting libraries for {target}: {src} and {staged[target]}")
            continue
        staged[target] = src
        # Read the source before a copy can replace it (a second run reads the bundled files).
        loads, rpaths = commands(src)
        if src != target.resolve():
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, target)
            target.chmod(0o755)
        edits = []
        for path in dict.fromkeys(rpaths):
            edits += ["-delete_rpath", path]
        if target != worker:
            edits += ["-id", "@rpath/" + target.name]
        for name in dict.fromkeys(loads):
            if name.startswith(("/usr/lib/", "/System/Library/")):
                continue
            dep = resolve(name, src, rpaths + worker_paths, worker).resolve()
            # Keep AdaptiveCpp's backend / translator layout; other libraries go to the top.
            try:
                relative = dep.parent.relative_to(lib) / dep.name
            except ValueError:
                relative = Path(dep.name)
            install = dest / relative
            pending.append((dep, install))
            edits += ["-change", name, "@loader_path/" + os.path.relpath(install, target.parent)]
        if edits:
            subprocess.run(["install_name_tool", *edits, str(target)], check=True)
        subprocess.run(["codesign", "--force", "--sign", "-", str(target)], check=True)
    bitcode = lib / plugins / "bitcode"
    if not (bitcode / DEVICE_LIBRARY).is_file():
        raise RuntimeError(f"Missing Metal device library in {bitcode}")
    if lib != dest.resolve():
        shutil.copytree(bitcode, dest / plugins / "bitcode", dirs_exist_ok=True)
    components = copy_licenses([src for target, src in staged.items() if target != worker], licenses,
                               worker.parent / "OpenSWMMMetal" / "licenses")
    print(f"Bundled {len(staged) - 1} runtime libraries for {worker}; licenses: {', '.join(components)}")


REQUIRED_LICENSES = ("acpp", "metal-cpp", "kokkos", "llvm", "zstd")


def check(worker):
    worker = Path(os.path.abspath(worker))
    root = worker.parent / "OpenSWMMMetal"
    problems = []
    binaries = [worker, *sorted(root.rglob("*.dylib"))]
    for binary in binaries:
        loads, rpaths = commands(binary)
        problems += [f"{binary}: keeps rpath {path}" for path in rpaths]
        for name in loads:
            if name.startswith(("/usr/lib/", "/System/Library/")):
                continue
            target = binary.parent / name[len("@loader_path/"):]
            if not name.startswith("@loader_path/") or not target.is_file():
                problems.append(f"{binary}: load {name} does not resolve inside the bundle")
        signed = subprocess.run(["codesign", "--verify", "--strict", str(binary)],
                                capture_output=True, text=True)
        if signed.returncode:
            problems.append(f"{binary}: signature: {signed.stderr.strip()}")
    if not (root / "lib" / "hipSYCL" / "bitcode" / DEVICE_LIBRARY).is_file():
        problems.append(f"missing {DEVICE_LIBRARY}")
    licenses = root / "licenses"
    present = [d.name for d in licenses.iterdir() if d.is_dir() and any(d.iterdir())] \
        if licenses.is_dir() else []
    for component in REQUIRED_LICENSES:
        if not any(name == component or name.startswith(component + "@") or
                   name.startswith(component + "-") for name in present):
            problems.append(f"missing the {component} license text")
    for problem in problems:
        print(problem)
    print(f"checked {len(binaries)} binaries, licenses {', '.join(sorted(present))}: "
          f"{'FAIL' if problems else 'PASS'}")
    return 1 if problems else 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("worker", type=Path)
    parser.add_argument("--check", action="store_true", help="audit a bundled worker; change nothing")
    parser.add_argument("--licenses", default="",
                        help="semicolon-separated license files of components linked into the worker")
    args = parser.parse_args()
    if args.check:
        raise SystemExit(check(args.worker))
    bundle(args.worker, [text for text in args.licenses.split(";") if text])
