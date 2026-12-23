# Sheffield surcharging manhole, solute exchange

Prepared 23 December 2026. Dye pulses through the manhole rig of the
[Rubinato 2017 record](../rubinato2017/README.md), from Beg et al. (2020),
doi:10.3390/w12092514 (Zenodo 4021873, CC-BY-4.0): 6 steady flow conditions, 12 dye
records. The case tests that water crossing from the network to the mesh carries a
species at the donor concentration, before any sediment physics is added.

Result, in short; [review.md](review.md) has the numbers and the limits:

- The exchange itself passes: the dye splits as the simulated flow does in every
  run, and the network and the mesh both conserve it.
- The 2017 rig model does not reproduce the measured flow split (0 of 6 tests),
  so it does not reproduce the dye split either.
- With the outlet stage set to give the measured flows, the dye split agrees with
  the laboratory in 10 of 12 records.
- The concentration curve downstream fails in all 12 records when the shaft is one
  mixed store: the laboratory dye mostly jets across the manhole.

## Files

- [acceptance.json](acceptance.json): thresholds, with the date and state of
  knowledge at which they were set, and the amendments.
- [provenance.yaml](provenance.yaml), [checksums.sha256](checksums.sha256),
  [fetch_data.sh](fetch_data.sh): sources, licence and download.
- `data_derived/`: observations copied from the workbook, and simulated curves.
- `decks/`: one flow-matched deck per flow condition (`LEGACY`, `LOCAL_INERTIAL`).
  The other runs change `QUALITY_SOLVER`, `MOMENTUM_EQUATION`, the dye series or
  the outlet stage ([stages.csv](stages.csv)).
- [hydraulics.csv](hydraulics.csv), [solute_metrics.csv](solute_metrics.csv),
  [results_summary.json](results_summary.json): scored results. Columns starting
  `lab_` are laboratory values, `sim_` this engine.
- [reference_cfd_partition.csv](reference_cfd_partition.csv),
  [reference_cfd_step.csv](reference_cfd_step.csv),
  [step_response.csv](step_response.csv): the authors' CFD, for reference only.
- `figures/`: drawn from the CSV files.

## Reproduce

```
./fetch_data.sh
python3 -I scripts/extract_observations.py data_raw/OpenAccess_published_Water.xlsx data_derived
python3 scripts/compare.py [run folder]     # 160 dye runs and the stage search, about 6 minutes
python3 scripts/reference_cfd.py
python3 scripts/plot.py
```

Needs numpy, matplotlib and openpyxl, and the engine's shared library: set
`OPENSWMM_LIB` to its path if it is not in `build/sed`. Decks, reports and output
files go to the run folder (default `build/sed/sheffield_solute_run`). A single
committed deck also runs with the command line program:
`openswmm decks/test_4-i.inp run.rpt run.out`.

`tests/unit/engine/test_2d_sheffield_manhole_solute.cpp` pins the split and the
mass balance on one deck, without a download.
