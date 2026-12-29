"""Install the build, move the installed tree, and run split-water with the moved components."""
from pathlib import Path
import argparse, os, shutil, subprocess, sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cmake', required=True)
parser.add_argument('--build', type=Path, required=True)
parser.add_argument('--config', required=True)
parser.add_argument('--host', type=Path, required=True)
parser.add_argument('--engine-component', required=True, help='file name of the engine component')
parser.add_argument('--model-component', required=True, help='file name of the model component')
parser.add_argument('--engine-library', required=True, help='engine library, relative to the prefix')
parser.add_argument('--composition', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output.resolve()
shutil.rmtree(out, ignore_errors=True)
out.mkdir(parents=True)

with (out / 'install.log').open('w') as log:
    subprocess.run([args.cmake, '--install', str(args.build), '--config', args.config,
                    '--prefix', str(out / 'installed')],
                   stdout=log, stderr=subprocess.STDOUT, check=True)
# Moved, not copied: nothing is left at the path the files were installed to.
moved = out / 'moved'
(out / 'installed').rename(moved)

components = moved / 'lib/hydrocouple/components'
# No search path of any kind. Windows cannot start a program without SystemRoot.
env = {'SystemRoot': os.environ['SystemRoot']} if os.name == 'nt' else {}
command = [args.host.resolve(), components / args.engine_component,
           components / args.model_component, moved / args.engine_library,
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
