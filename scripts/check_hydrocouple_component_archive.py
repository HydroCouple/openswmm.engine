#!/usr/bin/env python3
"""Check a HydroCouple component archive the way a user's machine will meet it.

Unpacks the archive into a new folder, checks its shape against what SWMMVis's installer
accepts (one flat folder, the manifest at the top, no links), and runs
examples/hydrocouple/split-water from the unpacked files with an empty environment, using a host
program that does not link the engine (tests/components/installed_host). Meant for a machine
that has never built the engine, so that nothing but the archive can supply a library.

    check_hydrocouple_component_archive.py --archive <file.zip> --host <host program> \\
        --composition examples/hydrocouple/split-water/composition.json --output <new folder>
"""
from pathlib import Path
import argparse, json, os, shutil, stat, subprocess, sys, zipfile

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--archive', type=Path, required=True)
parser.add_argument('--host', type=Path, required=True)
parser.add_argument('--composition', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output.resolve()
shutil.rmtree(out, ignore_errors=True)
files = out / 'files'
files.mkdir(parents=True)

with zipfile.ZipFile(args.archive) as package:
    for entry in package.infolist():
        if '/' in entry.filename or '\\' in entry.filename:
            sys.exit(f'{entry.filename}: the archive must be one flat folder')
        if stat.S_ISLNK(entry.external_attr >> 16):
            sys.exit(f'{entry.filename}: the archive must hold no links')
    names = set(package.namelist())
    package.extractall(files)
manifest = json.loads((files / 'hydrocouple-component.json').read_text())
toolchain = json.loads((files / 'engine-abi.json').read_text())['compatibility']['toolchain']
print(f"{args.archive.name}: {manifest['id']} {manifest['version']}, {toolchain}")

def one(pattern):
    found = sorted(name for name in names if pattern(name))
    if len(found) != 1:
        sys.exit(f'Expected one file, found {found}')
    return files / found[0]
library = lambda name: name.endswith(('.so', '.dylib', '.dll')) or '.so.' in name
engine_component = one(lambda n: library(n) and 'openswmm_engine_component' in n)
model_component = one(lambda n: library(n) and 'openswmm_model_component' in n)
engine = one(lambda n: library(n) and 'openswmm.engine' in n)

# No search path of any kind. Windows cannot start a program without SystemRoot.
env = {'SystemRoot': os.environ['SystemRoot']} if os.name == 'nt' else {}
command = [args.host.resolve(), engine_component, model_component, engine,
           args.composition.resolve(), out / 'run']
with (out / 'host.log').open('w') as log:
    code = subprocess.run(list(map(str, command)), env=env, cwd=out,
                          stdout=log, stderr=subprocess.STDOUT).returncode
print((out / 'host.log').read_text())
if code:
    sys.exit(f'The host stopped with exit code {code}')
for result in ['network-results/model.out', 'surface-results/model.2d.h5']:
    if not (out / 'run' / result).is_file():
        sys.exit(f'The run did not write {result}')
