# Uvas Creek chloride and strontium, code to code against USGS OTIS

Validation rung 10 of the sediment and reactive-fate work: one-dimensional
transport of a conservative tracer (chloride) and a sorbing tracer (strontium)
through a 669 m reach of Uvas Creek, California, compared with the USGS OTIS
model run on its own shipped inputs (applications 1 and 2 of Runkel, 1998).

**Result: not qualified at the thresholds set beforehand.** The engine is
close to OTIS (efficiency 0.97 to 1.00 at every station) and conserves mass,
but it fails the timing or peak thresholds at the two or three downstream
stations for both species. A diagnostic against an exact solution traces the
peak error to the engine: longitudinal dispersion under `EULERIAN_ARD` does
not act across junctions, and this model needs junctions to take in lateral
inflow. See `review.md`.

## What is compared

| | OTIS | Engine |
|---|---|---|
| Flow | steady, 12.5 L/s rising to 14.1 L/s by distributed lateral inflow | `DYNWAVE`, same inflows entered at junctions |
| Main-channel area | prescribed per reach | rectangular channel at 0.30 m normal depth, width = area / 0.30 |
| Dispersion | per reach, 0.12 to 0.40 m2/s | `[CONDUIT_DISPERSION]`, same values |
| Transient storage | area and exchange coefficient per reach | a WALL species, first-order exchange in the `.rxn` file |
| Sorption (strontium) | kinetic, bed and storage zone | a second WALL species, same rate law |

Every physical number is read from the OTIS input files by
`scripts/uvas.py`. Nothing was calibrated.

## Results against OTIS

Pass needs efficiency of at least 0.99, peak within 2 %, and half-rise and
half-fall times within 6 minutes (`acceptance.json`, written first).

| Case | Stations passing | Worst peak error | Worst timing error |
|---|---|---|---|
| Chloride, `EULERIAN_ARD`, 36 conduits | 3 of 5 | +11.7 % at 619 m | -6.6 min at 433 m |
| Chloride, `LEGACY`, 36 conduits | 3 of 5 | +2.6 % at 619 m | -7.2 min at 433 m |
| Chloride, `EULERIAN_ARD`, 6 conduits (added later) | 2 of 5 | +4.3 % at 619 m | -7.8 min at 433 m |
| Strontium, `EULERIAN_ARD`, 36 conduits | 2 of 5 | +10.8 % at 433 m | -7.0 min at 433 m |
| Strontium, `LEGACY`, 36 conduits | 2 of 5 | +4.1 % at 433 m | -10.9 min at 433 m |
| Strontium, `EULERIAN_ARD`, 6 conduits (added later) | 3 of 5 | +7.3 % at 433 m | -9.3 min at 433 m |

`LAGRANGIAN` refuses the model because it has WALL species. Halving
`TARGET_DX` and the routing step changes no station efficiency by more than
0.0004. All per-station numbers are in `code_to_code.csv`.

Mass balance (`balances.csv`): flow continuity 0.002 %, species routing
continuity at most 0.004 % under `EULERIAN_ARD` and 0.32 % under `LEGACY`,
attached storage 0.000 %, channel area within 0.01 % of the OTIS areas. All
within the thresholds.

## Results against the field observations

Looser thresholds (efficiency 0.90, peak within 10 %), reported separately in
`field_comparison.csv`. OTIS is scored the same way for reference.

| | Chloride | Strontium |
|---|---|---|
| OTIS | 5 of 5 | 3 of 5 |
| Engine, `EULERIAN_ARD`, 36 conduits | 5 of 5 | 3 of 5 |

Both models miss the same two strontium stations (peak at 281 m, efficiency
0.67 to 0.68 at 619 m).

## Reproduce

```
./fetch_data.sh               # downloads and builds OTIS into data_raw/ (needs gfortran)
python3 scripts/compare.py    # runs OTIS and the engine, writes the CSV files
python3 scripts/diagnose_dispersion.py
python3 scripts/plot.py
```

Run files are written to `build/sed/uvas_run/runs/`. The engine binary is
taken from `build/sed/bin/RelWithDebInfo/openswmm`.

## Files

- `acceptance.json`: thresholds, written before any comparison.
- `code_to_code.csv`, `field_comparison.csv`, `balances.csv`,
  `results_summary.json`: scores.
- `dispersion_diagnostic.csv`: uniform channel against the Ogata-Banks
  solution for different conduit splits.
- `data_derived/`: engine and OTIS series on the OTIS print times, and the
  field observations shipped with OTIS.
- `decks/`: the chloride and strontium decks (36 and 6 conduits) and the
  reproduction decks named in `review.md`.
- `figures/`: breakthrough curves and the dispersion diagnostic.
- `data_raw/`: downloaded archives and the OTIS build, not committed.

There is no regression test for this rung.
