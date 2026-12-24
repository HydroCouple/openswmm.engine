# Uvas Creek chloride and strontium, code to code against USGS OTIS

Validation rung 10 of the sediment and reactive-fate work: one-dimensional
transport of a conservative tracer (chloride) and a sorbing tracer (strontium)
through a 669 m reach of Uvas Creek, California, compared with the USGS OTIS
model run on its own shipped inputs (applications 1 and 2 of Runkel, 1998).

**Result: `EULERIAN_ARD` meets the thresholds set beforehand, after one engine
correction made because of this record.** Chloride passes at 5 of 5 stations.
Strontium passes at 4 of 5; at the fifth (619 m) three of the four criteria
pass and the fourth cannot be evaluated, because the OTIS curve itself has not
fallen back through half its peak by the end of the run. `LEGACY` does not
meet the thresholds, and `LAGRANGIAN` refuses the model.

The first comparison did not qualify (3 of 5 and 2 of 5). A diagnostic traced
that to the engine: dispersion under `EULERIAN_ARD` stopped at junctions. The
engine now solves dispersion across junctions, and the thresholds were not
changed. Both sets of results are in `review.md`.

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

| Case | Stations passing | Lowest efficiency | Worst peak error | Worst timing error |
|---|---|---|---|---|
| Chloride, `EULERIAN_ARD`, 36 conduits | 5 of 5 | 0.9996 | -1.1 % at 105 m | -1.1 min at 619 m |
| Chloride, `EULERIAN_ARD`, half cell size and step | 5 of 5 | 0.9996 | -1.2 % at 105 m | -1.0 min at 619 m |
| Chloride, `EULERIAN_ARD`, no storage (OTIS likewise) | 5 of 5 | | | |
| Chloride, `LEGACY`, 36 conduits | 3 of 5 | 0.990 | +2.6 % at 619 m | -7.2 min at 433 m |
| Strontium, `EULERIAN_ARD`, 36 conduits | 4 of 5 | 0.9994 | -1.7 % at 105 m | -1.4 min at 433 m |
| Strontium, `EULERIAN_ARD`, half cell size and step | 4 of 5 | 0.9993 | -1.8 % at 105 m | -1.3 min at 433 m |
| Strontium, `LEGACY`, 36 conduits | 2 of 5 | 0.983 | +4.1 % at 433 m | -10.9 min at 433 m |
| Chloride, `EULERIAN_ARD`, 6 conduits (added later) | 2 of 5 | 0.996 | -5.4 % at 105 m | -2.4 min at 433 m |
| Strontium, `EULERIAN_ARD`, 6 conduits (added later) | 1 of 5 | 0.995 | -5.9 % at 105 m | -5.1 min at 433 m |

The six-conduit model fails on peak height because it lumps each reach's
lateral inflow at the ends of one long conduit; it is kept as a record of that
limit, not as a recommended set-up. All per-station numbers are in
`code_to_code.csv`.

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
0.68 to 0.69 at 619 m).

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
  `results_summary.json`: scores with the corrected engine.
- `before_fix/`: the same score files from the engine before the correction.
- `dispersion_diagnostic.csv`: uniform channel against the exact solution for
  different conduit splits (`before_fix/` holds the earlier one).
- `data_derived/`: engine and OTIS series on the OTIS print times, and the
  field observations shipped with OTIS.
- `decks/`: the chloride and strontium decks (36 and 6 conduits) and the
  reproduction decks named in `review.md`.
- `figures/`: breakthrough curves and the dispersion diagnostic.
- `data_raw/`: downloaded archives and the OTIS build, not committed.

The junction correction is pinned by
`ArdJunctionDispersion.FrontDoesNotDependOnHowAChannelIsSplit` in
`tests/unit/engine/test_ard_dispersion.cpp`. There is no regression test on
the Uvas Creek numbers themselves.
