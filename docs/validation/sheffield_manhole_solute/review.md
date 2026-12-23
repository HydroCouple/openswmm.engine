# Solute exchange at a surcharging manhole: review

23 December 2026. Labels: **LAB** measured, **CFD** the authors' three-dimensional
model, **SIM** this engine. Nothing was fitted to solute data.

## What the data are

| Item | Content |
|---|---|
| Flow conditions | 6 steady tests. Sewer inflow 8.09 to 10.20 L/s, surface inflow 4.28 to 8.64 L/s, spill to the surface 1.67 to 3.52 L/s (21 to 35 % of the sewer inflow) |
| Dye | Rhodamine WT, 15 s nominal pulses, injected more than 8 m upstream of the first sensor. The injected mass is not given |
| LAB concentration | Fluorimeters in the pipe, 0.9 m upstream (Cyclops 1) and 0.9 m downstream (Cyclops 2) of the manhole, every 0.1 s for 90 s. Tests 1 to 3 one record, tests 4 to 6 three records |
| LAB flow | Sewer inflow, surface inflow, sewer outflow; pressure at the sewer outlet, 5.2 m downstream of the manhole |
| CFD | Cyclops 2 curves for all records; surface and pipe mass rates after a step (Figure 6) |
| Uncertainty | Pressure 0.69 mm. None stated for the fluorimeters. Flow meters agree with a volumetric tank within 2.5 % (Rubinato et al. 2018, same rig) |

**No concentration was measured on the surface.** The laboratory surface share of the
dye is a difference, `1 - Q_OutS M_2 / (Q_InS M_1)`, with `M` the area under each pipe
curve. Arrival, peak and spread on the surface cannot be compared with a measurement,
so on the mesh this case tests mass balance only.

## The model and its differences from the 2017 rig model

Mesh, boundary types, exchange law, `RUBINATO2017` coefficients and shaft storage are
those of `test_2d_exchange_rubinato_model.cpp`. Different here:

| Item | 2017 model | This case |
|---|---|---|
| Sewer boundary | measured head imposed at the manhole | measured outlet pressure imposed 5.2 m downstream, through the 75 mm pipe |
| Pipe friction | short wide pipe, n = 0.010 | Darcy-Weisbach, roughness 0.0005 mm, the value the authors calibrated their CFD to |
| Upstream node | storage tank | junction at Cyclops 1; the measured curve is its inflow concentration |
| `MIN_SURFAREA` | shaft area | 0.0005 m², see "Engine observations" |
| Routing step | 0.5 s | 0.05 s, for travel times near 1 s |

Assumed: the manhole is at the flume centre and the flume 8.0 m long (the paper says
8.2 m; position not given); the outlet pressure is a head above the pipe invert; the
outlet section of 100 mm is not modelled; no local losses.

## Hydraulics

Criterion: exchange flow within the flow-meter band, 2.5 % on each meter (0.26 to
0.31 L/s on `Q_e`).

| Test | LAB `Q_e` (L/s) | SIM `LOCAL_INERTIAL` | SIM `FULL_SWE` | Band | Pass |
|---|---|---|---|---|---|
| 1 | 1.67 | 3.14 (+88 %) | 3.06 (+83 %) | 0.26 | no |
| 2 | 2.17 | 4.19 (+94 %) | 4.06 (+88 %) | 0.28 | no |
| 3 | 2.49 | 4.92 (+97 %) | 4.77 (+91 %) | 0.30 | no |
| 4 | 3.48 | 5.57 (+60 %) | 5.41 (+56 %) | 0.31 | no |
| 5 | 3.49 | 5.59 (+60 %) | 5.43 (+56 %) | 0.31 | no |
| 6 | 3.52 | 5.50 (+56 %) | 5.35 (+52 %) | 0.30 | no |

This is the bias the 2017 record reports for its S3 rows, where the zero-intercept
orifice equation with the paper's coefficient passes 57 to 144 % too much. To
reproduce the measured outflow the outlet stage has to be 53 to 101 mm below the
measured pressure. An ideal expansion from 75 to 100 mm before the sensor would
recover 53 to 66 mm in that direction. That estimate was made after seeing the
result and is not used.

The solute runs were therefore made twice: with the measured pressure ("primary"),
and with the outlet stage adjusted to the measured sewer outflow ("flow matched").
The flow split of the second set is an input.

## Dye split between surface and pipe

![Dye split](figures/mass_partition.png)

| Check | Threshold | Primary | Flow matched |
|---|---|---|---|
| SIM mass fraction = SIM flow fraction | 0.01 | 12/12, difference below 0.0001 | 12/12, below 0.0001 |
| SIM against LAB mass fraction | 0.03 | 0/12, high by 0.13 to 0.22 | 10/12, low by 0.002 to 0.053 |

The counts are the same for every quality solver and both momentum equations. The
first row is the direct test of exchange at the donor concentration. In the primary
runs the whole error is the flow split.

In the laboratory the dye followed the flow to 0.010 in the nine records of tests 4
to 6. In tests 1, 2 and 3 more dye than water left by the surface: 0.053, 0.037 and
0.026. Tests 1 and 2 miss the threshold. The cause cannot be settled with these data:

- Two meters at 2.5 % make the measured pipe share uncertain by about 0.028 in test 1.
- Late in each pulse the downstream sensor reads 7, 5 and 3 % below the upstream one
  in tests 1, 2 and 3, against 1 to 3 % in tests 4 to 6. No cross-calibration
  uncertainty is given.
- Over the same windows the CFD shows 0.015, 0.009 and 0.009, so incomplete mixing
  within a pulse accounts for part of the departure at most.

## Concentration downstream in the pipe

![Curves](figures/concentration_curves.png)

Flow-matched runs, 12 records, `LOCAL_INERTIAL`; ranges over the records. "Added" is
the change from Cyclops 1 to Cyclops 2.

| Metric | Threshold | LAB | `LEGACY` | `EULERIAN_ARD` | `LAGRANGIAN` |
|---|---|---|---|---|---|
| Nash-Sutcliffe | 0.95 | | 0.78 to 0.87, 0/12 | 0.78 to 0.87, 0/12 | 0.78 to 0.87, 0/12 |
| Peak error | 5 % | | -2.8 to 4.3 %, 12/12 | -1.9 to 4.8 %, 12/12 | -1.8 to 4.9 %, 12/12 |
| Added lag (s) | 0.3 s | 1.23 to 1.59 | 3.28 to 3.95, 0/12 | 3.21 to 3.89, 0/12 | 3.21 to 3.89, 0/12 |
| Added variance (s²) | factor 1.5 | 1.1 to 2.0 | 5.4 to 7.6, 0/12 | 4.9 to 7.0, 0/12 | 4.9 to 7.0, 0/12 |

`FULL_SWE` changes the efficiency by less than 0.005 and passes the same counts. The
three solvers differ from each other far less than any of them from the laboratory:

![Solvers](figures/solver_comparison.png)

The misfit is the mixed store. Plug flow through the two 0.9 m pipes takes 0.96 to
1.11 s. What is left of the measured lag, 0.25 to 0.47 s, is 11 to 17 % of the
residence time of the full shaft (2.2 to 2.8 s): most of the dye bound for the pipe
crosses in the jet and does not mix with the shaft.

**Sensitivity, added after seeing this.** With the manhole as a junction, which under
`LEGACY` has no store, and nothing else changed, the efficiency is 0.985 to 0.998
(12/12), the lag 1.06 to 1.21 s (10/12) and the peak error 0.6 to 6.5 % (11/12). The
added variance is then too small, 0.50 to 0.72 s² (0/12). It is not the scored model,
and it is not a better manhole on both sides, as the next section shows.

## Dye reaching the surface: CFD only

![Step response](figures/step_response.png)

After a step in the pipe the CFD surface rate reaches 90 % of the flow partition in
10 to 17 s; the mixed shaft takes 5 to 7 s and a manhole without storage would pass
it at once. The rig thus has a fast path to the pipe and a slow one to the surface.
One store gives both exits the same concentration, so no storage volume fits both.
Against the CFD, this engine sends the front to the surface too early. The total split
of a pulse in steady flow is not affected.

## Mass balance

| Balance | Threshold | Range over the 156 dye runs |
|---|---|---|
| Network water | 0.5 % | -0.06 to 0.25 % |
| Network dye | 1 % | 0.000 % |
| Mesh dye, ledger terms | 0.1 % | below 1e-9 % |

The mesh dye balance is formed from `swmm_2d_get_species_ledger`: a mesh that carries
only `[POLLUTANTS]` prints no 2D species continuity table.

## Engine observations

Nothing was changed in the engine.

1. **Junction store under `EULERIAN_ARD` and `LAGRANGIAN`.** Both mix a junction over
   `MIN_SURFAREA` times its depth; `LEGACY` gives it no store. For a step of dye in
   test 4 the mean arrival at the inlet junction itself is late by 0.1 s with
   0.0005 m², 2.6 s with the shaft area (0.045 m²) and 38 s with the default
   (1.17 m²), and by 0.1 s in every case under `LEGACY`. The dye held there is
   missing from the final storage of the quality continuity: with dye still entering
   at the end, the error was 0.05, 4.8 and 66 %. The flows do not depend on the
   option here. The default is far too large for a model at laboratory scale.
2. **Out-of-sequence time series.** A time-only `[TIMESERIES]` value earlier than the
   one before it is moved to the next day without a message; SWMM 5 stops with
   ERROR 173. A first version of record 4-ii ran without dye for this reason.
3. **Routing step.** For record 4-i the surface flow fraction is 0.336, 0.341, 0.336
   and 0.326 at steps of 0.1, 0.05, 0.025 and 0.01 s: the exchange is not converged
   in the step. The curve metrics move little (`LEGACY` efficiency 0.835 to 0.868).
   A 0.1 m mesh gives 0.341.

## Changes after data or results were seen

- Before scoring: pulse windows for masses and moments, the 1 s running mean for the
  peak, and `MIN_SURFAREA` (reasons in `acceptance.json`). No threshold changed.
- After the first scoring: the dye series of record 4-ii was corrected (item 2), the
  laboratory plateau ratio, which is descriptive, was moved off the falling limb, and
  the junction sensitivity was added.
- The third pulse of tests 1, 2 and 3 is left out because the record ends during it.
  This was set with the thresholds. No record was dropped.

## What this case does not cover

Unsteady flow, drainage from the surface to the sewer, any measurement on the surface,
and particles. The group's later record on Zenodo (16936519, CC-BY-4.0) has salt, heat
and dye measured on the surface downstream of the same manhole, with a 180 mm opening,
the pipe outlet blocked and a 1.2 m wide street; it would test spreading on the mesh.
