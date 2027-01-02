# `SURCHARGE_METHOD DYNAMIC_SLOT`: a pipe pressurised and then depressurised

**Question.** The dynamic slot narrows while a pipe stays surcharged, so when the head falls
back to the crown some slot area is left over. Is the water in it conserved (issue #490)?
Quoted in the hydraulics reference manual, Chapter 3 §3.3.9, the CHANGELOG and the release notes.

**Set-up.** `pressurize_template.inp`: a 1 m circular pipe, 200 m long, falling 1 m, then a 20 m
pipe to a free outfall. Inflow is 0.3 m³/s, rises to 3 m³/s from 0:31 to 1:30, and returns to
0.3 m³/s until 6:00 (16,200 m³ in all). The step is fixed at 1 s or 5 s. What is left over at the
crown grows with the decay time and the shock parameter, so four settings are run:

| Variant | Options |
|---|---|
| `default` | none (decay time 0.5 s) |
| `r300` | `DPS_DECAY_TIME 300` |
| `r300_a2` | `DPS_DECAY_TIME 300`, `DPS_ALPHA 2` |
| `r3600_a2` | `DPS_DECAY_TIME 3600`, `DPS_ALPHA 2` |

**Commands.** From the repository root; the second needs numpy and the `openswmm.engine` package.
Runs are written to `tests/output/dynamic_slot_depressurization/`, or to a folder given as a
second argument.

```
python3 docs/validation/dynamic_slot_depressurization/run_methods.py <openswmm CLI>
python3 docs/validation/dynamic_slot_depressurization/volume_ledger.py <openswmm CLI>
```

**Results.** `results_e9f0a267.txt` is the engine before the fix and
`results_2027-01-01_residual_area.txt` the engine after it. Both were run on 2027-01-01.

Water lost between the end of the pulse (1:30) and the end of the run, 1 s step, m³:

| | before | after |
|---|---|---|
| `default` | 12.4 | 5.7 |
| `r300` | 24.3 | 5.5 |
| `r300_a2` | 39.4 | 5.1 |
| `r3600_a2` | 57.6 | 5.0 |

`EXTRAN`, which has no slot, loses 3.7 m³ over the same period.

Routing continuity error, %:

| | 1 s before | 1 s after | 5 s before | 5 s after |
|---|---|---|---|---|
| `default` | 0.008 | 0.081 | −0.040 | 0.000 |
| `r300` | 0.070 | 0.086 | 0.024 | 0.003 |
| `r300_a2` | 0.132 | 0.084 | 0.087 | 0.006 |
| `r3600_a2` | 0.229 | 0.087 | 0.210 | 0.007 |

**Reading them.** The loss no longer depends on the decay settings. The total is not smaller
everywhere: at the default settings and a 1 s step it rises. The ledger shows why. Every variant,
before and after, is 13.8 m³ short when the pipe first reaches its crown, an error of the
free-surface filling that the slot has no part in. The old engine then gained 25 to 34 m³ as the
pipe pressurised, which covered that error; the new one gains 5 to 6 m³.

**Other models.** The repository's 182 distinct dynamic-wave decks without a 2D mesh were run with
`SURCHARGE_METHOD DYNAMIC_SLOT` before and after the fix. 141 complete on both and 25 of them
change. Continuity improves by more than 0.01 % in six and worsens by more than that in five. One
of the six, `storage_shapes/shapes_all.inp`, converges on no step before or after and says nothing
about either.
Those five, and the closed tank deck that improves, at the deck's routing step and at a quarter of it
(routing continuity error, %):

| Deck | before | after | before, step/4 | after, step/4 |
|---|---|---|---|---|
| `tests/unit/engine/data/slot_rapid_fill/rapid_fill.inp` | −1.200 | −1.468 | 33.341 | 0.697 |
| `tests/parity/inlets/Example7-Inlets.inp` | 0.000 | −0.105 | 0.008 | −0.128 |
| `docs/figures/decks/slot_surcharge/slot_surcharge.inp` | 0.042 | 0.062 | 0.047 | 0.096 |
| `tests/regression/data/slot_force_main.inp` | 0.026 | 0.061 | 0.026 | 0.074 |
| `examples/reactions/lid_layers.inp` | −0.082 | −0.108 | −0.081 | −0.093 |
| `tests/unit/engine/data/con01/slot_tank.inp` | 0.016 | 0.005 | 0.035 | 0.020 |

In `slot_surcharge` and `slot_force_main` the error while pipes are surcharged fell, from 0.084 to
0.019 % and from 0.102 to 0.044 % of the inflow at a 1 s step; it had been cancelling the
free-surface error, which is unchanged. The cause of the change in `Example7-Inlets` was not
traced; at −0.105 % it lies just outside the range of the other three methods on that deck (−0.040
to 0.060 %).

**Test.** `test_engine_dynamic_slot_depressurization` runs the same pipe and requires the four
settings to agree within 0.02 % and each to close within 0.1 %, at both steps.
