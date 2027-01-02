# Table 2 rows after the storage-node cap fix (run 2027-01-01)

The tables the unit test `tests/unit/engine/test_2d_exchange_rubinato_model.cpp` writes,
from the release build of the commit that carries this folder (the first commit after
`c4da97e4` on `swmm6_rel`; the coupled-node cap fix of issue #491):

- `model_vs_table2.csv`: the 36 Table 2 rows with the manhole as a `JUNCTION`, 0.5 s
  routing step, `WEIR_ORIFICE` law, plus the 15 S1 rows under the legacy `ORIFICE` law
  (`RubinatoModel.Table2RowsInTheFlume`). Unchanged from `results_3f1c85ab/`.
- `shaft_vs_table2.csv`: the same 36 rows with the manhole as a physical `STORAGE`
  shaft (`RubinatoModel.PhysicalShaftSensitivity`), with the long-window and
  minute-window rates and the steadiness flag. All 36 rows are steady over 300-900 s.
- `shaft_cap_independence.csv`: the five S3/S4 shaft rows the alpha 4 reviewer named,
  at a 0.5 s step with the `COUPLING_EQUALIZE` cap on and off and at a 0.1 s step with
  the cap on (`RubinatoModel.PhysicalShaftSpillDoesNotDependOnTheCap`).

Commands, from an empty folder (the test writes `rubinato2017_model_out/` under the
working directory):

```
<build>/bin/Release/test_engine_2d_exchange_rubinato_model \
    --gtest_filter='*Table2RowsInTheFlume*:*PhysicalShaftSensitivity*'
<build>/bin/Release/test_engine_2d_exchange_rubinato_model \
    --gtest_filter='*DoesNotDependOnTheCap*'
```

## What changed

A `STORAGE` node published no link response to the cap, so at or above its rim the cap
fell back to `MIN_SURFAREA` (the shaft's 0.045 m² here) and Δh·A/Δt set the spill at the
0.5 s step. The same test binary built without the fix (the sources of `c4da97e4`)
gives the reviewer's numbers; with it the cap no longer acts:

| Row | Laboratory (L/s) | Cap on, 0.5 s, before | Cap off, 0.5 s | Cap on, 0.1 s | Cap on, 0.5 s, after |
|---|---|---|---|---|---|
| S3_1 | 1.73 | 1.651 | 4.051 | 4.006 | 4.051 |
| S3_4 | 3.13 | 2.897 | 5.503 | 5.482 | 5.503 |
| S3_8 | 4.27 | 3.982 | 6.537 | 6.518 | 6.537 |
| S4_1 | 1.74 | 1.889 | 4.204 | 4.154 | 4.204 |
| S4_6 | 3.82 | 3.943 | 6.375 | 6.412 | 6.375 |

Ratios of computed to measured exchange in the shaft table at 0.5 s: S1 1.08 to 1.19,
S2 0.60 to 0.65, S3 1.53 to 2.34, S4 1.59 to 2.42; the S3 and S4 rows now equal the
junction rows (in `results_3f1c85ab/` they were 0.90 to 0.95 and 1.01 to 1.09, set by
the cap). No row of either table meets the illustrative band
|Q_model − Q_e| ≤ ξ_f + 0.02 Q_e; at `3f1c85ab` two shaft rows met it, both set by the
cap. The law with the `RUBINATO2017` coefficients over-predicts the S3 and S4 spills by
1.5 to 2.4 times; the paper's own unsteady model also over-predicts them in its figures,
so the published coefficients rather than the engine's law may be the source. That is an
open question, not a validation.

## Head tolerance at the physical shaft

`RubinatoModel.ShaftHeldAboveItsRimKeepsItsWaterAtTheDefaultHeadTolerance` runs the
S4_1 shaft rig (the outfall holds the shaft 28 mm above its rim) at the default
`HEAD_TOLERANCE` (0.005 ft) and at the tight tolerance the other runs use
(0.00001 ft). Until 2027-01-01 the equalize cap set this shaft's spill, so both
tolerances agreed at the cap's 1.9 l/s. With the cap out of the way the spill
follows a node head the solver knows to the tolerance, 0.005 ft of the 0.092 ft
above the rim, and the tolerance shows (spill over 300-900 s):

| Run (0.5 s step unless stated) | Spill (l/s) | One-minute range (l/s) | 1D continuity (%) |
|---|---|---|---|
| shaft, tight tolerance | 4.204 | 4.20398 to 4.20404 | 0.43 |
| shaft, default tolerance | 4.323 | 4.254 to 4.383 | 0.20 |
| shaft, default tolerance, `COUPLING_EQUALIZE NO` | 4.323 | 4.254 to 4.383 | 0.20 |
| shaft, default tolerance, 0.1 s step | 4.154 | steady | 0.66 |
| junction, default tolerance | 4.209 | 4.207 to 4.212 | 16.2 |

The cap-off run is identical to the cap-on run, so the cap is not what moves the
default-tolerance spill; the tolerance is. The test now asks the default
tolerance to stay within 5 % of the tight run and its one-minute rates within
5 % of their mean, and the 1D continuity below 1 %. The junction rig's 16 %
continuity error is the documented limitation of the junction reconstruction
(`../README.md`, `../review.md`); its Table 2 rows carry 12 to 31 % at the tight
tolerance in both results folders.
