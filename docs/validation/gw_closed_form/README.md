# `CLOSURE CLOSED_FORM` against a layered column: a table rising under a column at rest

**Question.** How far does the closed-form recharge closure (`CLOSURE CLOSED_FORM`)
depart from a resolved Richards column when a water table rises under a column at
rest, and how does the departure depend on the saturated conductivity and the soil
law? The default eight-layer `SIGMA` column is measured against the same reference.
Quoted in the hydrology reference manual, Chapter 9 §9.3 and §9.11, and in the
release notes' known issues.

**Set-up.** One mesh cell (a 50 m² triangle) over a 4 m aquifer whose table starts
2 m below the ground, at rest. A junction above the cell carries a through-flow of
0.05 m³/s for 600 s; its steady head drives a recharge of about 2 × 10⁻⁶ m/s into
the saturated zone through a semi-confining node bed (`[2D_AQUIFER_NODE]`,
Kc 6.6 mm/h, Dc 1.5 m). When the through-flow stops the junction empties and the bed
gives nothing more (the node term of the aquifer ledger is 0.055 to 0.059 m³ in every
run, against 0.06 m³ designed). The run continues to three hours. The matrix is the
three soil laws that take the `Alpha` column (`GARDNER`, `RUSSO`, `VAN_GENUCHTEN`),
four saturated conductivities (10⁻³ to 10⁻⁶ m/s) and three closures
(`CLOSED_FORM`, `SIGMA` with 8 layers, `SIGMA` with 32 layers); the 32-layer column
is the reference. Soil: θs 0.45, θr 0.10, α 2 m⁻¹. The reported quantity is the peak
rise of the table above its starting level and the time to 90 % of the final change.

**Engine.** Release build of commit `3f1c85ab` (`openswmm.engine 6.0.0-alpha.4`),
library SHA-256 in `provenance.json`. The groundwater sources
(`src/engine/2d/subsurface/`) at that commit are byte-identical to those at the
release tip `e9f0a267` (`git diff 3f1c85ab e9f0a267 -- src/engine/2d/subsurface`
is empty). Run on 2027-01-01.

**Command** (from the repository root; the script imports
`tests/benchmarks/scripts/soa_review_baseline.py`):

```
python3 tests/benchmarks/scripts/gw_closed_form_peak.py <path to openswmm CLI> \
    tests/output/gw_closed_form_2027-01-01/full --engine-commit 3f1c85ab \
    --copy-decks docs/validation/gw_closed_form/decks
```

**Files.** `decks/` holds the 36 decks as run; `results.csv` has one row per run
(starting saturated thickness, peak rise, time of peak, final rise, time to 90 %,
closure code read back from the results file, node term of the ledger);
`summary.csv` and `summary.md` give the peak ratios against the 32-layer column;
`provenance.json` records the command, the engine library hash and the input
hashes. The HDF5 fields and reports are not committed; the script regenerates them.

## Results

Peak rise of the table, `CLOSED_FORM` against 32 `SIGMA` layers:

| Ks (m/s) | `GARDNER` | `RUSSO` | `VAN_GENUCHTEN` |
|---|---|---|---|
| 10⁻³ | −7 % | +59 % | +54 % |
| 10⁻⁴ | −41 % | −49 % | −59 % |
| 10⁻⁵ | −73 % | −81 % | −81 % |
| 10⁻⁶ | −85 % | −91 % | −89 % |

Eight `SIGMA` layers (the default) against 32:

| Ks (m/s) | `GARDNER` | `RUSSO` | `VAN_GENUCHTEN` |
|---|---|---|---|
| 10⁻³ | −2 % | +84 % | +81 % |
| 10⁻⁴ | −8 % | −7 % | −22 % |
| 10⁻⁵ | −26 % | −21 % | −25 % |
| 10⁻⁶ | −53 % | −22 % | −32 % |

Peak rise in millimetres (`CLOSED_FORM` / 8 layers / 32 layers):

| Ks (m/s) | `GARDNER` | `RUSSO` | `VAN_GENUCHTEN` |
|---|---|---|---|
| 10⁻³ | 3.8 / 4.0 / 4.0 | 9.3 / 10.8 / 5.9 | 8.9 / 10.4 / 5.8 |
| 10⁻⁴ | 4.3 / 6.8 / 7.4 | 13.6 / 24.9 / 26.8 | 9.2 / 17.8 / 22.7 |
| 10⁻⁵ | 4.4 / 12.2 / 16.4 | 14.5 / 60.9 / 76.9 | 9.3 / 36.5 / 48.4 |
| 10⁻⁶ | 4.4 / 14.3 / 30.2 | 14.6 / 130.3 / 167.7 | 9.3 / 58.1 / 85.0 |

## Observations

- The departure grows as the conductivity falls. The soil just above the table is
  near saturation (the capillary fringe), so a little water raises the resolved
  column's table far and fast, and the slower the column the longer the raised
  table stands before the column takes the water up. The closed form's bulk store
  has no fringe, and its peak barely depends on Ks (3.8 to 4.4 mm for Gardner at
  every conductivity).
- At 10⁻³ m/s the 32-layer Russo and van Genuchten columns show no overshoot: the
  table rises monotonically to its final level (time to 90 % of 850 to 890 s), so
  at this conductivity the closed form's peak is the higher one and the sign of
  the departure flips. The final rise after three hours agrees within 10 % across
  the three closures at 10⁻³ m/s for all three laws.
- After the pulse, several layered Russo and van Genuchten runs at 10⁻⁵ and
  10⁻⁶ m/s end the three hours below their starting table (by up to 5 mm with 32
  layers and up to 73 mm with 8): the lower layers, saturated by the passing
  table, have yet to drain back at these conductivities. Six control runs with the
  pulse set to zero (`tests/output/gw_closed_form_2027-01-01/control/` when
  regenerated) do not move under any closure, so the dip is the pulse's transient
  and not a drift of the discretised column. Whether the eight-layer column's size
  of dip is a discretisation error or the physics of a 25 cm bottom layer has not
  been established.
- The reviewer's table (issue 491, at `465838a0`, a release CPU build, fed from
  below) agrees with this one at 10⁻⁴ m/s and below within a few points. At
  10⁻³ m/s the reviewer measured −10, −21 and −27 % where this set-up gives −7, +59
  and +54 %; the difference is in the reference column's overshoot at that
  conductivity and is probably a matter of how the pulse was applied (rate,
  duration, direct source or node bed). Both agree that the manual's earlier
  "9 to 28 % lower" held only near 10⁻³ m/s.
- The table was fed from below; rain from above was not measured.
