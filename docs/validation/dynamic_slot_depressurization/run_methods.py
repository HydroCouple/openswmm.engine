#!/usr/bin/env python3
"""Run the pressurise/depressurise deck and print the flow routing continuity error of each
surcharge method, and of DYNAMIC_SLOT at four decay settings.

Usage:
    python3 run_methods.py <openswmm CLI> [output folder]

The output folder defaults to tests/output/dynamic_slot_depressurization under the repository
root. One folder per run holds the deck as run, its report and its console output.
"""
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

here = Path(__file__).resolve().parent
cli = str(Path(sys.argv[1]).resolve())
out = Path(sys.argv[2] if len(sys.argv) > 2
           else here.parents[2] / 'tests' / 'output' / 'dynamic_slot_depressurization').resolve()
template = (here / 'pressurize_template.inp').read_text()

# (method, variant, lines added to [OPTIONS]); only DYNAMIC_SLOT reads the DPS_ options.
CASES = [('EXTRAN', 'default', ''), ('SLOT', 'default', ''), ('TPA', 'default', ''),
         ('DYNAMIC_SLOT', 'default', ''),
         ('DYNAMIC_SLOT', 'r300', 'DPS_DECAY_TIME 300\n'),
         ('DYNAMIC_SLOT', 'r300_a2', 'DPS_DECAY_TIME 300\nDPS_ALPHA 2\n'),
         ('DYNAMIC_SLOT', 'r3600_a2', 'DPS_DECAY_TIME 3600\nDPS_ALPHA 2\n')]


def run(job):
    step, (method, variant, options) = job
    d = out / f'{method}_{variant}_step{step}'
    d.mkdir(parents=True, exist_ok=True)
    (d / 'model.inp').write_text(template.replace('{METHOD}', method)
                                 .replace('{STEP}', str(step)).replace('{EXTRA}', options))
    r = subprocess.run([cli, 'model.inp', 'model.rpt', 'model.out'], cwd=d,
                       capture_output=True, text=True)
    (d / 'console.log').write_text(r.stdout + r.stderr)
    if r.returncode:
        sys.exit(f'{d.name}: the engine returned {r.returncode}; see {d / "console.log"}')
    report = (d / 'model.rpt').read_text()
    block = report[report.index('Flow Routing Continuity'):]
    error = float(re.search(r'Continuity Error \(%\) \.+\s+(-?[\d.]+)', block).group(1))
    return f'{method:13s} {variant:9s} step {step} s  routing continuity {error:8.3f} %'


with ThreadPoolExecutor(4) as pool:
    print('\n'.join(pool.map(run, [(s, c) for s in (1, 5) for c in CASES])))
