#!/usr/bin/env python3
"""Where the pressurise/depressurise deck gains or loses water under DYNAMIC_SLOT.

Runs the deck at a 1 s step with every step saved, and prints the running imbalance
(stored volume + outflow - inflow, m3) just before the pipe's mid depth first reaches the crown,
at 0:35 (pressurised), 1:30 (before the pulse ends) and 6:00. Positive is water gained.

Usage:
    python3 volume_ledger.py <openswmm CLI> [output folder]

Needs numpy and the openswmm.engine Python package, which reads the .out file.
"""
import subprocess
import sys
from pathlib import Path

import numpy as np
from openswmm.engine import OutLinkVar, OutNodeVar, OutputReader

here = Path(__file__).resolve().parent
cli = str(Path(sys.argv[1]).resolve())
out = Path(sys.argv[2] if len(sys.argv) > 2
           else here.parents[2] / 'tests' / 'output' / 'dynamic_slot_depressurization').resolve()
template = (here / 'pressurize_template.inp').read_text().replace(
    'REPORT_STEP 00:01:00', 'REPORT_STEP 00:00:01') + '\nNODES J1 J2\nLINKS C1 C2\n'
CASES = [('EXTRAN', 'default', ''), ('SLOT', 'default', ''), ('DYNAMIC_SLOT', 'default', ''),
         ('DYNAMIC_SLOT', 'r300', 'DPS_DECAY_TIME 300\n'),
         ('DYNAMIC_SLOT', 'r300_a2', 'DPS_DECAY_TIME 300\nDPS_ALPHA 2\n'),
         ('DYNAMIC_SLOT', 'r3600_a2', 'DPS_DECAY_TIME 3600\nDPS_ALPHA 2\n')]

print(f'{"":24s}{"before crown":>13s}{"0:35":>9s}{"1:30":>9s}{"6:00":>9s}')
for method, variant, options in CASES:
    d = out / f'ledger_{method}_{variant}'
    d.mkdir(parents=True, exist_ok=True)
    (d / 'model.inp').write_text(template.replace('{METHOD}', method)
                                 .replace('{STEP}', '1').replace('{EXTRA}', options))
    subprocess.run([cli, 'model.inp', 'model.rpt', 'model.out'], cwd=d, check=True,
                   capture_output=True)
    with OutputReader(str(d / 'model.out')) as r:
        node = lambda name, var: np.asarray(r.node_series(name, var), float)
        link = lambda name, var: np.asarray(r.link_series(name, var), float)
        net = node('J1', OutNodeVar.LATERAL_INFLOW) - link('C2', OutLinkVar.FLOW)
        stored = link('C1', OutLinkVar.VOLUME) + link('C2', OutLinkVar.VOLUME)
        mid = 0.5 * (node('J1', OutNodeVar.DEPTH) + node('J2', OutNodeVar.DEPTH))
    gained = np.cumsum(np.diff(stored) - 0.5 * (net[1:] + net[:-1]))  # 1 s steps
    crown = int(np.argmax(mid > 1.0))  # the pipe is 1 m high
    at = [gained[crown - 2], gained[2099], gained[5399], gained[-1]]
    print(f'{method + " " + variant:24s}{at[0]:13.1f}' + ''.join(f'{x:9.1f}' for x in at[1:]))
